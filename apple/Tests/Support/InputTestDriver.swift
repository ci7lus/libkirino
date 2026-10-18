// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

enum InputTestDriver {
  static func read(_ input: any InputDriver, maximum: Int = 4096) async -> InputRead {
    await withCheckedContinuation { continuation in
      DispatchQueue.global().async { continuation.resume(returning: input.read(maximum)) }
    }
  }

  static func drain(_ input: any InputDriver) async -> (Data, InputFailure?) {
    var data = Data()
    while true {
      switch await read(input) {
      case .bytes(let bytes, _): data.append(bytes)
      case .control: continue
      case .end: return (data, nil)
      case .failure(let error): return (data, error)
      }
    }
  }
}

final class InputCallbacks: @unchecked Sendable {
  let source: KirinoSource
  init(_ source: KirinoSource) { self.source = source }
}

func inputAssertEqual<T: Equatable>(
  _ actual: T, _ expected: T, file: StaticString = #filePath, line: UInt = #line
) { XCTAssertEqual(actual, expected, file: file, line: line) }
func inputAssertTrue(_ actual: Bool, file: StaticString = #filePath, line: UInt = #line) {
  XCTAssertTrue(actual, file: file, line: line)
}
func inputAssertFalse(_ actual: Bool, file: StaticString = #filePath, line: UInt = #line) {
  XCTAssertFalse(actual, file: file, line: line)
}

func waitForAudioSelection(
  _ session: PlaybackSession, revision: UInt64, file: StaticString = #filePath, line: UInt = #line
) async {
  let deadline = ContinuousClock.now + .seconds(1)
  while await session.audioSelectionSnapshot.appliedRevision != revision,
    ContinuousClock.now < deadline
  { await Task.yield() }
  inputAssertEqual(
    await session.audioSelectionSnapshot.appliedRevision, revision, file: file, line: line)
}
extension WorkerEvents {
  func consumeSelectionResults(
    onResult: @escaping @Sendable (AudioSelectionResult) -> Void = { _ in }
  ) -> Task<Void, Never> {
    Task { [self] in
      for await event in selections {
        if case .audioSelection(let result, _) = event { onResult(result) }
        selections.acknowledge()
      }
    }
  }
}
