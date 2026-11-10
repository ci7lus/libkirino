// SPDX-License-Identifier: MPL-2.0
import Foundation

/// The first queue failure is retained even after its reader is cancelled.
public struct PlaybackInputQueueState: Sendable, Equatable, Codable {
  public let observedAt: UInt64
  public let bytes, capacity, peakBytes: Int
  public let position: UInt64
  public let lastReadAt: UInt64?
  public let failure: InputFailure?
  /// Nil for an upstream failure or a direct reader-stop drill.
  public let failedWriteBytes: Int?
}

public struct PlaybackVideoOutputState: Sendable, Equatable, Codable {
  public enum Enqueue: String, Sendable, Codable { case accepted, backpressure, stale, failed }
  public enum Renderer: String, Sendable, Codable { case available, requiresFlush, failed }
  public let observedAt, epoch, videoRevision: UInt64
  public let ready: Bool
  public let renderer: Renderer
  public let errorCode: Int?
  public let enqueue: Enqueue
  public let clockSeconds: Double?
  public let samplePTS, lastAcceptedEnd: Double?
  public let flushing: Bool
}

/// Outgoing state captured before a live recovery retires and clears its worker.
public struct PlaybackRecoveryState: Sendable, Equatable, Codable {
  public let observedAt, generation, epoch, videoRevision: UInt64
  public let input: PlaybackInputQueueState?
  /// Cached on the output actor; its timestamp can precede this record.
  public let output: PlaybackVideoOutputState?
  public let worker: PlaybackWorkerFailureState?
  public let pendingMediaBytes, retainedOutputBytes: Int
}

final class RecoveryOutputCache: @unchecked Sendable {
  private let lock = NSLock()
  private var value: PlaybackVideoOutputState?
  func publish(_ value: PlaybackVideoOutputState) { lock.withLock { self.value = value } }
  func load() -> PlaybackVideoOutputState? { lock.withLock { value } }
}
