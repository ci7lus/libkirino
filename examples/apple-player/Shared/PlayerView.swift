// SPDX-License-Identifier: MPL-2.0
import AVFoundation
import KirinoPlayer
import SwiftUI

@MainActor @Observable final class PlayerModel {
  var session: PlaybackSession?
  var input = ""
  var status = "idle"
  var muted = false
  var captions = true
  var rate = 1.0
  var volume = 1.0
  var live = false
  var catalog: PlaybackCatalog?
  var inputSummary = ""
  var selectionSummary = ""
  var receivedSummary = ""
  var shownSummary = ""
  var receivedRevision: InformationStamp?
  private var receivedState: InformationState?
  private var informationUpdate: InformationUpdate?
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
        receivedSummary =
          "Received: "
          + received.programs.flatMap {
            $0.shortEvents.map { "\($0.language): \($0.name.utf8)" }
          }.joined(separator: " / ")
      }
    }
    if scopeChanged || previous?.revisions.presentation != update.revisions.presentation
      || previous?.revisions.clock != update.revisions.clock
      || previous?.revisions.program != update.revisions.program
      || previous?.revisions.tracks != update.revisions.tracks
    {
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
    self.session = session
    let information = Task {
      for await update in session.informationUpdates() {
        await refreshInformation(session, update: update)
      }
    }
    defer { information.cancel() }
    for await event in await session.events() {
      if case .state(let value) = event { status = String(describing: value) }
      if case .catalog(let value) = event { catalog = value }
    }
    await session.stop()
    self.session = nil
  }

  func prepare() async {
    guard let session else { return }
    do {
      let source: PlaybackSource
      if let url = URL(string: input), ["https", "http"].contains(url.scheme) {
        source = .http(HTTPRequest(url: url, kind: live ? .live : .recording))
      } else {
        source = .file(URL(fileURLWithPath: input))
      }
      catalog = try await session.prepare(source)
      try await session.play()
    } catch { status = String(describing: error) }
  }
}

struct PlayerView: View {
  @State private var model = PlayerModel()
  var body: some View {
    VStack {
      TextField("Decrypted TS file path or HTTP URL", text: $model.input)
        .textFieldStyle(.roundedBorder)
      Toggle("HTTP live", isOn: $model.live)
      if let session = model.session {
        VideoSurface(session: session).aspectRatio(16 / 9, contentMode: .fit).background(
          .black)
      }
      Text(model.status)
      Text(model.inputSummary).font(.caption)
      Text(model.selectionSummary).font(.caption)
      Text(model.receivedSummary).font(.caption)
      Text(model.shownSummary).font(.caption)
      HStack {
        Button("Open / Play") { Task { await model.prepare() } }
        Button("Pause") { Task { await model.session?.pause() } }
        Button("Resume") { Task { try? await model.session?.play() } }
        Button("Stop") { Task { await model.session?.stop() } }
      }
      HStack {
        Toggle("Mute", isOn: $model.muted)
          .onChange(of: model.muted) { _, value in
            Task { await model.session?.setMuted(value) }
          }
        Toggle("Captions", isOn: $model.captions)
          .onChange(of: model.captions) { _, value in
            Task { await model.session?.setCaptionsVisible(value) }
          }
        Slider(value: $model.volume, in: 0...1)
          .onChange(of: model.volume) { _, value in
            Task { try? await model.session?.setVolume(Float(value)) }
          }
      }
      Picker("Rate (recording)", selection: $model.rate) {
        ForEach([0.5, 1.0, 1.5, 2.0], id: \.self) {
          Text("\($0, specifier: "%.1f")×").tag($0)
        }
      }.disabled(model.live).onChange(of: model.rate) { _, value in
        Task { try? await model.session?.setRate(value) }
      }
    }.padding().task { await model.start() }
  }
}

#if os(macOS)
  private struct VideoSurface: NSViewRepresentable {
    let session: PlaybackSession
    func makeNSView(context: Context) -> Surface { Surface(session: session) }
    func updateNSView(_ view: Surface, context: Context) {}
    final class Surface: NSView {
      let session: PlaybackSession
      init(session: PlaybackSession) {
        self.session = session
        super.init(frame: .zero)
        wantsLayer = true
        if let display = session.displayLayer { layer?.addSublayer(display) }
        layer?.addSublayer(session.captionOverlay.layer)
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
  private struct VideoSurface: UIViewRepresentable {
    let session: PlaybackSession
    func makeUIView(context: Context) -> Surface { Surface(session: session) }
    func updateUIView(_ view: Surface, context: Context) {}
    final class Surface: UIView {
      let session: PlaybackSession
      init(session: PlaybackSession) {
        self.session = session
        super.init(frame: .zero)
        if let display = session.displayLayer { layer.addSublayer(display) }
        layer.addSublayer(session.captionOverlay.layer)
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
