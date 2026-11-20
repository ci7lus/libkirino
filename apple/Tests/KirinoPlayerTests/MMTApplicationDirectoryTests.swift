// SPDX-License-Identifier: MPL-2.0
import Foundation
import XCTest

@testable import KirinoPlayer

extension MMTApplicationDataTests {
  func testDirectoryWaitsForEveryBodyAndCachesOwnFilesIndependently() async throws {
    let live = try await startApplicationLive(.broadcast)
    let observation = try await observeApplication(live.session)
    var reader = MMTTestReader(observation)
    _ = try await reader.baseline()
    let f = live.fixture
    live.server.sendLive(
      f.media(groups: 4..<5) + f.application(version: 1, sequence: 1)
        + f.directory(version: 1, sequence: 1)
        + f.resources(version: 1, sequence: 2, mpu: 1, dataUnitCount: 2))
    let directory = try await reader.directory(named: MMTApplicationLiveFixture.baseDirectory)
    try await waitFor("partial directory") {
      let contents = try? await observation.directoryContents(prefix: "ui/", in: directory.scope)
      return contents?.receivedCount == 1
    }
    let partial = try await observation.directoryContents(prefix: "ui/", in: directory.scope)
    XCTAssertEqual(partial.status, .pending)
    XCTAssertTrue(partial.membershipComplete)
    XCTAssertEqual(partial.files.map(\.path), ["ui/index.html", "ui/theme.css"])
    do {
      _ = try await observation.storeDirectory(
        prefix: "ui/", in: directory.scope, timeout: .milliseconds(40))
      XCTFail("Directory presence and the first body cannot complete the cache")
    } catch let error as MMTApplicationDataError { XCTAssertEqual(error, .timedOut) }
    let first = Task { try await observation.storeDirectory(prefix: "ui/", in: directory.scope) }
    let second = Task { try await observation.storeDirectory(prefix: "ui/", in: directory.scope) }
    defer {
      first.cancel()
      second.cancel()
    }
    live.server.sendLive(f.resources(version: 1, sequence: 3, mpu: 1))
    let a = try await first.value
    let b = try await second.value
    XCTAssertEqual(a.contents.status, .complete)
    XCTAssertEqual(a.contents.receivedCount, 2)
    XCTAssertEqual(a.contents.prefix, "ui/")
    XCTAssertEqual(partial.receivedCount, 1, "Previously returned metadata is immutable")
    inputAssertTrue(await observation.isCurrent(a.receipt))
    let resource = try a.resource(path: "ui/INDEX.HTML")
    a.release()
    a.release()
    XCTAssertTrue(a.isReleased)
    XCTAssertEqual(String(data: resource.body, encoding: .utf8), MMTApplicationLiveFixture.html)
    XCTAssertEqual(
      String(data: try b.resource(path: "ui/theme.css").body, encoding: .utf8),
      MMTApplicationLiveFixture.css)
    do {
      _ = try a.resource(path: "ui/index.html")
      XCTFail("Released cache must reject new reads")
    } catch let error as MMTApplicationDataError { XCTAssertEqual(error, .cancelled) }
    inputAssertTrue(await observation.isCurrent(a.receipt))
    await observation.cancel()
    inputAssertFalse(await observation.isCurrent(b.receipt))
    b.release()
  }

