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
  var generation = UUID()
  var state: PlaybackState = .idle
  var snapshot: PlaybackPositionSnapshot?
  var elapsedLabel = "unknown"
  var durationLabel = "unknown"
  var mode = Mode.time
  var seekMode = RecordingSeekMode.exact
  var modeWasChosen = false
  var interaction = Interaction.following
  var draftSeconds = 0.0
  var duration: Double {
    snapshot?.recordingTime?.duration.map { Double($0.value) / Double($0.timescale) } ?? 0
  }
  var elapsed: Double? { snapshot?.elapsed.map { Double($0.value) / Double($0.timescale) } }
  var upper: Double { mode == .bytes ? 1 : max(0, duration) }
  var selectedSeconds: Double {
    interaction == .following
      ? (mode == .bytes ? snapshot?.bytePosition?.fraction ?? 0 : elapsed ?? 0)
      : min(max(draftSeconds, 0), upper)
  }
  var timeCapability: PlaybackSeekCapability? {
    seekMode == .exact
      ? snapshot?.seekCapabilities.elapsed : snapshot?.seekCapabilities.approximateElapsed
  }
  var timeSeekAvailable: Bool { timeCapability == .available && snapshot?.elapsed != nil }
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
    if snapshot?.sourceID != value.sourceID {
      generation = UUID()
      interaction = .following
      modeWasChosen = false
      seekMode = .exact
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
  func target(at seconds: Double) -> PlaybackTime? {
    guard seconds.isFinite else { return nil }
    let time = CMTime(seconds: max(0, min(seconds, duration.nextDown)), preferredTimescale: 90000)
    guard time.isNumeric else { return nil }
    return PlaybackTime(value: time.value, timescale: time.timescale)
  }
}
extension PlayerModel {
  func seekRecording(to value: Double) async {
    guard let session, recordingSeek.canSeek else { return }
    let generation = recordingSeek.generation
    let mode = recordingSeek.mode
    recordingSeek.draftSeconds = value
    recordingSeek.interaction = .seeking
    do {
      let actual: PlaybackPositionSnapshot
      if mode == .bytes {
        actual = try await session.seek(toByteFraction: value).actual
      } else if let target = recordingSeek.target(at: value) {
        actual = try await session.seek(toElapsed: target, mode: recordingSeek.seekMode).actual
      } else {
        return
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
  func skipRecording(seconds: Double) async {
    guard let session, recordingSeek.timeSeekAvailable, let elapsed = recordingSeek.elapsed else {
      return
    }
    do {
      let target = max(0, elapsed + seconds)
      let time = CMTime(seconds: target, preferredTimescale: 90000)
      guard time.isNumeric else { return }
      let actual = try await session.seek(
        toElapsed: PlaybackTime(value: time.value, timescale: time.timescale),
        mode: recordingSeek.seekMode
      ).actual
      recordingSeek.receive(actual)
    } catch { status = String(describing: error) }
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
        Button("+10 s") { Task { await model.skipRecording(seconds: 10) } }
      }.disabled(!model.recordingSeek.timeSeekAvailable)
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
