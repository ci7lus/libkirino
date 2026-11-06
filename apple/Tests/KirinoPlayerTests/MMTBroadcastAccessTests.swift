// SPDX-License-Identifier: MPL-2.0
import Foundation
import XCTest

@testable import KirinoPlayer

/// Broadcast information on MMT inputs. The recording is a local fixture that
/// is not distributed.
final class MMTBroadcastAccessTests: XCTestCase, @unchecked Sendable {
  private static let url = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
    .deletingLastPathComponent()
    .deletingLastPathComponent().deletingLastPathComponent()
    .appendingPathComponent(".local/fixtures/bs4k-config-boundary.mmts")

  // Data broadcasting is not collected from MMT inputs. Access reports the
  // typed `unsupported` failure rather than a raw native status.
  func testMMTBroadcastAccessIsUnsupported() async throws {
    let url = Self.url
    try XCTSkipUnless(FileManager.default.fileExists(atPath: url.path), "MMT fixture missing")
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    let session = await PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { MediaWorker() })
    _ = try await session.prepare(PlaybackSourceContext(.file(url)))
    await session.setBroadcastRequest(.init(information: [.catalog, .resources, .events]))
    try await session.play()
    var failure: BroadcastAccessError?
    let deadline = Date().addingTimeInterval(20)
    while Date() < deadline {
      do { _ = try await session.broadcastSnapshot() } catch let error as BroadcastAccessError {
        if error != .pending {
          failure = error
          break
        }
      }
      try await Task.sleep(for: .milliseconds(100))
    }
    XCTAssertEqual(failure, .unsupported)
    await session.stop()
  }

  // The presented programme follows the displayed picture: once a frame is
  // displayed, MH-EIT present/following project with MMT details.
  func testMMTPresentedProgramFollowsTheDisplayedPicture() async throws {
    try XCTSkipUnless(FileManager.default.fileExists(atPath: Self.url.path), "MMT fixture missing")
    let backend = await FakeOutput()
    await OutputActor.run {
      backend.autoComplete = true
      backend.onVideoSample = { [weak backend] sample in backend?.displayedSample = sample }
    }
    let session = await PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { MediaWorker() })
    _ = try await session.prepare(PlaybackSourceContext(.file(Self.url)))
    try await session.play()
    let clock = await backend.advancingClock()
    defer { clock.cancel() }
    var program = await session.presentedProgramInformation()
    let deadline = Date().addingTimeInterval(30)
    while Date() < deadline, program.state != .known {
      try await Task.sleep(for: .milliseconds(200))
      program = await session.presentedProgramInformation()
    }
    XCTAssertEqual(program.state, .known)
    guard case .mmt = program.programSubject else {
      return XCTFail("subject \(program.programSubject)")
    }
    guard case .mmt(let details) = program.present?.details else {
      return XCTFail("present \(String(describing: program.present))")
    }
    XCTAssertNotNil(details.title.utf8)
    await session.stop()
  }

  // The renderer shows a picture when the clock reaches it, after the demux
  // has read further ahead. Its programme stays known while it is displayed.
  func testMMTPresentedProgramIsKnownForThePictureAtTheClock() async throws {
    try XCTSkipUnless(FileManager.default.fileExists(atPath: Self.url.path), "MMT fixture missing")
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    let session = await PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { MediaWorker() })
    _ = try await session.prepare(PlaybackSourceContext(.file(Self.url)))
    let display = await backend.displayingAtClock()
    try await session.play()
    let clock = await backend.advancingClock()
    defer {
      clock.cancel()
      display.cancel()
    }
    var states: [ProgramProjectionState] = []
    let end = Date().addingTimeInterval(12)
    while Date() < end {
      try await Task.sleep(for: .milliseconds(200))
      states.append(await session.presentedProgramInformation().state)
    }
    // The first second precedes the programme's arrival, and the
    // recording crosses a programme boundary.
    let steady = states.dropFirst(5)
    XCTAssertFalse(
      steady.contains(.stale), "the displayed picture's clock stays retained: \(states)")
    XCTAssertGreaterThan(steady.filter { $0 == .known }.count, steady.count / 2, "\(states)")
    await session.stop()
  }
}
