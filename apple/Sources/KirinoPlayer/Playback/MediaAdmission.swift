// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation

func videoIsWithinActiveLead(
  pts: CMTime, duration: CMTime, clock: CMTime,
  frames: Int
) -> Bool {
  guard clock.isNumeric else { return true }
  guard pts.isNumeric else { return false }
  let lead =
    duration.isNumeric && CMTimeCompare(duration, .zero) > 0
    ? CMTimeMultiply(duration, multiplier: Int32(frames)) : .zero
  return CMTimeCompare(pts, CMTimeAdd(clock, lead)) <= 0
}

struct MediaDeliveryKey: Hashable, Sendable {
  let generation, epoch, revision, sequence: UInt64
  let kind: PlaybackTrack.Kind
}

final class MediaReservation: @unchecked Sendable {
  private let ledger: MediaAdmission
  private let lock = NSLock()
  private var active = true
  private var pipActive: Bool
  let staged: Bool
  let key: MediaDeliveryKey
  fileprivate init(_ ledger: MediaAdmission, key: MediaDeliveryKey, staged: Bool, pip: Bool) {
    self.staged = staged
    pipActive = pip
    self.ledger = ledger
    self.key = key
  }
  func release() {
    let release = lock.withLock {
      let wasActive = active
      active = false
      return wasActive
    }
    if release && staged { ledger.release(key) }
  }
  func releasePiP() {
    let release = lock.withLock {
      let previous = pipActive
      pipActive = false
      return previous
    }
    if release { ledger.releasePiP(key) }
  }
  deinit {
    release()
    releasePiP()
  }
}

