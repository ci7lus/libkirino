// SPDX-License-Identifier: MPL-2.0
import AVFoundation
import KirinoPlayer
import SwiftUI
import UniformTypeIdentifiers

@MainActor @Observable final class PlayerModel {
  /// Playback, PiP and scene events are printed for launches that open a sample input.
  static let logsSamplePlayback =
    CommandLine.arguments.contains("--sample-fixture")
    || CommandLine.arguments.contains("--sample-url")
  @ObservationIgnored var performanceUIUpdates = 0
  @ObservationIgnored var performanceInformationUpdates = 0
  @ObservationIgnored var performancePositionUpdates = 0
  #if DEBUG && os(macOS)
    @ObservationIgnored var diagnosticLog = PlaybackDiagnosticLog.shared
    @ObservationIgnored let diagnosticSessionID = UUID()
    @ObservationIgnored let diagnosticWindowID = UUID()
    func recordWindowContext(_ context: PlaybackLogRecord.WindowContext) {
      diagnosticLog.offer(
        .init(
          kind: .context, sessionID: diagnosticSessionID,
          windowID: diagnosticWindowID, context: context))
    }
  #endif
  var session: PlaybackSession?
  let input = SampleFileSelection()
  var isOpeningInput = false
  @ObservationIgnored var activeFile: SecurityScopedPlaybackFile?
  @ObservationIgnored var inputOperationID = UUID()
  var status = ""
  var playbackState = PlaybackState.idle
  var displayCaptionResolution = false
  var muted = false
  var captions = true
  var superimpose = true
  var captionSummary = ""
  var broadcastSummary = "Broadcast data: idle"
  var presentedBroadcastEvents = 0
  var rate = 1.0
  var volume = 1.0
  var live = false
  var pastBufferBytes =
    UserDefaults.standard.object(forKey: "dvr.pastBytes") as? Int ?? 64 * 1024 * 1024
  {
    didSet { UserDefaults.standard.set(pastBufferBytes, forKey: "dvr.pastBytes") }
  }
  var futureBufferBytes =
    UserDefaults.standard.object(forKey: "dvr.futureBytes") as? Int ?? 64 * 1024 * 1024
  {
    didSet { UserDefaults.standard.set(futureBufferBytes, forKey: "dvr.futureBytes") }
  }
  var dvrSnapshot: DVRSnapshot?
  var dvrStatus: DVRStatus?
  var selectedDVRRange = 0
  var catchUpReturn = false
  var chooseTSFolder = false
  var saveRecording = false
  var recordingJob: TSWriteJob?
  var storageSummary = ""
  var recordingSeek = RecordingSeekTimeline()

  var imageDocument: SnapshotDocument?
  var exportImage = false
  var mapImageToSDR = false
  var brightHLGCaptions = false {
    didSet {
      let brightness: HDRCaptionBrightness = brightHLGCaptions ? .scaled(1.5) : .sdrWhite
      Task { [session] in try? await session?.setHDRCaptionBrightness(brightness) }
    }
  }
  var fixedCurveOnSDRScreen = false {
    didSet {
      let mapping: SDRDisplayMapping = fixedCurveOnSDRScreen ? .fixedCurve : .system
      Task { [session] in await session?.setSDRDisplayMapping(mapping) }
    }
  }
  #if os(iOS)
    let pipSourceView = PictureInPictureSourceView(frame: .zero)
    var pip: PictureInPictureAdapter?
    var audioSession: AudioSessionAdapter?
    var pipState = PictureInPictureState.unavailable
    var pipStatus = "unavailable"
    var pipIsPossible = false
    var automaticPiP = true
    /// Off shows PiP without captions, at the cost of normal playback.
    var pipCaptions = true
    private var sceneIsActive = true
    private var preparingPiPOperation: UUID?
    var audioStatus = "inactive"
  #endif

