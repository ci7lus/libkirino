// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

final class CaptionCapacityEvents: @unchecked Sendable {
  private let lock = NSLock()
  private var observer: (@Sendable () async -> Void)?
  private var scheduled = false
  private var dirty = false
  func observe(_ action: @escaping @Sendable () async -> Void) {
    lock.withLock { observer = action }
  }
  func changed() {
    let start = lock.withLock {
      dirty = true
      guard !scheduled, observer != nil else { return false }
      scheduled = true
      return true
    }
    if start { Task { await drain() } }
  }
  private func take() -> (@Sendable () async -> Void)? {
    lock.withLock {
      guard dirty, let observer else {
        scheduled = false
        return nil
      }
      dirty = false
      return observer
    }
  }
  private func drain() async { while let action = take() { await action() } }
}
final class CaptionBudget: @unchecked Sendable {
  let native: OpaquePointer
  private let events: CaptionCapacityEvents
  init?(limits: PlaybackLimits) {
    var config = KirinoCaptionBudgetConfig(
      max_document_bytes: limits.maxCaptionDocumentBytes,
      max_snapshots: limits.maxCaptionSnapshots, max_image_bytes: limits.maxCaptionImageBytes,
      max_images: limits.maxCaptionImages)
    var pointer: OpaquePointer?
    guard kirino_caption_budget_create(&config, &pointer) == KIRINO_OK, let pointer else {
      return nil
    }
    let events = CaptionCapacityEvents()
    var observer = KirinoCaptionBudgetObserver(
      context: Unmanaged.passUnretained(events).toOpaque(),
      retain: {
        if let context = $0 {
          _ = Unmanaged<CaptionCapacityEvents>.fromOpaque(context).retain()
        }
      },
      release: {
        if let context = $0 {
          Unmanaged<CaptionCapacityEvents>.fromOpaque(context).release()
        }
      },
      capacity_changed: {
        if let context = $0 {
          Unmanaged<CaptionCapacityEvents>.fromOpaque(context).takeUnretainedValue()
            .changed()
        }
      })
    guard kirino_caption_budget_set_observer(pointer, &observer) == KIRINO_OK else {
      kirino_caption_budget_release(pointer)
      return nil
    }
    self.native = pointer
    self.events = events
  }
  deinit {
    kirino_caption_budget_set_observer(native, nil)
    kirino_caption_budget_release(native)
  }
  var usage: KirinoCaptionUsage { kirino_caption_budget_usage(native) }
  func observe(_ action: @escaping @Sendable () async -> Void) { events.observe(action) }
}
public struct CaptionResourceUsage: Sendable {
  public let documentBytes: Int
  public let snapshots: Int
  public let imageBytes: Int
  public let images: Int
  public let peakDocumentBytes: Int
  public let peakSnapshots: Int
  public let peakImageBytes: Int
  public let peakImages: Int
  public let gpuBytes: Int
  public let peakGPUBytes: Int
  public let runningJobs: Int
  public let pendingJobs: Int
  public let discardedPendingStatements: UInt64
  init(native: KirinoCaptionUsage, running: Int, pending: Int) {
    discardedPendingStatements = native.discarded_pending_statements
    documentBytes = native.document_bytes
    snapshots = native.snapshots
    imageBytes = native.image_bytes
    images = native.images
    peakDocumentBytes = native.peak_document_bytes
    peakSnapshots = native.peak_snapshots
    peakImageBytes = native.peak_image_bytes
    peakImages = native.peak_images
    // Normal CALayer composition allocates no library-owned GPU buffer.
    gpuBytes = 0
    peakGPUBytes = 0
    runningJobs = running
    pendingJobs = pending
  }
}

final class CaptionRasterAdmission: @unchecked Sendable {
  private let lock = NSLock()
  private var active = 0
  private let events = CaptionCapacityEvents()
  var running: Int { lock.withLock { active } }
  func observeRelease(_ action: @escaping @Sendable () async -> Void) { events.observe(action) }
  func acquire() -> Permit? {
    lock.withLock {
      guard active < 2 else { return nil }
      active += 1
      return Permit(self)
    }
  }
  private func release() {
    lock.withLock { active -= 1 }
    events.changed()
  }
  final class Permit: Sendable {
    private let owner: CaptionRasterAdmission
    fileprivate init(_ owner: CaptionRasterAdmission) { self.owner = owner }
    deinit { owner.release() }
  }
}
