// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation
import KirinoPlayer
import SwiftUI

struct RecordingSeekTimeline {
  enum Interaction { case following, draft, dragging, seeking }

  let generation = UUID()
  var state: PlaybackState = .idle
  var capabilities: InputCapabilitySnapshot?
  var position = PlaybackTime.invalid
  var interaction = Interaction.following
  var draftSeconds = 0.0

  private var range: (start: CMTime, end: CMTime, duration: Double)? {
    guard let known = capabilities?.knownTimeRange,
      known.start.valid, known.end.valid
    else { return nil }
    let start = CMTime(value: known.start.value, timescale: known.start.timescale)
    let end = CMTime(value: known.end.value, timescale: known.end.timescale)
    let duration = CMTimeGetSeconds(CMTimeSubtract(end, start))
    guard start.isNumeric, end.isNumeric, start.value >= 0,
      duration.isFinite, duration > 0
    else { return nil }
    return (start, end, duration)
  }

  var duration: Double { range?.duration ?? 0 }
  var elapsed: Double {
    guard let range, position.valid else { return 0 }
    let time = CMTime(value: position.value, timescale: position.timescale)
    let elapsed = CMTimeGetSeconds(CMTimeSubtract(time, range.start))
    return elapsed.isFinite ? min(max(elapsed, 0), range.duration) : 0
  }
  var selectedSeconds: Double {
    interaction == .following ? elapsed : min(max(draftSeconds, 0), duration)
  }
  var canSeek: Bool {
    guard capabilities?.finite == true, capabilities?.timeSeek == .available,
      range != nil, interaction != .seeking
    else { return false }
    switch state {
    case .ready, .playing, .paused, .buffering, .ended: return true
    case .idle, .preparing, .failed: return false
    }
  }
  var unavailableReason: String? {
    guard let capabilities else { return "Seek is available after opening a recording." }
    if !capabilities.finite { return "Live input uses the DVR controls below." }
    if capabilities.timeSeek != .available { return "Time seeking is unavailable for this input." }
    if range == nil { return "The seekable time range is not known yet." }
    return nil
  }

  mutating func receive(_ event: PlaybackEvent) {
    switch event {
    case .state(let state):
      if state == .idle || state == .failed {
        self = RecordingSeekTimeline(state: state)
      } else {
        self.state = state
      }
    case .catalog(let catalog): updateCapabilities(catalog.capabilities)
    case .capabilities(let capabilities): updateCapabilities(capabilities)
    case .position(let position): self.position = position
    default: break
    }
  }

  private mutating func updateCapabilities(_ capabilities: InputCapabilitySnapshot) {
    if let previous = self.capabilities, previous.sourceID != capabilities.sourceID {
      self = RecordingSeekTimeline(state: state)
    }
    self.capabilities = capabilities
  }

  mutating func updateDraft(_ seconds: Double) {
    guard canSeek, seconds.isFinite else { return }
    draftSeconds = min(max(seconds, 0), duration)
    if interaction != .dragging { interaction = .draft }
  }

  func target(at seconds: Double) -> PlaybackTime? {
    guard let range, seconds.isFinite else { return nil }
    let offset = CMTime(seconds: min(max(seconds, 0), range.duration), preferredTimescale: 90_000)
    var target = CMTimeAdd(range.start, offset)
    guard target.isNumeric else { return nil }
    if CMTimeCompare(target, range.end) >= 0 {
      let tick = CMTime(value: 1, timescale: max(range.start.timescale, range.end.timescale))
      target = CMTimeSubtract(range.end, tick)
    }
    if CMTimeCompare(target, range.start) < 0 { target = range.start }
    guard target.isNumeric, CMTimeCompare(target, range.end) < 0 else { return nil }
    return PlaybackTime(value: target.value, timescale: target.timescale)
  }
}

extension PlayerModel {
  func seekRecording(to seconds: Double) async {
    guard let session, recordingSeek.canSeek,
      let target = recordingSeek.target(at: seconds)
    else { return }
    let generation = recordingSeek.generation
    recordingSeek.draftSeconds = seconds
    recordingSeek.interaction = .seeking
    do {
      let result = try await session.seek(to: target)
      guard recordingSeek.generation == generation else { return }
      recordingSeek.position = result.actual
      recordingSeek.interaction = .following
    } catch {
      guard recordingSeek.generation == generation else { return }
      recordingSeek.interaction = .following
      status = String(describing: error)
    }
  }

  func stopPlayback() async {
    recordingSeek = RecordingSeekTimeline()
    await session?.stop()
  }
}

struct SeekControls: View {
  @Bindable var model: PlayerModel

  var body: some View {
    VStack(alignment: .leading) {
      if let reason = model.recordingSeek.unavailableReason {
        Text(reason).font(.caption)
      } else {
        HStack {
          Button("−10 s") {
            Task { await model.seekRecording(to: model.recordingSeek.elapsed - 10) }
          }
          Slider(
            value: Binding(
              get: { model.recordingSeek.selectedSeconds },
              set: { model.recordingSeek.updateDraft($0) }),
            in: 0...model.recordingSeek.duration,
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
          Button("+10 s") {
            Task { await model.seekRecording(to: model.recordingSeek.elapsed + 10) }
          }
          Button("Seek") {
            let target = model.recordingSeek.selectedSeconds
            Task { await model.seekRecording(to: target) }
          }
        }.disabled(!model.recordingSeek.canSeek)
        Text(
          "\(timeLabel(model.recordingSeek.selectedSeconds)) / \(timeLabel(model.recordingSeek.duration))"
        )
        .monospacedDigit().font(.caption)
        if model.recordingSeek.interaction == .seeking {
          Text("Seeking…").font(.caption)
        }
      }
    }
  }

  private func timeLabel(_ seconds: Double) -> String {
    let rounded = max(seconds, 0).rounded(.down)
    let hours = (rounded / 3600).rounded(.down)
    let minutes = (rounded.truncatingRemainder(dividingBy: 3600) / 60).rounded(.down)
    let seconds = rounded.truncatingRemainder(dividingBy: 60)
    return hours > 0
      ? String(format: "%.0f:%02.0f:%02.0f", hours, minutes, seconds)
      : String(format: "%.0f:%02.0f", minutes, seconds)
  }
}