  func captureImage() async {
    guard let session else { return }
    do {
      let image = try await session.captureImage(
        ImageCaptureRequest(
          sdrVideo: .heif(quality: 0.9),
          hdrVideo: mapImageToSDR ? .sdr(.heif(quality: 0.9)) : .preserve(.heif(quality: 0.9))))
      guard let data = image.encodedData else { return }
      imageDocument = SnapshotDocument(data: data)
      exportImage = true
      if case .unavailable(let reason) = image.metadata.captionStatus {
        status = "HEIF ready without captions (\(reason))"
      }
    } catch { status = String(describing: error) }
  }

  var catalog: PlaybackCatalog? {
    didSet { refreshReceivedSummary() }
  }
  var inputSummary = ""
  var selectionSummary = ""
  var receivedSummary = ""
  var shownSummary = ""
  @ObservationIgnored private var informationScope: InformationScope?
  @ObservationIgnored private var receivedInformation: ServiceContentValue?
  @ObservationIgnored private var inputValue: InputInformationValue?
  private func refreshInputSummary() {
    guard let input = inputValue else { return }
    let duration =
      input.recordingTime?.duration.map {
        String(format: "%.3f s", Double($0.value) / Double($0.timescale))
      } ?? "unknown"
    let range =
      recordingSeek.snapshot?.knownTimeRange.map {
        String(
          format: "%.3f–%.3f s", Double($0.start.value) / Double($0.start.timescale),
          Double($0.end.value) / Double($0.end.timescale))
      } ?? "unknown"
    let text =
      "Input: \(String(describing: input.format?.outer)) / \(String(describing: input.format?.inner)); bytes \(input.byteLength.map(String.init) ?? "unknown"); duration \(duration) (\(String(describing: input.recordingTime?.confidence))); seek \(String(describing: input.timeSeek)), range \(range)"
    if inputSummary != text { inputSummary = text }
  }
  private func programNames(_ program: BroadcastProgramContent) -> [String] {
    switch program.details {
    case .ts(let details):
      return details.shortEvents.map { "\($0.language): \($0.name.utf8 ?? "unknown")" }
    case .mmt(let details):
      let language = String(bytes: details.language, encoding: .ascii) ?? "und"
      return ["\(language): \(details.title.utf8 ?? "unknown")"]
    case .unknown: return []
    }
  }
  private func refreshReceivedSummary() {
    let label = "Received selected service p/f: "
    guard let received = receivedInformation, let catalog,
      informationScope?.sourceID == catalog.sourceID,
      let service = received.services.first(where: { $0.actual && $0.id == catalog.serviceID }),
      let serviceID = service.id
    else {
      receivedSummary = label + "unknown"
      return
    }
    let programs = received.programs.filter {
      $0.actual && $0.association.serviceID == serviceID
    }
    let text =
      label
      + [false, true].map { following in
        let names = programs.filter { $0.following == following }.flatMap {
          programNames($0)
        }.joined(separator: " / ")
        return
          "\(following ? "Following" : "Current"): \(names.isEmpty ? "unknown" : names)"
      }.joined(separator: " / ")
    if receivedSummary != text { receivedSummary = text }
  }

  private func applyInformation(_ delivery: InformationDelivery) {
    performanceInformationUpdates += 1
    performanceUIUpdates += 1
    informationScope = delivery.scope
    for value in delivery.values {
      switch value {
      case .input(let input):
        inputValue = input
        refreshInputSummary()
      case .tracks(let tracks):
        func selectionText(_ value: TrackSelectionValue) -> String {
          let applied = value.appliedTrack.map { String($0.value) } ?? "none"
          let status =
            value.reason.map { "\(value.availability), \($0)" }
            ?? String(describing: value.availability)
          return "\(value.requested) → \(applied) (\(status))"
        }
        let text =
          "Audio: \(selectionText(tracks.audioSelection)) · Video: \(selectionText(tracks.videoSelection))"
        if selectionSummary != text { selectionSummary = text }
      case .services(let received):
        receivedInformation = received
        refreshReceivedSummary()
      case .presentedProgram(let shown):
        let text =
          "Displayed (\(shown.state)): "
          + (shown.present.map { programNames($0).joined(separator: " / ") } ?? "unknown")
        if shownSummary != text { shownSummary = text }
      case .captionContent(let caption):
        let text =
          "Caption: \(caption.caption.text ?? String(describing: caption.caption.state)); superimpose: \(caption.superimpose.text ?? String(describing: caption.superimpose.state))"
        if captionSummary != text { captionSummary = text }
      case .progress(let position):
        performancePositionUpdates += 1
        recordingSeek.receive(position)
        refreshInputSummary()
      case .caption, .acquisitionDetails: break
      }
    }
  }