  func testDirectoryAbsentInvalidTimeoutCancellationAndGenerationChange() async throws {
    let live = try await startApplicationLive(.broadcast)
    let observation = try await observeApplication(live.session)
    var reader = MMTTestReader(observation)
    _ = try await reader.baseline()
    let f = live.fixture
    live.server.sendLive(
      f.media(groups: 4..<5) + f.application(version: 1, sequence: 1)
        + f.directory(version: 1, sequence: 1)
        + f.resources(version: 1, sequence: 2, mpu: 1, includeDataUnits: false))
    let directory = try await reader.directory(named: MMTApplicationLiveFixture.baseDirectory)
    let missing = try await observation.directoryContents(prefix: "missing/", in: directory.scope)
    XCTAssertEqual(missing.status, .absent)
    XCTAssertEqual(missing.files.count, 0)
    do {
      _ = try await observation.storeDirectory(prefix: "missing/", in: directory.scope)
      XCTFail("Missing directory")
    } catch let error as MMTApplicationDataError { XCTAssertEqual(error, .absent) }
    for prefix in ["ui", "../", "/ui/", "ui//", "ui/?x/"] {
      do {
        _ = try await observation.directoryContents(prefix: prefix, in: directory.scope)
        XCTFail(prefix)
      } catch let error as MMTApplicationDataError { XCTAssertEqual(error, .invalidPath) }
    }
    let cancelled = Task {
      try await observation.storeDirectory(prefix: "ui/", in: directory.scope)
    }
    cancelled.cancel()
    do {
      _ = try await cancelled.value
      XCTFail("Cancelled task")
    } catch is CancellationError {}
    let stale = Task { try await observation.storeDirectory(prefix: "ui/", in: directory.scope) }
    defer { stale.cancel() }
    live.server.sendLive(
      f.directory(version: 2, sequence: 3) + f.resources(version: 2, sequence: 4, mpu: 2))
    let replacement = try await reader.directory(named: MMTApplicationLiveFixture.baseDirectory)
    XCTAssertNotEqual(replacement.scope, directory.scope)
    do {
      _ = try await stale.value
      XCTFail("Old generation")
    } catch let error as MMTApplicationDataError { XCTAssertEqual(error, .stale) }
    let root = try await observation.storeDirectory(prefix: "./", in: replacement.scope)
    XCTAssertEqual(root.contents.prefix, "")
    XCTAssertEqual(root.contents.files.count, 2)
  }

  func testDirectoryResourceLimitAndCancellationAreDistinct() async throws {
    let live = try await startApplicationLive(.broadcast)
    let presentation = try await live.session.observeMMTApplicationPresentation(
      limits: .init(maxResourceBytes: 1))
    let observation = presentation.reception
    let bound = Task {
      try? await Task.sleep(for: .seconds(10))
      if !Task.isCancelled { await presentation.cancel() }
    }
    defer {
      bound.cancel()
      Task { await presentation.cancel() }
    }
    var reader = MMTTestReader(observation)
    _ = try await reader.baseline()
    let f = live.fixture
    live.server.sendLive(
      f.media(groups: 4..<5) + f.application(version: 1, sequence: 1)
        + f.directory(version: 1, sequence: 1)
        + f.resources(version: 1, sequence: 2, mpu: 1))
    var selected: MMTApplicationDirectory?
    while selected == nil {
      switch try await reader.next() {
      case .baseline(let state): selected = state.directories.first
      case .changes(let changes):
        selected = changes.last(where: { !$0.state.directories.isEmpty })?.state.directories.first
      case .gap: break
      }
    }
    let directory = try XCTUnwrap(selected)
    do {
      _ = try await observation.storeDirectory(prefix: "ui/", in: directory.scope)
      XCTFail("Body quota")
    } catch let error as MMTApplicationDataError { XCTAssertEqual(error, .limited) }
    await observation.cancel()
    do {
      _ = try await observation.directoryContents(prefix: "ui/", in: directory.scope)
      XCTFail("Ended observation")
    } catch let error as MMTApplicationDataError { XCTAssertEqual(error, .cancelled) }
  }

  func testDirectoryReleaseCanRaceIndependentResourceReads() async throws {
    let live = try await startApplicationLive(.broadcast)
    let observation = try await observeApplication(live.session)
    var reader = MMTTestReader(observation)
    _ = try await reader.baseline()
    let f = live.fixture
    live.server.sendLive(
      f.media(groups: 4..<5) + f.application(version: 1, sequence: 1)
        + f.directory(version: 1, sequence: 1) + f.resources(version: 1, sequence: 2, mpu: 1))
    let directory = try await reader.directory(named: MMTApplicationLiveFixture.baseDirectory)
    let cache = try await observation.storeDirectory(prefix: "ui/", in: directory.scope)
    let retained = try cache.resource(path: "ui/index.html")
    await withTaskGroup(of: Void.self) { group in
      for _ in 0..<32 {
        group.addTask {
          do {
            let resource = try cache.resource(path: "ui/index.html")
            resource.withUnsafeBytes {
              XCTAssertEqual(Data($0), Data(MMTApplicationLiveFixture.html.utf8))
            }
          } catch let error as MMTApplicationDataError { XCTAssertEqual(error, .cancelled) } catch {
            XCTFail("Unexpected read error: \(error)")
          }
        }
      }
      group.addTask { cache.release() }
    }
    retained.withUnsafeBytes { XCTAssertEqual(Data($0), Data(MMTApplicationLiveFixture.html.utf8)) }
    XCTAssertTrue(cache.isReleased)
  }
}
