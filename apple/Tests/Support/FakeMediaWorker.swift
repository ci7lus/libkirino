// SPDX-License-Identifier: MPL-2.0
import Foundation

@testable import KirinoPlayer

final class FakeMediaWorker: MediaWorking, @unchecked Sendable {
  let events = WorkerEvents()
  private let catalog: PlaybackCatalog
  private let lock = NSLock()
  private var cancelled = false
  private(set) var startedGeneration: UInt64 = 0

  init(kinds: [PlaybackTrack.Kind] = [.video, .audio]) {
    catalog = PlaybackCatalog(
      serviceID: 1,
      tracks: kinds.enumerated().map {
        PlaybackTrack(id: Int32($0.offset + 100), kind: $0.element, codec: .unknown)
      }, finite: true, seekable: true, length: 100000)
  }

  func start(source: PlaybackSource, serviceID: UInt16?, generation: UInt64) {
    startedGeneration = generation
    DispatchQueue.global().async { [self] in
      if let serviceID, serviceID != catalog.serviceID {
        _ = events.send(.failed(.unavailableService, generation: generation))
      } else {
        _ = events.send(.catalog(catalog, generation: generation))
      }
    }
  }
  func cancel() {
    lock.withLock { cancelled = true }
    events.cancel()
  }
  func join() async {}
}