  func start() async {
    let session = await PlaybackSession()
    guard self.session == nil else { return }
    self.session = session
    #if DEBUG && os(macOS)
      let diagnosticStream = await session.videoDiagnostics()
      let sink = diagnosticLog
      let sessionID = diagnosticSessionID
      let windowID = diagnosticWindowID
      sink.offer(
        .init(
          kind: .startup, sessionID: sessionID, windowID: windowID,
          build: PlaybackBuildIdentity.load()))
      let diagnosticConsumer = Task {
        for await report in diagnosticStream {
          sink.offer(
            .init(kind: .video, sessionID: sessionID, windowID: windowID, video: .init(report)))
        }
      }
      defer {
        diagnosticConsumer.cancel()
        sink.offer(.init(kind: .close, sessionID: sessionID, windowID: windowID))
      }
    #endif
    try? await session.setCaptionResolution(displayCaptionResolution ? .display : .video)
    await session.setBroadcastRequest(.init(information: [.catalog, .resources, .events]))
    #if os(iOS)
      let pip = PictureInPictureAdapter(session: session, sourceView: pipSourceView)
      pip.restoreUserInterface = { [weak self] in
        guard let self else { return false }
        return await SampleAudioSession.restoreWindow(sourceView: self.pipSourceView)
      }
      self.pip = pip
      let audio = AudioSessionAdapter(
        session: session,
        audioSession: SampleAudioSession.session, policy: .manual)
      audio.prepareForResume = { (try? SampleAudioSession.activate()) != nil }
      audio.startObserving()
      self.audioSession = audio
      let pipUpdates = Task {
        for await update in pip.updates() {
          pipState = update.state
          pipIsPossible = update.isPossible
          pipStatus = String(describing: update.state)
          if Self.logsSamplePlayback {
            print(
              "[KirinoTest PiP] t=\(Date().timeIntervalSince1970) state=\(update.state) possible=\(update.isPossible) automaticPolicy=\(automaticPiP) adapterAutomatic=\(pip.automaticallyStartsFromInline) sceneActive=\(sceneIsActive) failure=\(String(describing: update.failure))"
            )
          }
        }
      }
      let audioUpdates = Task {
        for await update in audio.updates() {
          audioStatus =
            "\(update.state) / route accepted \(update.routeAccepted) / \(update.multichannelDeclaration)"
        }
      }
      defer {
        pipUpdates.cancel()
        audioUpdates.cancel()
      }
    #endif
    let information = Task {
      do {
        let observation = try await session.observeInformation([
          .input, .tracks, .services, .presentedProgram, .captionContent, .progress,
        ])
        defer { Task { await observation.cancel() } }
        for try await delivery in observation { applyInformation(delivery) }
      } catch { status = String(describing: error) }
    }
    let broadcast = Task {
      while !Task.isCancelled {
        playbackState = await session.state
        await refreshDVR()
        if let value = try? await session.broadcastSnapshot() {
          broadcastSummary =
            "Broadcast data: \(value.modules.count) modules, \(value.modules.reduce(0) { $0 + $1.resources.count }) resources"
        }
        try? await Task.sleep(for: .seconds(1))
      }
    }
    let presentation = Task {
      while !Task.isCancelled {
        do {
          let subscription = try await session.broadcastEvents()
          defer { Task { await subscription.cancel() } }
          for await update in subscription.updates {
            switch update {
            case .events(let values): presentedBroadcastEvents += values.count
            case .gap: _ = try await subscription.resynchronize()
            }
          }
        } catch { try? await Task.sleep(for: .seconds(1)) }
      }
    }
    let performance = Task {
      await PlaybackPerformanceRun.runIfRequested(model: self, session: session)
    }
    defer {
      information.cancel()
      broadcast.cancel()
      presentation.cancel()
      performance.cancel()
    }
    if brightHLGCaptions { try? await session.setHDRCaptionBrightness(.scaled(1.5)) }
    #if os(iOS)
      if CommandLine.arguments.contains("--pip-captions-off") {
        pipCaptions = false
        await session.setPictureInPictureCaptions(.off)
      }
    #endif
    let events = await session.events()
    if let flag = CommandLine.arguments.firstIndex(of: "--sample-fixture"),
      flag + 1 < CommandLine.arguments.count
    {
      input.text = URL.documentsDirectory.appending(path: CommandLine.arguments[flag + 1]).path
      muted = true
      await session.setMuted(true)
      await prepare()
    } else if let flag = CommandLine.arguments.firstIndex(of: "--sample-url"),
      flag + 1 < CommandLine.arguments.count
    {
      input.text = CommandLine.arguments[flag + 1]
      live = CommandLine.arguments.contains("--sample-live")
      muted = true
      await session.setMuted(true)
      await prepare()
    }
    for await event in events {
      #if DEBUG && os(macOS)
        switch event {
        case .state(let value):
          sink.offer(.init(kind: .state, sessionID: sessionID, windowID: windowID, state: value))
        case .diagnostic(let value):
          sink.offer(
            .init(kind: .error, sessionID: sessionID, windowID: windowID, error: .init(value)))
        case .failure(let value):
          sink.offer(
            .init(
              kind: .error, sessionID: sessionID, windowID: windowID,
              error: .init(value.diagnostic), recoveries: value.recoveries))
        default: break
        }
      #endif
      if case .state(let value) = event { playbackState = value }
      if case .catalog(let value) = event { catalog = value }
      if Self.logsSamplePlayback {
        switch event {
        case .state(let value):
          let observation = await session.observation()
          let activity = await session.outputActivity()
          print(
            "[KirinoTest Playback] t=\(Date().timeIntervalSince1970) state=\(value) clock=\(observation.position) normal=\(activity.activity) video=\(observation.videoFrames) nativeVideo=\(observation.nativeProducedVideoFrames) rendererFailed=\(observation.rendererFailed)"
          )
        case .diagnostic(let diagnostic):
          print("[KirinoTest Diagnostic] t=\(Date().timeIntervalSince1970) \(diagnostic)")
        default: break
        }
      }
    }
    await stopPlayback()
  }

