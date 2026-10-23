// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation

struct MediaDeliveryKey: Hashable, Sendable {
  let generation, epoch, revision, sequence: UInt64
  let kind: PlaybackTrack.Kind
}

final class MediaReservation: @unchecked Sendable {
  private let ledger: MediaAdmission
  private let lock = NSLock()
  private var active = true
  private var pipActive: Bool
  let normal: Bool
  let key: MediaDeliveryKey
  fileprivate init(_ ledger: MediaAdmission, key: MediaDeliveryKey, normal: Bool, pip: Bool) {
    self.normal = normal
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
    if release && normal { ledger.release(key) }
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
  private var pipEnabled = false
  private var pipReady = true
  private var refilling = false
  func setRefilling(_ value: Bool) {
    condition.withLock {
      refilling = value
      condition.broadcast()
    }
  }
  private var pipReservations: [MediaDeliveryKey: Int] = [:]
  func configurePiP(enabled: Bool, ready: Bool = true) {
    condition.withLock {
      pipEnabled = enabled
      pipReady = ready
      if !enabled { pipReservations.removeAll() }
      condition.broadcast()
    }
  }
  private var playbackPosition = PlaybackTime.invalid
  func updatePosition(_ position: PlaybackTime) {
    condition.withLock { playbackPosition = position }
  }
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
      reservations = reservations.filter { matches($0.key) }
      pipReservations = pipReservations.filter { matches($0.key) }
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
        key.kind != .video || !pipEnabled || refilling
          || permitsVideoReceive(presentationTime, duration: duration)
      else { return nil }
      let used = occupancy(key.kind)
      let normal =
        used.count < limits.pendingCount(key.kind)
        && bytes <= limits.pendingBytesPerKind - used.bytes
      let pip =
        key.kind == .video && pipEnabled && pipReady
        && pipReservations[key] == nil
        && pipReservations.count < limits.maxPiPInFlight + limits.maxPiPPending
        && bytes <= limits.maxPiPYUVBytes - pipReservations.values.reduce(0, +)
      guard normal || pip else {
        return nil
      }
      if normal { reservations[key] = bytes }
      if pip { pipReservations[key] = bytes }
      highBytes = max(highBytes, reservations.values.reduce(0, +))
      highAudioBytes = max(highAudioBytes, occupancy(.audio).bytes)
      highVideoBytes = max(highVideoBytes, occupancy(.video).bytes)
      return MediaReservation(self, key: key, normal: normal, pip: pip)
    }
  }
  private func permitsVideoReceive(_ pts: PlaybackTime, duration: PlaybackTime) -> Bool {
    guard playbackPosition.valid else { return true }
    guard pts.valid else { return false }
    let lead =
      duration.valid && CMTimeCompare(duration.cmTime, .zero) > 0
      ? CMTimeMultiply(duration.cmTime, multiplier: Int32(limits.maxPiPInFlight)) : .zero
    return CMTimeCompare(pts.cmTime, CMTimeAdd(playbackPosition.cmTime, lead)) <= 0
  }
  func wants(_ kind: PlaybackTrack.Kind) -> Bool {
    condition.withLock {
      let used = occupancy(kind)
      let normal =
        used.count < limits.pendingCount(kind)
        && used.bytes < limits.pendingBytesPerKind
      let pip =
        kind == .video && pipEnabled && pipReady
        && pipReservations.count < limits.maxPiPInFlight + limits.maxPiPPending
        && pipReservations.values.reduce(0, +) < limits.maxPiPYUVBytes
      return !closed && (normal || pip)
    }
  }
  fileprivate func release(_ key: MediaDeliveryKey) {
    condition.withLock {
      reservations.removeValue(forKey: key)
      condition.broadcast()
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
    if !closed { _ = condition.wait(until: Date(timeIntervalSinceNow: 0.01)) }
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
}
