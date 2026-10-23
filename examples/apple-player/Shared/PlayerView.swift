// SPDX-License-Identifier: MPL-2.0
import AVFoundation
import KirinoPlayer
import SwiftUI
import UniformTypeIdentifiers

@MainActor @Observable final class PlayerModel {
  var session: PlaybackSession?
  var input = ""
  var status = ""
  var playbackState = PlaybackState.idle
  var captionGeometryError: String?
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
  var selectedDVRRange = 0
  var catchUpReturn = false
  var chooseTSFolder = false
  var saveRecording = false
  var recordingJob: TSWriteJob?
  var storageSummary = ""
  var recordingSeek = RecordingSeekTimeline()

  var imageDocument: SnapshotDocument?
  var exportImage = false
  #if os(iOS)
    let pipSourceView = PictureInPictureSourceView(frame: .zero)
    var pip: PictureInPictureAdapter?
    var audioSession: AudioSessionAdapter?
    var pipState = PictureInPictureState.unavailable
    var pipStatus = "unavailable"
    var audioStatus = "inactive"
  #endif

  func captureImage() async {
    guard let session else { return }
    do {
      let image = try await session.captureImage(ImageCaptureRequest(encoding: .png))
      guard let data = image.encodedData else { return }
      imageDocument = SnapshotDocument(data: data)
      exportImage = true
    } catch { status = String(describing: error) }
  }

  var catalog: PlaybackCatalog? {
    didSet { refreshReceivedSummary() }
  }
  var inputSummary = ""
  var selectionSummary = ""
  var receivedSummary = ""
  var shownSummary = ""
  var receivedRevision: InformationStamp?
  private var receivedState: InformationState?
  private var receivedInformation: ServiceInformationSnapshot?
  private var informationUpdate: InformationUpdate?
  private func refreshReceivedSummary() {
    let label = "Received selected service p/f: "
    guard let received = receivedInformation, let catalog,
      received.stamp.observation?.source == catalog.sourceID,
      let service = received.services.first(where: { $0.actual && $0.id == catalog.serviceID }
      )
    else {
      receivedSummary = label + "unknown"
      return
    }
    let programs = received.programs.filter {
      $0.actual && $0.transportStreamID == service.transportStreamID
        && $0.serviceID == service.serviceID
        && (service.originalNetworkID == nil
          || $0.originalNetworkID == service.originalNetworkID)
    }
    receivedSummary =
      label
      + [false, true].map { following in
        let names = programs.filter { $0.following == following }.flatMap {
          $0.shortEvents.map { "\($0.language): \($0.name.utf8)" }
        }.joined(separator: " / ")
        return
          "\(following ? "Following" : "Current"): \(names.isEmpty ? "unknown" : names)"
      }.joined(separator: " / ")
  }

  private func refreshInformation(_ session: PlaybackSession, update: InformationUpdate) async {
    let previous = informationUpdate
    let scopeChanged = previous == nil || previous?.observation != update.observation
    if scopeChanged || previous?.revisions.input != update.revisions.input
      || previous?.revisions.clock != update.revisions.clock
    {
      let input = await session.inputInformation()
      let duration =
        input.recordingTime?.duration.map {
          String(format: "%.3f s", Double($0.value) / Double($0.timescale))
        } ?? "unknown"
      let range =
        input.capabilities?.knownTimeRange.map {
          String(
            format: "%.3f–%.3f s", Double($0.start.value) / Double($0.start.timescale),
            Double($0.end.value) / Double($0.end.timescale))
        } ?? "unknown"
      inputSummary =
        "Input: \(String(describing:input.format?.outer)) / \(String(describing:input.format?.inner)); bytes \(input.capabilities?.byteLength.map(String.init) ?? "unknown"); duration \(duration) (\(String(describing:input.recordingTime?.confidence))); seek \(String(describing:input.capabilities?.timeSeek)), range \(range)"
    }
    if scopeChanged || previous?.revisions.tracks != update.revisions.tracks {
      let tracks = await session.trackInformation()
      selectionSummary =
        "Audio: \(tracks.audioSelection.requested) → \(String(describing:tracks.audioSelection.appliedTrack?.value)) (\(tracks.audioSelection.availability)); video: \(tracks.videoSelection.requested) → \(String(describing:tracks.videoSelection.appliedTrack?.value)) (\(tracks.videoSelection.availability))"
    }
    if scopeChanged || previous?.revisions.serviceContent != update.revisions.serviceContent
      || previous?.revisions.serviceState != update.revisions.serviceState
      || receivedState == .limited
    {
      let received = await session.serviceInformation()
      if received.stamp != receivedRevision || received.state != receivedState {
        receivedRevision = received.stamp
        receivedState = received.state
        receivedInformation = received
        refreshReceivedSummary()
      }
    }
    if scopeChanged || previous?.revisions.presentation != update.revisions.presentation
      || previous?.revisions.clock != update.revisions.clock
      || previous?.revisions.program != update.revisions.program
      || previous?.revisions.tracks != update.revisions.tracks
    {
      let caption = await session.captionInformation()
      captionSummary =
        "Caption: \(caption.caption.text ?? String(describing: caption.caption.state)); superimpose: \(caption.superimpose.text ?? String(describing: caption.superimpose.state))"
      let shown = await session.presentedProgramInformation()
      shownSummary =
        "Displayed (\(shown.state)): "
        + (shown.present?.shortEvents.map { "\($0.language): \($0.name.utf8)" }.joined(
          separator: " / ") ?? "unknown")
    }
    informationUpdate = update
  }