  func setVisible(_ visible: Bool, plane: CaptionPlane) async {
    do {
      try await session?.setCaptionSettings(CaptionSettings(visible: visible), for: plane)
    } catch { status = String(describing: error) }
  }

  #if os(iOS)
    func scenePhaseChanged(_ phase: ScenePhase) async {
      sceneIsActive = phase == .active
      if Self.logsSamplePlayback {
        print(
          "[KirinoTest PiP scene] t=\(Date().timeIntervalSince1970) phase=\(phase) automaticPolicy=\(automaticPiP) adapterAutomatic=\(pip?.automaticallyStartsFromInline ?? false)"
        )
      }
      // An inactive scene still supplies the visible Home/PiP transition.
      await pip?.setInlinePresentationVisible(phase != .background)
      if sceneIsActive { await preparePiPIfNeeded() }
    }

    func automaticPiPChanged() async {
      pip?.automaticallyStartsFromInline = automaticPiP
      if automaticPiP { await preparePiPIfNeeded() }
    }

    private func preparePiPIfNeeded() async {
      guard sceneIsActive, automaticPiP,
        let session, let pip
      else { return }
      let operation = inputOperationID
      guard preparingPiPOperation != operation else { return }
      preparingPiPOperation = operation
      defer {
        if preparingPiPOperation == operation { preparingPiPOperation = nil }
      }
      let state = await session.state
      if Self.logsSamplePlayback {
        print(
          "[KirinoTest PiP prepare] t=\(Date().timeIntervalSince1970) playback=\(state) sceneActive=\(sceneIsActive) automaticPolicy=\(automaticPiP) currentInput=\(inputOperationID == operation)"
        )
      }
      guard inputOperationID == operation, sceneIsActive, automaticPiP,
        state == .playing || state == .paused
      else { return }
      pip.automaticallyStartsFromInline = automaticPiP
      do { try await pip.prepare() } catch {
        if inputOperationID == operation { pipStatus = String(describing: error) }
      }
    }
  #endif

