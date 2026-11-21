// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation
import KirinoPlayer
import SwiftUI

struct RecordingSeekTimeline {
  enum Interaction { case following, draft, dragging, seeking }
  enum Mode: String, CaseIterable {
    case time = "Time"
    case bytes = "Bytes"
  }
  enum Target {
    case elapsed(PlaybackTime, RecordingSeekMode)
    case byteFraction(Double)
  }
  var generation = UUID()
  var state: PlaybackState = .idle
  var snapshot: PlaybackPositionSnapshot?
  var elapsedLabel = "unknown"
  var durationLabel = "unknown"
  var mode = Mode.time
  var seekMode = RecordingSeekMode.approximate
  var modeWasChosen = false
  var interaction = Interaction.following
  var draftSeconds = 0.0
  var duration: Double { recordingCMTime(snapshot?.recordingTime?.duration)?.seconds ?? 0 }
  var elapsed: Double? { elapsedTime?.seconds }
  private var isAtEndOfInput: Bool {
    state == .ended && snapshot?.bytePosition?.basis == .endOfInput
  }
  private var elapsedTime: CMTime? {
    if isAtEndOfInput, let knownEnd { return knownEnd }
    return recordingCMTime(snapshot?.elapsed)
  }
  private var knownEnd: CMTime? {
    guard let snapshot else { return nil }
    let durationEnd = recordingCMTime(snapshot.recordingTime?.duration).flatMap {
      $0.value > 0 ? $0 : nil
    }
    let observedStart =
      snapshot.recordingTime?.originObserved == true ? snapshot.recordingTime?.observedStart : nil
    let origin =
      recordingCMTime(snapshot.recordingStart.mediaOrigin) ?? recordingCMTime(observedStart)
    guard let origin, let end = recordingCMTime(snapshot.knownTimeRange?.end) else {
      return durationEnd
    }
    let rangeEnd = CMTimeSubtract(end, origin)
    guard rangeEnd.isNumeric, rangeEnd.value > 0 else { return durationEnd }
    if let durationEnd, CMTimeCompare(durationEnd, rangeEnd) < 0 { return durationEnd }
    return rangeEnd
  }
  var upper: Double { mode == .bytes ? 1 : max(0, duration) }
  var selectedSeconds: Double {
    interaction == .following
      ? (mode == .bytes ? snapshot?.bytePosition?.fraction ?? 0 : elapsed ?? 0)
      : min(max(draftSeconds, 0), upper)
  }
  var timeCapability: PlaybackSeekCapability? {
    seekMode == .exact
      ? snapshot?.seekCapabilities.exactElapsed : snapshot?.seekCapabilities.elapsed
  }
  var canSeek: Bool {
    guard interaction != .seeking else { return false }
    return mode == .bytes
      ? snapshot?.seekCapabilities.byteFraction == .available
      : timeCapability == .available && duration > 0
  }
  var unavailableReason: String? {
    guard let snapshot else { return "Open a recording to seek." }
    let capability = mode == .bytes ? snapshot.seekCapabilities.byteFraction : timeCapability
    if mode == .time, capability == .unavailable(.approximationUnavailable) {
      return "A measured byte rate or recording duration is not available."
    }
    if capability != .available {
      return mode == .bytes
        ? "Byte seeking is unavailable for this input."
        : "Time seeking is unavailable for this input."
    }
    if mode == .time && duration <= 0 { return "The recording duration is not known yet." }
    return nil
  }
  mutating func receive(_ value: PlaybackPositionSnapshot) {
    if let snapshot, snapshot.sourceID == value.sourceID, snapshot.revision > value.revision {
      return
    }
    if snapshot?.sourceID != value.sourceID {
      generation = UUID()
      interaction = .following
      modeWasChosen = false
      seekMode = .approximate
    }
    let previousElapsed = elapsed?.rounded(.down)
    let previousDuration = duration > 0 ? duration.rounded(.down) : nil
    snapshot = value
    state = value.state
    if previousElapsed != elapsed?.rounded(.down) { elapsedLabel = recordingTimeLabel(elapsed) }
    if previousDuration != (duration > 0 ? duration.rounded(.down) : nil) {
      durationLabel = recordingTimeLabel(duration > 0 ? duration : nil)
    }
    if !modeWasChosen, interaction == .following,
      state != .idle, state != .preparing, state != .failed
    {
      if duration > 0, value.seekCapabilities.elapsed == .available {
        mode = .time
      } else if value.seekCapabilities.byteFraction == .available {
        mode = .bytes
      }
    }
  }
  mutating func selectMode(_ value: Mode) {
    mode = value
    modeWasChosen = true
    interaction = .following
  }
  mutating func updateDraft(_ value: Double) {
    guard canSeek, value.isFinite else { return }
    draftSeconds = min(max(value, 0), upper)
    if interaction != .dragging { interaction = .draft }
  }
  func sliderTarget(at seconds: Double) -> Target? {
    guard canSeek, seconds.isFinite else { return nil }
    if mode == .bytes { return .byteFraction(seconds) }
    let time = CMTime(seconds: max(0, min(seconds, duration.nextDown)), preferredTimescale: 90000)
    guard time.isNumeric else { return nil }
    return .elapsed(PlaybackTime(value: time.value, timescale: time.timescale), seekMode)
  }
  func skipTarget(seconds: Double) -> Target? {
    guard let elapsedTime, seconds.isFinite else { return nil }
    let interval = CMTime(seconds: seconds, preferredTimescale: 90000)
    let requested = CMTimeAdd(elapsedTime, interval)
    guard requested.isNumeric else { return nil }
    if seconds > 0 {
      guard state != .ended else { return nil }
      if let knownEnd, CMTimeCompare(requested, knownEnd) >= 0 {
        return snapshot?.seekCapabilities.byteFraction == .available ? .byteFraction(1) : nil
      }
    }
    let mode: RecordingSeekMode
    if timeCapability == .available {
      mode = seekMode
    } else if seconds < 0, isAtEndOfInput, snapshot?.seekCapabilities.exactElapsed == .available {
      // Explicit EOF retires the decoder and its approximate seek scope.
      mode = .exact
    } else {
      return nil
    }
    let target = requested.value < 0 ? CMTime.zero : requested
    return .elapsed(PlaybackTime(value: target.value, timescale: target.timescale), mode)
  }
}
extension PlayerModel {
  func seekRecording(to value: Double) async {
    guard let session, let target = recordingSeek.sliderTarget(at: value) else { return }
    recordingSeek.draftSeconds = value
    recordingSeek.interaction = .seeking
    await seekRecording(target, in: session)
  }
  func skipRecording(seconds: Double) async {
    guard let session, let target = recordingSeek.skipTarget(seconds: seconds) else { return }
    await seekRecording(target, in: session)
  }
  private func seekRecording(_ target: RecordingSeekTimeline.Target, in session: PlaybackSession)
    async
  {
    let generation = UUID()
    recordingSeek.generation = generation
    do {
      let actual: PlaybackPositionSnapshot
      switch target {
      case .elapsed(let time, let mode):
        actual = try await session.seek(toElapsed: time, mode: mode).actual
      case .byteFraction(let fraction):
        actual = try await session.seek(toByteFraction: fraction).actual
      }
      guard recordingSeek.generation == generation else { return }
      recordingSeek.receive(actual)
      recordingSeek.interaction = .following
    } catch {
      guard recordingSeek.generation == generation else { return }
      recordingSeek.interaction = .following
      status = String(describing: error)
    }
  }
  func stopPlayback() async {
    let operation = UUID()
    inputOperationID = operation
    let file = activeFile
    defer { withExtendedLifetime(file) {} }
    recordingSeek = RecordingSeekTimeline()
    #if os(iOS)
      pip?.automaticallyStartsFromInline = false
      await pip?.invalidate()
      guard inputOperationID == operation else { return }
    #endif
    await session?.stop()
    if inputOperationID == operation { activeFile = nil }
  }
}

