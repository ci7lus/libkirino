// SPDX-License-Identifier: MPL-2.0
#if DEBUG
  import XCTest
  @testable import KirinoPlayer

  final class DiagnosticMailboxTests: XCTestCase {
    struct Pair: Sendable { let a, b: Int }
    func testConcurrentPublicationIsAtomic() {
      let mailbox = DiagnosticMailbox(Pair(a: 0, b: 0))
      DispatchQueue.concurrentPerform(iterations: 10000) { index in
        mailbox.publish(Pair(a: index, b: index))
        let value = mailbox.load()
        XCTAssertEqual(value.a, value.b)
      }
    }
  }
#endif