  func prepare(buffering: Bool = true) async {
    guard let session, !isOpeningInput else { return }
    isOpeningInput = true
    let operation = UUID()
    inputOperationID = operation
    let file = input.selectedFile
    let previousFile = activeFile
    let text = input.text
    let isLive = live
    defer {
      withExtendedLifetime(previousFile) {}
      withExtendedLifetime(file) {}
      isOpeningInput = false
    }
    status = ""
    recordingSeek = RecordingSeekTimeline(state: .preparing)
    #if os(iOS)
      pip?.automaticallyStartsFromInline = false
      await pip?.invalidate()
      guard inputOperationID == operation else { return }
    #endif
    await session.stop()
    guard inputOperationID == operation else { return }
    activeFile = file
    do {
      let source: PlaybackSource
      if let url = URL(string: text), ["https", "http"].contains(url.scheme) {
        source = .http(HTTPRequest(url: url, kind: isLive ? .live : .recording))
      } else {
        source = .file(file?.url ?? URL(fileURLWithPath: text))
      }
      #if os(iOS)
        try SampleAudioSession.activate()
      #endif
      var resourceLimits = DVRResourceLimits(maxTotalBytes: 384 * 1024 * 1024)
      resourceLimits.exportPinBytes = 128 * 1024 * 1024
      resourceLimits.bootstrapBytes = 8 * 1024 * 1024
      resourceLimits.indexBytes = 8 * 1024 * 1024
      resourceLimits.indexEntries = 32768
      resourceLimits.snapshotBytes = 8 * 1024 * 1024
      let context = try PlaybackSourceContext(source)
      let preparedCatalog: PlaybackCatalog
      if buffering {
        preparedCatalog = try await session.prepare(
          context,
          buffering: PlaybackBufferConfiguration(
            pastBufferBytes: pastBufferBytes, futureBufferBytes: futureBufferBytes),
          resourceLimits: resourceLimits)
      } else {
        preparedCatalog = try await session.prepare(context)
      }
      guard inputOperationID == operation else { return }
      catalog = preparedCatalog
      if case .unsupported(.mmtTransport) = preparedCatalog.capabilities.buffering {
        status = "MMT録画は過去キャッシュに未対応のため、キャッシュなしで再生します。"
      }
      await refreshDVR()
      guard inputOperationID == operation else { return }
      try await session.play()
      #if os(iOS)
        if inputOperationID == operation { await preparePiPIfNeeded() }
      #endif
    } catch {
      guard inputOperationID == operation else { return }
      status = String(describing: error)
      await session.stop()
      if inputOperationID == operation { activeFile = nil }
    }
  }
}

