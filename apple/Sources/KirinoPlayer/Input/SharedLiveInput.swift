// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

enum LiveInputKind: Sendable, Hashable { case livePlayback, captureFeed }
struct LiveInputLease: Sendable {
  let id: UUID
  let kind: LiveInputKind
  let receptionID: UInt64
  let connectionRevision: UInt64
  let sourceID: PlaybackSourceID
  let startOffset: UInt64
  let identity: SourceIdentity
  let driver: SharedLiveInput
}

final class SharedLiveInput: InputDriver, @unchecked Sendable {
  private let queue: InputBuffer
  private let owner: LiveInputSession
  private let id: UUID
  private let reservation: LiveInputReservation
  private let lock = NSLock()
  private var detached: Task<Void, Never>?
  let capabilities: InputCapabilities
  let identityWitness: InputWitness
  init(
    queue: InputBuffer, owner: LiveInputSession, id: UUID,
    capabilities: InputCapabilities, witness: InputWitness, reservation: LiveInputReservation
  ) {
    self.queue = queue
    self.owner = owner
    self.id = id
    self.reservation = reservation
    self.capabilities = capabilities
    identityWitness = witness
  }
  func open() async throws -> InputCapabilities { capabilities }
  var failureResource: DVRResourceFailure? { queue.failureResource }
  var fellBehind: Bool { queue.fellBehind }
  var failureState: PlaybackInputQueueState { queue.failureState }
  func read(_ maximum: Int) -> InputRead { queue.read(maximum) }
  func read(_ maximum: Int, whileWaiting: (() -> Void)?) -> InputRead {
    queue.read(maximum, whileWaiting: whileWaiting)
  }
  func seek(_ offset: Int64, whence: KirinoSeekWhence) -> KirinoSeekResult {
    KirinoSeekResult(status: KIRINO_UNSUPPORTED, actual_offset: -1)
  }
  func interrupt() { queue.interrupt() }
  func cancel() {
    queue.cancel()
    lock.withLock {
      if detached == nil {
        let owner = owner
        let id = id
        detached = Task { await owner.detach(id) }
      }
    }
  }
  func join() async { await lock.withLock { detached }?.value }
  deinit { cancel() }
}