struct SeekControls: View {
  @Bindable var model: PlayerModel

  var body: some View {
    VStack(alignment: .leading) {
      Picker(
        "Seek by",
        selection: Binding(
          get: { model.recordingSeek.mode },
          set: { model.recordingSeek.selectMode($0) })
      ) {
        ForEach(RecordingSeekTimeline.Mode.allCases, id: \.self) { Text($0.rawValue).tag($0) }
      }.pickerStyle(.segmented)
      if model.recordingSeek.mode == .time {
        Picker("Time seek", selection: $model.recordingSeek.seekMode) {
          Text("Exact").tag(RecordingSeekMode.exact)
          Text("Approximate").tag(RecordingSeekMode.approximate)
        }.pickerStyle(.segmented)
      }
      RecordingStartDetails(information: model.recordingSeek.snapshot?.recordingStart)
      HStack {
        Button("−10 s") { Task { await model.skipRecording(seconds: -10) } }
          .disabled(model.recordingSeek.skipTarget(seconds: -10) == nil)
        Button("+10 s") { Task { await model.skipRecording(seconds: 10) } }
          .disabled(model.recordingSeek.skipTarget(seconds: 10) == nil)
      }
      if let reason = model.recordingSeek.unavailableReason {
        Text(reason).font(.caption)
      } else {
        HStack {
          Slider(
            value: Binding(
              get: { model.recordingSeek.selectedSeconds },
              set: { model.recordingSeek.updateDraft($0) }),
            in: 0...max(model.recordingSeek.upper, 0.000001),
            onEditingChanged: { editing in
              if editing {
                model.recordingSeek.draftSeconds = model.recordingSeek.selectedSeconds
                model.recordingSeek.interaction = .dragging
              } else if model.recordingSeek.interaction == .dragging {
                model.recordingSeek.interaction = .draft
                let target = model.recordingSeek.selectedSeconds
                Task { await model.seekRecording(to: target) }
              }
            }
          ).accessibilityLabel("Recording position")
          Button("Seek") {
            let target = model.recordingSeek.selectedSeconds
            Task { await model.seekRecording(to: target) }
          }
        }.disabled(!model.recordingSeek.canSeek)
        if model.recordingSeek.mode == .bytes {
          Text(
            model.recordingSeek.interaction != .following
              || model.recordingSeek.snapshot?.bytePosition?.fraction != nil
              ? String(format: "%.2f %%", model.recordingSeek.selectedSeconds * 100)
              : "Byte position is not available yet."
          )
          .monospacedDigit().font(.caption)
        } else if model.recordingSeek.interaction != .following {
          Text("Seek to \(recordingTimeLabel(model.recordingSeek.selectedSeconds))")
            .monospacedDigit().font(.caption)
        }
        if model.recordingSeek.interaction == .seeking {
          Text("Seeking…").font(.caption)
        }
      }
      Text("\(model.recordingSeek.elapsedLabel) / \(model.recordingSeek.durationLabel)")
        .monospacedDigit().font(.caption)
    }
  }

}

private func recordingCMTime(_ time: PlaybackTime?) -> CMTime? {
  guard let time, time.valid else { return nil }
  return CMTime(value: time.value, timescale: time.timescale)
}

private func recordingTimeLabel(_ seconds: Double?) -> String {
  guard let seconds, seconds.isFinite else { return "unknown" }
  let rounded = max(seconds, 0).rounded(.down)
  let hours = (rounded / 3600).rounded(.down)
  let minutes = (rounded.truncatingRemainder(dividingBy: 3600) / 60).rounded(.down)
  let remainder = rounded.truncatingRemainder(dividingBy: 60)
  return hours > 0
    ? String(format: "%.0f:%02.0f:%02.0f", hours, minutes, remainder)
    : String(format: "%.0f:%02.0f", minutes, remainder)
}