struct PlayerView: View {
  @State private var model = PlayerModel()
  @State private var chooseFile = false
  @Environment(\.scenePhase) private var scenePhase
  var body: some View {
    @Bindable var input = model.input
    ScrollView {
      VStack {
        HStack {
          TextField("Decrypted TS file path or HTTP URL", text: $input.text)
            .textFieldStyle(.roundedBorder)
          Button("Open File") { chooseFile = true }
            .fixedSize()
            .accessibilityIdentifier("choose-playback-file")
        }
        .fileImporter(isPresented: $chooseFile, allowedContentTypes: [.data]) { result in
          switch result {
          case .success(let url):
            model.input.select(url)
            model.live = false
          case .failure(let error):
            let cocoa = error as NSError
            if cocoa.domain != NSCocoaErrorDomain || cocoa.code != NSUserCancelledError {
              model.status = String(describing: error)
            }
          }
        }
        Toggle("HTTP live", isOn: $model.live)
        HStack {
          Button("Open / Play") { Task { await model.prepare() } }
            .disabled(model.isOpeningInput)
          Button("Pause") { Task { await model.session?.pause() } }
          Button("Resume") { Task { try? await model.session?.play() } }
          Button("Stop") { Task { await model.stopPlayback() } }
        }
        if let session = model.session {
          VideoSurface(session: session).background {
            #if os(iOS)
              PiPSourceSurface(view: model.pipSourceView)
            #endif
          }.overlay {
            #if os(iOS)
              if model.pipState == .active {
                Color.black.overlay {
                  VStack(spacing: 12) {
                    Image(systemName: "pip")
                      .font(.system(size: 36))
                    Text("Playing in Picture in Picture")
                      .font(.subheadline)
                  }
                  .foregroundStyle(.gray)
                  .multilineTextAlignment(.center)
                  .padding()
                  .accessibilityElement(children: .combine)
                }
              }
            #endif
          }.aspectRatio(16 / 9, contentMode: .fit).background(
            .black)
        }
        SeekControls(model: model)
        DVRControls(model: model)
        Text(String(describing: model.playbackState))
        Text(model.status).font(.caption)
        Text(model.inputSummary).font(.caption)
        Text(model.selectionSummary).font(.caption)
        Text(model.receivedSummary).font(.caption)
        Text(model.shownSummary).font(.caption)
        Text(model.broadcastSummary)
        Text("Presented broadcast events: \(model.presentedBroadcastEvents)")
        Text(model.captionSummary).font(.caption)
        HStack {
          Button("Save HEIF") { Task { await model.captureImage() } }
          Toggle("HDR image as SDR", isOn: $model.mapImageToSDR)
          Toggle("Fixed curve on SDR screen", isOn: $model.fixedCurveOnSDRScreen)
          Toggle("Bright captions on HLG", isOn: $model.brightHLGCaptions)
          #if os(iOS)
            Button("Start PiP") {
              Task {
                do { try await model.pip?.start(seekMode: model.recordingSeek.seekMode) } catch {
                  model.pipStatus = String(describing: error)
                }
              }
            }
            Button("End PiP") { Task { await model.pip?.stop() } }
            Toggle("Automatic PiP", isOn: $model.automaticPiP)
              .onChange(of: model.automaticPiP) { _, _ in
                Task { await model.automaticPiPChanged() }
              }
            Toggle("PiP captions", isOn: $model.pipCaptions)
              .onChange(of: model.pipCaptions) { _, on in
                Task { await model.session?.setPictureInPictureCaptions(on ? .burnedIn : .off) }
              }
            Button("Declare multichannel") {
              do { try model.audioSession?.configureMultichannel(true) } catch {
                model.audioStatus = String(describing: error)
              }
            }
          #endif
        }
        #if os(iOS)
          Text(
            "PiP: \(model.pipStatus); possible: \(model.pipIsPossible); audio: \(model.audioStatus)"
          ).font(.caption)
        #endif
        HStack {
          Toggle("Mute", isOn: $model.muted)
            .onChange(of: model.muted) { _, value in
              Task { await model.session?.setMuted(value) }
            }
          Slider(value: $model.volume, in: 0...2)
            .onChange(of: model.volume) { _, value in
              Task { try? await model.session?.setVolume(Float(value)) }
            }
        }
        HStack {
          Picker("Caption resolution", selection: $model.displayCaptionResolution) {
            Text("Video").tag(false)
            Text("Display").tag(true)
          }
          .onChange(of: model.displayCaptionResolution) { _, value in
            Task {
              do {
                try await model.session?.setCaptionResolution(
                  value ? .display : .video)
              } catch { model.status = String(describing: error) }
            }
          }
          Toggle("Captions", isOn: $model.captions)
            .onChange(of: model.captions) { _, value in
              Task { await model.setVisible(value, plane: .caption) }
            }
          Toggle("Superimpose", isOn: $model.superimpose)
            .onChange(of: model.superimpose) { _, value in
              Task { await model.setVisible(value, plane: .superimpose) }
            }
        }
        Picker("Rate (recording)", selection: $model.rate) {
          ForEach([0.5, 1.0, 1.5, 2.0], id: \.self) {
            Text("\($0, specifier: "%.1f")×").tag($0)
          }
        }.disabled(model.live).onChange(of: model.rate) { _, value in
          Task { try? await model.session?.setRate(value) }
        }
      }.padding()
    }.task { await model.start() }
      .onChange(of: scenePhase, initial: true) { _, phase in
        #if DEBUG && os(macOS)
          switch phase {
          case .active: model.recordWindowContext(.active)
          case .inactive: model.recordWindowContext(.inactive)
          case .background: model.recordWindowContext(.background)
          @unknown default: break
          }
        #endif
        #if os(iOS)
          Task { await model.scenePhaseChanged(phase) }
        #endif
      }
      .fileExporter(
        isPresented: $model.exportImage, document: model.imageDocument,
        contentType: .heic, defaultFilename: "kirino-frame"
      ) { result in
        if case .failure(let error) = result { model.status = String(describing: error) }
        model.imageDocument = nil
      }
  }
}