final class MediaAdmission: @unchecked Sendable {
  private let condition = NSCondition()
  private let limits: PlaybackLimits
  private var generation: UInt64 = 0
  private var epoch: UInt64?
  private var audioRevision: UInt64 = 0, videoRevision: UInt64 = 0
  private var reservations: [MediaDeliveryKey: Int] = [:]
  private var closed = false
  private var normalActive = true
  func setNormalActive(_ value: Bool) {
    condition.withLock {
      normalActive = value
      condition.broadcast()
    }
  }
  private var pipEnabled = false
  private var pipReady = true
  private var pipLeadFrames = 0
  private var refilling = false
  func setRefilling(_ value: Bool) {
    condition.withLock {
      refilling = value
      condition.broadcast()
    }
  }
  private var pipReservations: [MediaDeliveryKey: Int] = [:]
  /// `leadFrames` is how far ahead of the clock PiP video is received; zero keeps the
  /// in-flight bound.
  func configurePiP(enabled: Bool, ready: Bool = true, leadFrames: Int = 0) {
    condition.withLock {
      pipEnabled = enabled
      pipReady = ready
      pipLeadFrames = leadFrames
      if !enabled { pipReservations.removeAll() }
      condition.broadcast()
    }
  }
  private var playbackPosition = PlaybackTime.invalid
  func updatePosition(_ position: PlaybackTime) {
    condition.withLock {
      playbackPosition = position
      // Clock-paced PiP admission depends on the position.
      if pipEnabled { condition.broadcast() }
    }
  }
  /// Kinds whose staged queue is refilling from the low watermark up to its capacity.
  private var filling: Set<PlaybackTrack.Kind> = [.audio, .video]
  private func lowWatermark(_ kind: PlaybackTrack.Kind) -> Int { limits.pendingCount(kind) / 2 }
  var position: PlaybackTime { condition.withLock { playbackPosition } }
  private var highBytes = 0
  private var highAudioBytes = 0, highVideoBytes = 0
  var peakBytes: Int { condition.withLock { highBytes } }
  var peakAudioBytes: Int { condition.withLock { highAudioBytes } }
  var peakVideoBytes: Int { condition.withLock { highVideoBytes } }
  init(limits: PlaybackLimits) { self.limits = limits }
  private func occupancy(_ kind: PlaybackTrack.Kind) -> (bytes: Int, count: Int) {
    reservations.reduce(into: (0, 0)) { sum, item in
      if item.key.kind == kind {
        sum.0 += item.value
        sum.1 += 1
      }
    }
  }
  func accept(generation: UInt64, epoch: UInt64?, audio: UInt64, video: UInt64) {
    condition.withLock {
      let scopeChanged =
        self.generation != generation || self.epoch != epoch
        || audioRevision != audio || videoRevision != video
      if self.generation != generation {
        highBytes = 0
        highAudioBytes = 0
        highVideoBytes = 0
      }
      if self.generation != generation || self.epoch != epoch {
        playbackPosition = .invalid
      }
      self.generation = generation
      self.epoch = epoch
      audioRevision = audio
      videoRevision = video
      if scopeChanged {
        reservations = reservations.filter { matches($0.key) }
        pipReservations = pipReservations.filter { matches($0.key) }
      }
      condition.broadcast()
    }
  }
  private func matches(_ key: MediaDeliveryKey) -> Bool {
    key.generation == generation && key.epoch == epoch
      && key.revision == (key.kind == .audio ? audioRevision : videoRevision)
  }
  func reserve(
    _ key: MediaDeliveryKey, bytes: Int,
    presentationTime: PlaybackTime, duration: PlaybackTime
  ) -> MediaReservation? {
    condition.withLock {
      guard !closed, matches(key), bytes >= 0, bytes <= limits.maxMediaBytes,
        reservations[key] == nil
      else { return nil }
      guard
        key.kind != .video || normalActive && !pipEnabled || refilling
          || permitsVideoReceive(presentationTime, duration: duration)
      else { return nil }
      let used = occupancy(key.kind)
      let staged =
        used.count < limits.pendingCount(key.kind)
        && bytes <= limits.pendingBytesPerKind - used.bytes
      let pip =
        key.kind == .video && pipEnabled && pipReady
        && pipReservations[key] == nil
        && pipReservations.count < limits.maxPiPInFlight + limits.maxPiPPending
        && bytes <= limits.maxPiPYUVBytes - pipReservations.values.reduce(0, +)
      guard staged || pip else {
        return nil
      }
      if staged { reservations[key] = bytes }
      if pip { pipReservations[key] = bytes }
      highBytes = max(highBytes, reservations.values.reduce(0, +))
      highAudioBytes = max(highAudioBytes, occupancy(.audio).bytes)
      highVideoBytes = max(highVideoBytes, occupancy(.video).bytes)
      return MediaReservation(self, key: key, staged: staged, pip: pip)
    }
  }
  private func permitsVideoReceive(_ pts: PlaybackTime, duration: PlaybackTime) -> Bool {
    videoIsWithinActiveLead(
      pts: pts.cmTime, duration: duration.cmTime,
      clock: playbackPosition.cmTime, frames: max(limits.maxPiPInFlight, pipLeadFrames))
  }
  /// Staged demand runs in batches: it stops when the queue is full and resumes only at
  /// the low watermark, so the worker decodes a burst and sleeps instead of waking for
  /// every consumed unit.
  func wants(_ kind: PlaybackTrack.Kind) -> Bool {
    condition.withLock {
      let used = occupancy(kind)
      let room =
        used.count < limits.pendingCount(kind)
        && used.bytes < limits.pendingBytesPerKind
      if !room {
        filling.remove(kind)
      } else if used.count <= lowWatermark(kind) {
        filling.insert(kind)
      }
      let staged = room && (filling.contains(kind) || refilling)
      let pip =
        kind == .video && pipEnabled && pipReady
        && pipReservations.count < limits.maxPiPInFlight + limits.maxPiPPending
        && pipReservations.values.reduce(0, +) < limits.maxPiPYUVBytes
      return !closed && (staged || pip)
    }
  }
  fileprivate func release(_ key: MediaDeliveryKey) {
    condition.withLock {
      reservations.removeValue(forKey: key)
      if occupancy(key.kind).count <= lowWatermark(key.kind) { condition.broadcast() }
    }
  }
  fileprivate func releasePiP(_ key: MediaDeliveryKey) {
    condition.withLock {
      pipReservations.removeValue(forKey: key)
      condition.broadcast()
    }
  }
  func wait() {
    condition.lock()
    // State changes that open demand broadcast; the timeout only bounds polling of
    // input that is not ready yet.
    if !closed { _ = condition.wait(until: Date(timeIntervalSinceNow: 0.05)) }
    condition.unlock()
  }
  func cancel() {
    condition.withLock {
      closed = true
      reservations.removeAll()
      pipReservations.removeAll()
      condition.broadcast()
    }
  }
  var bytes: Int { condition.withLock { reservations.values.reduce(0, +) } }
  func usage(_ kind: PlaybackTrack.Kind) -> (bytes: Int, count: Int) {
    condition.withLock { occupancy(kind) }
  }
  #if DEBUG
    func diagnosticSnapshot() -> MediaQueueDiagnosticSnapshot {
      condition.withLock {
        let video = occupancy(.video)
        let audio = occupancy(.audio)
        return .init(
          videoCount: video.count, audioCount: audio.count,
          videoBytes: video.bytes, audioBytes: audio.bytes)
      }
    }
  #endif
}
