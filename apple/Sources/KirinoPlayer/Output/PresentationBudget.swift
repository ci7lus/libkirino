// SPDX-License-Identifier: MPL-2.0
import Foundation

final class PresentationBudget: @unchecked Sendable {
  struct Usage: Sendable {
    let jobs: Int
    let owners: Int
    let bytes: Int
    let peakBytes: Int
  }
  private let lock = NSLock()
  let maxOwners: Int
  let maxBytes: Int
  private var owners = 0, bytes = 0, peakBytes = 0, jobs = 0
  /// The default holds the largest 8K capture job (HLG HEIF, about 460 MiB) beside
  /// one retained 8K image (about 127 MiB).
  init(maxOwners: Int = 4, maxBytes: Int = 640 * 1024 * 1024) {
    precondition(maxOwners > 0 && maxBytes > 0)
    self.maxOwners = maxOwners
    self.maxBytes = maxBytes
  }
  var usage: Usage {
    lock.withLock { Usage(jobs: jobs, owners: owners, bytes: bytes, peakBytes: peakBytes) }
  }
  func reserveJob() throws -> ImageJobReservation {
    try lock.withLock {
      guard jobs < 2 else { throw ImageCaptureFailure.busy }
      jobs += 1
      return ImageJobReservation(budget: self)
    }
  }
  fileprivate func releaseJob() { lock.withLock { jobs -= 1 } }
  func reserve(bytes count: Int) throws -> PresentationLease {
    try lock.withLock {
      guard count > 0, count <= maxBytes, bytes <= maxBytes - count else {
        throw ImageCaptureFailure.limit
      }
      guard owners < maxOwners else { throw ImageCaptureFailure.busy }
      bytes += count
      owners += 1
      peakBytes = max(peakBytes, bytes)
      return PresentationLease(budget: self, bytes: count)
    }
  }
  /// An owner of a buffer whose bytes another budget already charges, such as a decoded
  /// picture shown without a copy.
  func reserveBorrowed() throws -> PresentationLease {
    try lock.withLock {
      guard owners < maxOwners else { throw ImageCaptureFailure.busy }
      owners += 1
      return PresentationLease(budget: self, bytes: 0)
    }
  }
  fileprivate func adjust(from old: Int, to new: Int) throws {
    try lock.withLock {
      guard new > 0, new <= maxBytes, bytes - old <= maxBytes - new else {
        throw ImageCaptureFailure.limit
      }
      bytes = bytes - old + new
      peakBytes = max(peakBytes, bytes)
    }
  }
  fileprivate func refund(_ count: Int) {
    lock.withLock {
      bytes -= count
      owners -= 1
    }
  }
}

final class ImageJobReservation: @unchecked Sendable {
  private let budget: PresentationBudget
  fileprivate init(budget: PresentationBudget) { self.budget = budget }
  deinit { budget.releaseJob() }
}

final class PresentationLease: NSObject, @unchecked Sendable {
  static var attachmentKey: CFString { "org.libkirino.private.presentation-lease" as CFString }
  private let budget: PresentationBudget
  private let lock = NSLock()
  private var bytes: Int
  fileprivate init(budget: PresentationBudget, bytes: Int) {
    self.budget = budget
    self.bytes = bytes
  }
  var reservedBytes: Int { lock.withLock { bytes } }
  func adjust(to actual: Int) throws {
    try lock.withLock {
      try budget.adjust(from: bytes, to: actual)
      bytes = actual
    }
  }
  deinit { budget.refund(bytes) }
}