#if os(macOS)
  private struct VideoSurface: NSViewRepresentable {
    let session: PlaybackSession
    func makeNSView(context: Context) -> Surface { Surface(session: session) }
    func updateNSView(_ view: Surface, context: Context) {}
    final class Surface: NSView {
      let session: PlaybackSession
      private var captionBinding: CaptionDisplayBinding?
      init(session: PlaybackSession) {
        self.session = session
        super.init(frame: .zero)
        wantsLayer = true
        if let display = session.displayLayer { layer?.addSublayer(display) }
        layer?.addSublayer(session.captionOverlay.layer)
        captionBinding = CaptionDisplayBinding(session: session, view: self)
      }
      required init?(coder: NSCoder) { nil }
      override func layout() {
        super.layout()
        session.displayLayer?.frame = bounds
        session.captionOverlay.layout(in: bounds)
      }
    }
  }
#else
  private struct PiPSourceSurface: UIViewRepresentable {
    let view: PictureInPictureSourceView
    func makeUIView(context: Context) -> PictureInPictureSourceView { view }
    func updateUIView(_ view: PictureInPictureSourceView, context: Context) {}
  }
  private struct VideoSurface: UIViewRepresentable {
    let session: PlaybackSession
    func makeUIView(context: Context) -> Surface { Surface(session: session) }
    func updateUIView(_ view: Surface, context: Context) {}
    final class Surface: UIView {
      let session: PlaybackSession
      private var captionBinding: CaptionDisplayBinding?
      init(session: PlaybackSession) {
        self.session = session
        super.init(frame: .zero)
        backgroundColor = .black
        isOpaque = true
        if let display = session.displayLayer { layer.addSublayer(display) }
        layer.addSublayer(session.captionOverlay.layer)
        captionBinding = CaptionDisplayBinding(session: session, view: self)
      }
      required init?(coder: NSCoder) { nil }
      override func layoutSubviews() {
        super.layoutSubviews()
        session.displayLayer?.frame = bounds
        session.captionOverlay.layout(in: bounds)
      }
    }
  }
#endif

struct SnapshotDocument: FileDocument {
  static var readableContentTypes: [UTType] { [.heic] }
  let data: Data
  init(data: Data) { self.data = data }
  init(configuration: ReadConfiguration) throws {
    guard let data = configuration.file.regularFileContents else {
      throw CocoaError(.fileReadCorruptFile)
    }
    self.data = data
  }
  func fileWrapper(configuration: WriteConfiguration) throws -> FileWrapper {
    FileWrapper(regularFileWithContents: data)
  }
}