  func start() async {
    let session = await PlaybackSession()
    guard self.session == nil else { return }
    self.session = session
    await session.setBroadcastRequest(.init(information: [.catalog, .resources, .events]))
    #if os(iOS)
      let pip = PictureInPictureAdapter(session: session, sourceView: pipSourceView)
      pip.restoreUserInterface = { await SampleAudioSession.restoreWindow() }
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
          pipStatus = String(describing: update.state)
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
      for await update in session.informationUpdates() {
        await refreshInformation(session, update: update)
        await refreshDVR()
      }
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
    defer {
      information.cancel()
      broadcast.cancel()
      presentation.cancel()
    }
    for await event in await session.events() {
      if case .state(let value) = event { playbackState = value }
      if case .catalog(let value) = event { catalog = value }
      recordingSeek.receive(event)
    }

  }

  func setVisible(_ visible: Bool, plane: CaptionPlane) async {
    do {
      try await session?.setCaptionSettings(CaptionSettings(visible: visible), for: plane)
    } catch { status = String(describing: error) }
  }

  func prepare() async {
    guard let session else { return }
    status = ""
    recordingSeek = RecordingSeekTimeline(state: .preparing)
    do {
      let source: PlaybackSource
      if let url = URL(string: input), ["https", "http"].contains(url.scheme) {
        source = .http(HTTPRequest(url: url, kind: live ? .live : .recording))
      } else {
        source = .file(URL(fileURLWithPath: input))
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
      catalog = try await session.prepare(
        source,
        buffering: PlaybackBufferConfiguration(
          pastBufferBytes: pastBufferBytes, futureBufferBytes: futureBufferBytes),
        resourceLimits: resourceLimits)
      await refreshDVR()
      try await session.play()
    } catch { status = String(describing: error) }
  }
}

struct PlayerView: View {
  @State private var model = PlayerModel()
  var body: some View {
    ScrollView {
      VStack {
        TextField("Decrypted TS file path or HTTP URL", text: $model.input)
          .textFieldStyle(.roundedBorder)
        Toggle("HTTP live", isOn: $model.live)
        if let session = model.session {
          VideoSurface(
            session: session,
            video: model.catalog?.tracks.first { $0.kind == .video }?.video,
            onGeometryFailure: { model.captionGeometryError = $0 }
          ).background {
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
        if let error = model.captionGeometryError { Text(error).font(.caption) }
        Text(model.inputSummary).font(.caption)
        Text(model.selectionSummary).font(.caption)
        Text(model.receivedSummary).font(.caption)
        Text(model.shownSummary).font(.caption)
        Text(model.broadcastSummary)
        Text("Presented broadcast events: \(model.presentedBroadcastEvents)")
        Text(model.captionSummary).font(.caption)
        HStack {
          Button("Open / Play") { Task { await model.prepare() } }
          Button("Pause") { Task { await model.session?.pause() } }
          Button("Resume") { Task { try? await model.session?.play() } }
          Button("Stop") { Task { await model.stopPlayback() } }
        }
        HStack {
          Button("Save PNG") { Task { await model.captureImage() } }
          #if os(iOS)
            Button("Start PiP") {
              Task {
                do { try await model.pip?.start() } catch {
                  model.pipStatus = String(describing: error)
                }
              }
            }
            Button("End PiP") { Task { await model.pip?.stop() } }
            Button("Declare multichannel") {
              do { try model.audioSession?.configureMultichannel(true) } catch {
                model.audioStatus = String(describing: error)
              }
            }
          #endif
        }
        #if os(iOS)
          Text("PiP: \(model.pipStatus); audio: \(model.audioStatus)").font(.caption)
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
      .fileExporter(
        isPresented: $model.exportImage, document: model.imageDocument,
        contentType: .png, defaultFilename: "kirino-frame"
      ) { result in
        if case .failure(let error) = result { model.status = String(describing: error) }
        model.imageDocument = nil
      }
  }
}

@MainActor private func requestCaptionGeometry(
  session: PlaybackSession, bounds: CGRect, scale: CGFloat,
  video: TrackVideoMetadata?, failure: @escaping @MainActor (String?) -> Void
) -> Task<Void, Never>? {
  guard bounds.width > 0, bounds.height > 0 else { return nil }
  do {
    let size =
      video?.width.flatMap { width in
        video?.height.map { CGSize(width: Int(width), height: Int($0)) }
      } ?? bounds.size
    let target = try CaptionGeometry.forDisplay(
      pointSize: bounds.size, backingScale: scale, videoSize: size,
      sarNumerator: video?.sarNumerator ?? 1, sarDenominator: video?.sarDenominator ?? 1)
    return Task {
      do {
        try await session.setCaptionTarget(target, for: .normal)
        if !Task.isCancelled { failure(nil) }
      } catch { if !Task.isCancelled { failure(String(describing: error)) } }
    }
  } catch {
    failure(String(describing: error))
    return nil
  }
}

#if os(macOS)
  private struct VideoSurface: NSViewRepresentable {
    let session: PlaybackSession
    let video: TrackVideoMetadata?
    let onGeometryFailure: @MainActor (String?) -> Void
    func makeNSView(context: Context) -> Surface {
      Surface(session: session, video: video, onGeometryFailure: onGeometryFailure)
    }
    func updateNSView(_ view: Surface, context: Context) {
      view.video = video
      view.needsLayout = true
    }
    final class Surface: NSView {
      let session: PlaybackSession
      var video: TrackVideoMetadata?
      let onGeometryFailure: @MainActor (String?) -> Void
      private var targetTask: Task<Void, Never>?
      init(
        session: PlaybackSession, video: TrackVideoMetadata?,
        onGeometryFailure: @escaping @MainActor (String?) -> Void
      ) {
        self.video = video
        self.onGeometryFailure = onGeometryFailure
        self.session = session
        super.init(frame: .zero)
        wantsLayer = true
        if let display = session.displayLayer { layer?.addSublayer(display) }
        layer?.addSublayer(session.captionOverlay.layer)
      }
      required init?(coder: NSCoder) { nil }
      override func viewDidChangeBackingProperties() {
        super.viewDidChangeBackingProperties()
        needsLayout = true
      }
      override func layout() {
        super.layout()
        session.displayLayer?.frame = bounds
        session.captionOverlay.layout(in: bounds)
        targetTask?.cancel()
        targetTask = requestCaptionGeometry(
          session: session, bounds: bounds, scale: window?.backingScaleFactor ?? 1,
          video: video, failure: onGeometryFailure)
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
    let video: TrackVideoMetadata?
    let onGeometryFailure: @MainActor (String?) -> Void
    func makeUIView(context: Context) -> Surface {
      Surface(session: session, video: video, onGeometryFailure: onGeometryFailure)
    }
    func updateUIView(_ view: Surface, context: Context) {
      view.video = video
      view.setNeedsLayout()
    }
    final class Surface: UIView {
      let session: PlaybackSession
      var video: TrackVideoMetadata?
      let onGeometryFailure: @MainActor (String?) -> Void
      private var targetTask: Task<Void, Never>?
      init(
        session: PlaybackSession, video: TrackVideoMetadata?,
        onGeometryFailure: @escaping @MainActor (String?) -> Void
      ) {
        self.video = video
        self.onGeometryFailure = onGeometryFailure
        self.session = session
        super.init(frame: .zero)
        backgroundColor = .black
        isOpaque = true
        if let display = session.displayLayer { layer.addSublayer(display) }
        layer.addSublayer(session.captionOverlay.layer)
      }
      required init?(coder: NSCoder) { nil }
      override func layoutSubviews() {
        super.layoutSubviews()
        session.displayLayer?.frame = bounds
        session.captionOverlay.layout(in: bounds)
        targetTask?.cancel()
        targetTask = requestCaptionGeometry(
          session: session, bounds: bounds,
          scale: window?.screen.scale ?? traitCollection.displayScale, video: video,
          failure: onGeometryFailure)
      }
    }
  }
#endif

struct SnapshotDocument: FileDocument {
  static var readableContentTypes: [UTType] { [.png] }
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
