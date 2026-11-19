// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CryptoKit
import Foundation
import XCTest

@testable import KirinoPlayer

final class MMTApplicationDataTests: XCTestCase, @unchecked Sendable {
  func testApplicationDescriptorPreservesVisibilityAndStatus() async throws {
    let live = try await startApplicationLive(.broadcast)
    defer { Task { await live.session.stop() } }
    let observation = try await observeApplication(live.session)
    var reader = MMTTestReader(observation)
    _ = try await reader.baseline()
    for visibility in UInt8(0)...3 {
      live.server.sendLive(
        live.fixture.media(groups: (4 + Int(visibility))..<(5 + Int(visibility)))
          + live.fixture.application(
            version: Int(visibility), sequence: Int(visibility) + 1,
            descriptorPayload: [5, 0, 0x10, 1, 1, 1, 0x81 | (visibility << 5), 0xff, 0x42]))
      let state = try await reader.change(.ait)
      let app = try XCTUnwrap(state.ait?.applications.first)
      guard case .declared(let fields) = app.descriptor else {
        return XCTFail("Expected descriptor")
      }
      XCTAssertEqual(fields.visibility.rawValue, visibility)
      XCTAssertTrue(fields.serviceBound)
      XCTAssertTrue(fields.presentApplicationPriority)
      XCTAssertEqual(fields.applicationPriority, 255)
      XCTAssertEqual(fields.profiles.first?.id, 0x10)
    }
    for (index, payload) in [nil, [UInt8(5), 0]].enumerated() {
      live.server.sendLive(
        live.fixture.application(
          version: 10 + index, sequence: 10 + index,
          control: 4, permission: 0x40, descriptorPayload: payload))
      let state = try await reader.change(.ait)
      let app = try XCTUnwrap(state.ait?.applications.first)
      XCTAssertEqual(app.descriptor, index == 0 ? .missing : .invalid)
      XCTAssertEqual(app.controlCode, 4)
      guard case .declared(let rules) = app.permissions else {
        return XCTFail("Expected permissions")
      }
      XCTAssertEqual(rules.first?.bitmap, 0x40)
    }
  }

  func testObservationRequiresLiveSession() async throws {
    let backend = await FakeOutput()
    let session = await PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { MediaWorker() })
    do {
      _ = try await session.observeMMTApplicationPresentation()
      XCTFail("An idle session cannot observe MMT applications")
    } catch let error as MMTApplicationDataError {
      XCTAssertEqual(error, .notActive)
    }
  }

  func testPendingIteratorEndsWhenObservationIsCancelled() async throws {
    let observation = try MMTApplicationReception(onCancel: {})
    let next = Task {
      var iterator = observation.makeAsyncIterator()
      return try await iterator.next()
    }
    await observation.cancel()
    let result = try await next.value
    XCTAssertNil(result)
  }

  func testSupersedingPauseAndReconnectRetireReceipts() async throws {
    let live = try await startApplicationLive(.broadcast)
    let f = live.fixture
    let session = live.session
    let server = live.server
    let first = try await observeApplication(session)
    var firstReader = MMTTestReader(first)
    _ = try await firstReader.baseline()
    server.sendLive(f.media(groups: 4..<5) + f.application(version: 1, sequence: 1))
    let initial = try await firstReader.change(.ait)
    let firstReceipt = try XCTUnwrap(initial.ait?.receipt)
    inputAssertTrue(await first.isCurrent(firstReceipt))

    let current = try await observeApplication(session)
    await first.cancel()  // A late cancellation must not detach the new request.
    inputAssertFalse(await first.isCurrent(firstReceipt))
    var reader = MMTTestReader(current)
    _ = try await reader.baseline()
    server.sendLive(
      f.media(groups: 5..<6) + f.application(version: 2, sequence: 2)
        + f.directory(version: 1, sequence: 1)
        + f.resources(version: 1, sequence: 2, mpu: 1, includeDataUnits: false))
    let next = try await reader.change(.ait)
    let directory = try await reader.directory(named: MMTApplicationLiveFixture.baseDirectory)
    let receipt = try XCTUnwrap(next.ait?.receipt)
    XCTAssertEqual(next.service, live.catalog.serviceID)
    XCTAssertEqual(receipt.wireVersion, 2)
    inputAssertTrue(await current.isCurrent(receipt))
    do {
      _ = try await current.resource(
        path: MMTApplicationLiveFixture.initialPath, in: directory.scope,
        timeout: .milliseconds(50))
      XCTFail("The asset index is still pending")
    } catch let error as MMTApplicationDataError {
      XCTAssertEqual(error, .timedOut)
    }

    let waiting = Task {
      try await current.resource(
        path: MMTApplicationLiveFixture.initialPath, in: directory.scope,
        timeout: .seconds(4))
    }
    let oldEpoch = await session.epoch
    await session.pause()
    inputAssertFalse(await current.isCurrent(receipt))
    do {
      _ = try await waiting.value
      XCTFail("Pausing live playback must cancel a pending read")
    } catch let error as MMTApplicationDataError {
      XCTAssertEqual(error, .cancelled)
    }

    try await session.play()
    let resumed = try await observeApplication(session)
    var resumedReader = MMTTestReader(resumed)
    let reopened = try await resumedReader.baseline()
    XCTAssertNotEqual(reopened.observation.source, next.observation.source)
    server.sendLive(f.media(groups: 4..<5) + f.application(version: 3, sequence: 1))
    let fresh = try await resumedReader.change(.ait)
    let resumedReceipt = try XCTUnwrap(fresh.ait?.receipt)
    XCTAssertEqual(resumedReceipt.wireVersion, 3)
    XCTAssertEqual(server.requests.count, 2)
    inputAssertTrue(await session.epoch > oldEpoch)
    inputAssertTrue(await resumed.isCurrent(resumedReceipt))
    await session.stop()
    inputAssertFalse(await resumed.isCurrent(resumedReceipt))
  }

  func testResourceLimitReleasesWaiterWithoutStallingPlayback() async throws {
    let live = try await startApplicationLive(.broadcast)
    let observation = try await observeApplication(live.session)
    var reader = MMTTestReader(observation)
    _ = try await reader.baseline()
    let f = live.fixture
    live.server.sendLive(
      f.media(groups: 4..<5) + f.application(version: 1, sequence: 1)
        + f.directory(version: 1, sequence: 1)
        + f.resources(version: 1, sequence: 2, mpu: 1, includeDataUnits: false))
    let initial = try await reader.change(.ait)
    let directory = try await reader.directory(named: MMTApplicationLiveFixture.baseDirectory)
    let receipt = try XCTUnwrap(initial.ait?.receipt)
    let waiting = Task {
      try await observation.resource(
        path: MMTApplicationLiveFixture.initialPath, in: directory.scope,
        timeout: .seconds(5))
    }
    defer { waiting.cancel() }

    // Without a file index these distinct items occupy pending resource slots.
    live.server.sendLive(f.unindexedResourceUnits(mpu: 1, startingSequence: 1, count: 160))
    let limited = try await reader.change(.directory)
    XCTAssertEqual(limited.resourceError, .limited)
    inputAssertTrue(await observation.isCurrent(receipt))
    do {
      _ = try await waiting.value
      XCTFail("The waiting read must end when its resource budget is exhausted")
    } catch let error as MMTApplicationDataError {
      // Exhausting queued work can retire the directory outright.
      XCTAssertTrue(error == .limited || error == .stale, "Unexpected resource failure: \(error)")
    }

    let atLimit = await outputProgress(live.backend)
    live.server.sendLive(f.media(groups: 5..<8) + f.application(version: 2, sequence: 2))
    let next = try await reader.change(.ait)
    XCTAssertEqual(next.ait?.receipt.wireVersion, 2)
    try await requireProgress(live, after: atLimit)
    XCTAssertEqual(live.server.requests.count, 1)
  }

  func testEnteringDVRRetiresLiveApplicationData() async throws {
    let fixture = MMTApplicationLiveFixture(entry: .broadcast)
    let server = try HTTPFixtureServer(.persistent, body: fixture.initial)
    let headerGate = DVRHeaderGate()
    let input = try LiveInputSession(
      request: HTTPRequest(url: server.url, kind: .live, headers: { await headerGate.headers() }),
      configuration: .init(
        maxTotalBytes: 160 << 20, liveReaderBytes: 4 << 20, dvrIngressBytes: 4 << 20))
    let dvr = try DVRSession(
      configuration: .init(
        buffers: .init(pastBufferBytes: 4 << 20, futureBufferBytes: 4 << 20)))
    let backend = await FakeOutput()
    await OutputActor.run {
      backend.autoComplete = true
      backend.onVideoSample = { [weak backend] sample in
        guard let backend else { return }
        backend.displayedSample = sample
        let time = CMSampleBufferGetPresentationTimeStamp(sample)
        if CMTimeCompare(time, backend.currentTime) > 0 { backend.currentTime = time }
      }
    }
    let session = await PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { MediaWorker() })
    addTeardownBlock {
      await session.stop()
      _ = await dvr.cancel()
      server.stop()
    }
    async let capture: Void = dvr.start(input)
    async let catalog = session.prepare(input)
    let deadline = ContinuousClock.now + .seconds(3)
    while await input.statistics().reservedBytes < 8 << 20, ContinuousClock.now < deadline {
      await Task.yield()
    }
    await headerGate.release()
    _ = try await (capture, catalog)
    try await session.play()

    let observation = try await observeApplication(session)
    var reader = MMTTestReader(observation)
    _ = try await reader.baseline()
    server.sendLive(
      fixture.media(groups: 4..<5) + fixture.application(version: 1, sequence: 1)
        + fixture.directory(version: 1, sequence: 1)
        + fixture.resources(version: 1, sequence: 2, mpu: 1, includeDataUnits: false))
    let state = try await reader.change(.ait)
    let directory = try await reader.directory(named: MMTApplicationLiveFixture.baseDirectory)
    let receipt = try XCTUnwrap(state.ait?.receipt)
    inputAssertTrue(await observation.isCurrent(receipt))
    try await waitFor("displayed MMT frame retained in DVR") {
      guard let proof = try? await session.presentedDVRSourcePosition() else { return false }
      return (try? await dvr.resolvePresentedPosition(proof)) != nil
    }
    let pending = Task {
      try await observation.resource(
        path: MMTApplicationLiveFixture.initialPath, in: directory.scope,
        timeout: .seconds(5))
    }
    defer { pending.cancel() }
    let snapshot: DVRSnapshot
    do { snapshot = try await session.enterDVR(dvr) } catch {
      return XCTFail("Entering DVR with a retained frame failed: \(error)")
    }
    XCTAssertEqual(snapshot.window, .active)
    inputAssertFalse(await observation.isCurrent(receipt))
    do {
      _ = try await pending.value
      XCTFail("Entering DVR must cancel the live resource wait")
    } catch let error as MMTApplicationDataError {
      XCTAssertEqual(error, .cancelled)
    }
    do {
      _ = try await session.observeMMTApplicationPresentation()
      XCTFail("DVR history must not acquire a live application")
    } catch let error as MMTApplicationDataError {
      XCTAssertEqual(error, .notActive)
    }
    let returning = Task { try await session.returnToLive() }
    defer { returning.cancel() }
    try await waitFor("the returning live reader") {
      await input.statistics().playbackReader != nil
    }
    server.sendLive(fixture.initial)
    let returned = try await returning.value
    XCTAssertEqual(returned.reason, .jumped)

    let resumed = try await observeApplication(session)
    var resumedReader = MMTTestReader(resumed)
    let baseline = try await resumedReader.baseline()
    XCTAssertEqual(baseline.service, state.service)
    server.sendLive(fixture.media(groups: 4..<5) + fixture.application(version: 2, sequence: 1))
    let updated = try await resumedReader.change(.ait)
    let updatedReceipt = try XCTUnwrap(updated.ait?.receipt)
    inputAssertFalse(await resumed.isCurrent(receipt))
    inputAssertTrue(await resumed.isCurrent(updatedReceipt))
    XCTAssertEqual(server.requests.count, 1)
  }

}

extension MMTApplicationDataTests {
  func testType1ReadsBroadcastFilesWithoutExternalRequests() async throws {
    let documents = try HTTPFixtureServer(.unauthorized)
    defer { documents.stop() }
    let live = try await startApplicationLive(.broadcast, unusedHTTPBase: documentBase(documents))
    await live.session.setBroadcastRequest(.init(information: [.catalog]))
    try await waitFor("TS broadcast API to report unsupported on MMT") {
      do {
        _ = try await live.session.broadcastSnapshot()
        return false
      } catch let error as BroadcastAccessError {
        return error == .unsupported
      } catch {
        return false
      }
    }
    let observation = try await observeApplication(live.session)
    var reader = MMTTestReader(observation)
    let baseline = try await reader.baseline()
    XCTAssertEqual(baseline.service, live.catalog.serviceID)

    let f = live.fixture
    live.server.sendLive(
      f.media(groups: 4..<5) + f.application(version: 1, sequence: 1)
        + f.directory(version: 3, sequence: 1) + f.resources(version: 3, sequence: 2, mpu: 3))
    let ait = try await reader.change(.ait)
    let app = try XCTUnwrap(ait.ait?.applications.first)
    let aitReceipt = try XCTUnwrap(ait.ait?.receipt)
    XCTAssertEqual(app.controlCode, 1)
    XCTAssertEqual(ait.route?.dtMessageFlag, true)
    XCTAssertEqual(ait.route?.documentResolution, 1)
    guard case .broadcast(let baseDirectory, let initialPath) = app.entry else {
      return XCTFail("Type 1 entry was not published: \(String(describing: app.entry))")
    }
    XCTAssertEqual(baseDirectory, "bs4k/")
    XCTAssertEqual(initialPath, "ui/index.html")
    let directory = try await reader.directory(named: baseDirectory)
    let page = try await observation.resource(
      path: initialPath, in: directory.scope, timeout: .seconds(2))
    XCTAssertEqual(page.contentType, "text/html")
    XCTAssertEqual(
      sha256(page.body), "f8ce369a628d649e703a747b27e07f6a56aa2ecb7761be6a945746aa716d4463")
    let html = try XCTUnwrap(String(data: page.body, encoding: .utf8))
    let link = try XCTUnwrap(html.split(separator: "\"").dropFirst(3).first)
    XCTAssertEqual(link, "theme.css")
    let cssPath = (initialPath as NSString).deletingLastPathComponent + "/" + link
    let style = try await observation.resource(
      path: cssPath, in: directory.scope, timeout: .seconds(2))
    XCTAssertEqual(style.contentType, "text/css")
    XCTAssertEqual(
      sha256(style.body), "f84e669c9185de6aaf70c661f91c1c942feebc5c8c2960a507a3dd44ef10bace")
    let aitIsCurrent = await observation.isCurrent(aitReceipt)
    let pageIsCurrent = await observation.isCurrent(page.receipt)
    let cssIsCurrent = await observation.isCurrent(style.receipt)
    XCTAssertTrue(aitIsCurrent && pageIsCurrent && cssIsCurrent)

    let replacement = "<main>Revised broadcast document</main>"
    live.server.sendLive(
      f.directory(version: 4, sequence: 3, session: 0xfe)
        + f.resources(version: 4, sequence: 4, mpu: 4, html: replacement, session: 0xfe))
    let newDirectory = try await reader.directory(named: baseDirectory)
    let current = try await observation.resource(
      path: initialPath, in: newDirectory.scope, timeout: .seconds(2))
    XCTAssertEqual(current.body, Data(replacement.utf8))
    let oldPageIsCurrent = await observation.isCurrent(page.receipt)
    let oldCSSIsCurrent = await observation.isCurrent(style.receipt)
    let newPageIsCurrent = await observation.isCurrent(current.receipt)
    XCTAssertFalse(oldPageIsCurrent || oldCSSIsCurrent)
    XCTAssertTrue(newPageIsCurrent)
    XCTAssertEqual(page.body, Data(html.utf8), "Retained bytes still belong to the caller")
    try await requireProgress(live)
    XCTAssertEqual(live.server.requests.count, 1)
    XCTAssertEqual(documents.requests.count, 0)
  }

  func testType2FetchesPublishedEntryInClient() async throws {
    let html = Data("<!doctype html><main>Communication document</main>".utf8)
    let server = try HTTPFixtureServer(.ignored, body: html, responseModes: [2: .unauthorized])
    defer { server.stop() }
    let live = try await startApplicationLive(.http(documentBase(server)))
    let observation = try await observeApplication(live.session)
    var reader = MMTTestReader(observation)
    _ = try await reader.baseline()
    let f = live.fixture
    live.server.sendLive(f.media(groups: 4..<5) + f.application(version: 1, sequence: 1))
    let state = try await reader.change(.ait)
    let launch = try MMTClientLaunch(state)
    XCTAssertEqual(launch.service, live.catalog.serviceID)
    XCTAssertEqual(state.route?.dtMessageFlag, false)
    XCTAssertNil(state.route?.dtPacketID)
    XCTAssertTrue(state.directories.isEmpty)
    try await requireProgress(live)
    XCTAssertEqual(server.requests.count, 0)

    let client = testHTTPClient()
    defer { client.invalidateAndCancel() }
    let downloaded = try await download(launch.url, using: client)
    XCTAssertEqual(downloaded, html)
    let currentAfterDownload = await observation.isCurrent(launch.receipt)
    XCTAssertTrue(currentAfterDownload)
    let request = try XCTUnwrap(server.requests.first?.components(separatedBy: "\r\n").first)
    XCTAssertEqual(request, "GET /bs4k/ui/index.html?lang=ja&k=%2F HTTP/1.1")
    let currentBeforeAdoption = await launch.canAdopt(in: observation, currentLaunch: launch.id)
    XCTAssertTrue(currentBeforeAdoption)

    do {
      _ = try await download(launch.url, using: client)
      XCTFail("The client must reject a failed document request")
    } catch let error as MMTTestFailure {
      XCTAssertEqual(error, .httpStatus(401))
    }
    let afterFailure = await outputProgress(live.backend)
    live.server.sendLive(f.media(groups: 5..<8))
    try await requireProgress(live, after: afterFailure)
    XCTAssertEqual(live.server.requests.count, 1)
    XCTAssertEqual(server.requests.count, 2)
  }

  func testLateHTMLIsRejectedAfterApplicationChange() async throws {
    let html = Data("<main>The address stayed the same</main>".utf8)
    let server = try HTTPFixtureServer(.delayed, body: html, initialBytes: 0)
    defer { server.stop() }
    let live = try await startApplicationLive(.http(documentBase(server)))
    let observation = try await observeApplication(live.session)
    var reader = MMTTestReader(observation)
    _ = try await reader.baseline()
    let f = live.fixture
    live.server.sendLive(f.media(groups: 4..<5) + f.application(version: 1, sequence: 1))
    let first = try MMTClientLaunch(await reader.change(.ait))
    XCTAssertEqual(server.requests.count, 0)
    let client = testHTTPClient()
    defer { client.invalidateAndCancel() }
    let requested = expectation(description: "server holds both document responses")
    requested.expectedFulfillmentCount = 2
    server.onRequest = { requested.fulfill() }
    let response = Task { try await download(first.url, using: client) }
    defer { response.cancel() }
    try await waitFor("first deferred document request") { server.requests.count == 1 }
    try await requireProgress(live)
    XCTAssertTrue(server.bodyBytesSentByRequest.isEmpty)

    live.server.sendLive(
      f.application(version: 2, sequence: 2, control: 4)
        + f.application(version: 3, sequence: 3))
    let kill = try await reader.change(.ait)
    XCTAssertEqual(kill.ait?.applications.first?.controlCode, 4)
    let restart = try MMTClientLaunch(await reader.change(.ait))
    XCTAssertEqual(restart.url, first.url)
    XCTAssertEqual(restart.service, first.service)
    XCTAssertNotEqual(restart.receipt.incarnation, first.receipt.incarnation)
    let firstIsCurrent = await observation.isCurrent(first.receipt)
    XCTAssertFalse(firstIsCurrent)

    let restartedResponse = Task { try await download(restart.url, using: client) }
    defer { restartedResponse.cancel() }
    await fulfillment(of: [requested], timeout: 3)
    XCTAssertTrue(server.bodyBytesSentByRequest.isEmpty)
    live.server.sendLive(f.application(version: 4, sequence: 4, permission: 0x40))
    let update = try await reader.change(.ait)
    let updated = try MMTClientLaunch(update)
    XCTAssertEqual(updated.url, first.url)
    guard case .declared(let permissions) = update.ait?.applications.first?.permissions else {
      return XCTFail("Updated permissions were not published")
    }
    XCTAssertEqual(permissions.map(\.bitmap), [0x40])
    let restartIsCurrent = await observation.isCurrent(restart.receipt)
    XCTAssertFalse(restartIsCurrent)

    server.releaseDelayedBodies()
    let late = try await response.value
    let lateAfterRestart = try await restartedResponse.value
    XCTAssertEqual(late, html)
    XCTAssertEqual(lateAfterRestart, html)
    let oldCanAdopt = await first.canAdopt(in: observation, currentLaunch: updated.id)
    let restartedCanAdopt = await restart.canAdopt(in: observation, currentLaunch: updated.id)
    let latestCanAdopt = await updated.canAdopt(in: observation, currentLaunch: updated.id)
    XCTAssertFalse(oldCanAdopt || restartedCanAdopt)
    XCTAssertTrue(latestCanAdopt)
    XCTAssertEqual(live.server.requests.count, 1)
  }

  func testLateHTMLIsRejectedAfterSelectingAnotherServiceOnTheSameConnection() async throws {
    let html = Data("<main>Shared document address</main>".utf8)
    let server = try HTTPFixtureServer(.delayed, body: html, initialBytes: 0)
    defer { server.stop() }
    let live = try await startApplicationLive(.http(documentBase(server)), sharedInput: true)
    let input = try XCTUnwrap(live.input)
    let capture = try await input.attach(.captureFeed)
    addTeardownBlock { await input.detach(capture) }
    let observation = try await observeApplication(live.session)
    var reader = MMTTestReader(observation)
    _ = try await reader.baseline()
    let f = live.fixture
    live.server.sendLive(f.media(groups: 4..<5) + f.application(version: 1, sequence: 1))
    let first = try MMTClientLaunch(await reader.change(.ait))

    let alternate = try await alternateService(in: live)
    let client = testHTTPClient()
    defer { client.invalidateAndCancel() }
    let requested = expectation(description: "server holds the first service document")
    server.onRequest = { requested.fulfill() }
    let response = Task { try await download(first.url, using: client) }
    defer { response.cancel() }
    await fulfillment(of: [requested], timeout: 3)

    let replacement = Task { try await live.session.prepare(input, service: .canonical(alternate)) }
    defer { replacement.cancel() }
    try await waitFor("new live playback reader on the existing reception") {
      guard let queue = await input.statistics().playbackReader else { return false }
      return queue.lastReadAt == nil
    }
    live.server.sendLive(f.packageList(sequence: 2) + f.media(groups: 5..<8))
    let selected = try await replacement.value
    XCTAssertEqual(selected.serviceID, alternate)
    XCTAssertNotEqual(first.service, alternate)
    try await live.session.play()

    let currentObservation = try await observeApplication(live.session)
    var currentReader = MMTTestReader(currentObservation)
    _ = try await currentReader.baseline()
    live.server.sendLive(
      f.media(groups: 8..<9) + f.application(version: 1, sequence: 1, service: .second))
    let current = try MMTClientLaunch(await currentReader.change(.ait))
    XCTAssertEqual(current.service, alternate)
    XCTAssertEqual(current.url, first.url)
    server.releaseDelayedBodies()
    let late = try await response.value
    XCTAssertEqual(late, html)
    let oldIsCurrent = await observation.isCurrent(first.receipt)
    let oldBelongsToNew = await currentObservation.isCurrent(first.receipt)
    let newIsCurrent = await currentObservation.isCurrent(current.receipt)
    XCTAssertFalse(oldIsCurrent || oldBelongsToNew)
    XCTAssertTrue(newIsCurrent)
    XCTAssertEqual(live.server.requests.count, 1)
  }

  private func alternateService(in live: MMTLiveTest) async throws -> PlaybackServiceID {
    let deadline = ContinuousClock.now + .seconds(3)
    while ContinuousClock.now < deadline {
      let information = await live.session.serviceInformation()
      if let service = information.services.compactMap(\.id).first(where: {
        $0 != live.catalog.serviceID
      }) {
        return service
      }
      try await Task.sleep(for: .milliseconds(10))
    }
    throw MMTTestFailure.deadline
  }

  func testLaggingClientDiscardsPendingLaunchAndReadsFreshBaseline() async throws {
    let server = try HTTPFixtureServer(.unauthorized)
    defer { server.stop() }
    let live = try await startApplicationLive(.http(documentBase(server)))
    let observation = try await observeApplication(live.session)
    var slow = MMTTestReader(observation)
    _ = try await slow.baseline()
    let f = live.fixture
    live.server.sendLive(f.media(groups: 4..<5) + f.application(version: 1, sequence: 1))
    let pending = try MMTClientLaunch(await slow.change(.ait))

    var active = MMTTestReader(observation)
    _ = try await active.baseline()
    var changes = Data()
    for sequence in 2...81 {
      changes += f.application(
        version: sequence, sequence: sequence, control: sequence.isMultiple(of: 2) ? 4 : 1,
        permission: sequence == 81 ? 0x40 : 0x20)
    }
    live.server.sendLive(changes)
    // A second cursor waits for the last publication without advancing the first.
    while true {
      let state = try await active.change(.ait, allowingGap: true)
      if case .declared(let rules) = state.ait?.applications.first?.permissions,
        rules.first?.bitmap == 0x40
      {
        break
      }
    }
    guard case .gap(.historyLost) = try await slow.next() else {
      return XCTFail("Missing history gap")
    }
    let fresh = try MMTClientLaunch(await slow.baseline())
    XCTAssertEqual(fresh.url, pending.url)
    let oldIsCurrent = await observation.isCurrent(pending.receipt)
    let newIsCurrent = await observation.isCurrent(fresh.receipt)
    XCTAssertFalse(oldIsCurrent)
    XCTAssertTrue(newIsCurrent)
    XCTAssertEqual(server.requests.count, 0)
  }
}

extension MMTApplicationDataTests {
  func startApplicationLive(
    _ entry: MMTApplicationLiveFixture.Entry, unusedHTTPBase: URL? = nil,
    sharedInput: Bool = false
  ) async throws -> MMTLiveTest {
    let fixture = MMTApplicationLiveFixture(entry: entry, unusedHTTPBase: unusedHTTPBase)
    let server = try HTTPFixtureServer(.persistent, body: fixture.initial)
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    let session = await PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { MediaWorker() })
    addTeardownBlock {
      await session.stop()
      server.stop()
    }
    let request = HTTPRequest(url: server.url, kind: .live)
    let input: LiveInputSession?
    let catalog: PlaybackCatalog
    if sharedInput {
      let live = try LiveInputSession(
        request: request, configuration: .init(maxTotalBytes: 2 << 20))
      input = live
      catalog = try await session.prepare(live)
    } else {
      input = nil
      catalog = try await session.prepare(PlaybackSourceContext(.http(request)))
    }
    let clock = await backend.advancingClock()
    addTeardownBlock { clock.cancel() }
    try await session.play()
    return MMTLiveTest(
      fixture: fixture, server: server, backend: backend, session: session, catalog: catalog,
      input: input)
  }

  func observeApplication(_ session: PlaybackSession) async throws -> MMTApplicationReception {
    let observation = try await session.observeMMTApplicationPresentation().reception
    // Bound any suspended iterator if a regression drops the update it awaits.
    let deadline = Task {
      try? await Task.sleep(for: .seconds(15))
      if !Task.isCancelled { await observation.cancel() }
    }
    addTeardownBlock {
      deadline.cancel()
      await observation.cancel()
    }
    return observation
  }

  private func requireProgress(_ live: MMTLiveTest, after start: MMTOutputProgress? = nil)
    async throws
  {
    try await waitFor("live HEVC and AAC enqueues with an advancing output clock") {
      let current = await outputProgress(live.backend)
      return current.video > (start?.video ?? 0) && current.audio > (start?.audio ?? 0)
        && current.seconds > (start?.seconds ?? 0) + 0.1
    }
  }

  func waitFor(_ label: String, _ condition: () async -> Bool) async throws {
    let deadline = ContinuousClock.now + .seconds(5)
    while ContinuousClock.now < deadline {
      if await condition() { return }
      try await Task.sleep(for: .milliseconds(10))
    }
    XCTFail("Timed out waiting for \(label)")
    throw MMTTestFailure.deadline
  }
}

struct MMTLiveTest: Sendable {
  let fixture: MMTApplicationLiveFixture
  let server: HTTPFixtureServer
  let backend: FakeOutput
  let session: PlaybackSession
  let catalog: PlaybackCatalog
  let input: LiveInputSession?
}

struct MMTTestReader {
  private var iterator: MMTApplicationReception.AsyncIterator
  private var pending: ArraySlice<MMTApplicationChange> = []

  init(_ observation: MMTApplicationReception) { iterator = observation.makeAsyncIterator() }

  mutating func next() async throws -> MMTApplicationDelivery {
    guard let delivery = try await iterator.next() else { throw MMTTestFailure.endOfObservation }
    return delivery
  }

  mutating func baseline() async throws -> MMTApplicationState {
    guard case .baseline(let state) = try await next() else {
      throw MMTTestFailure.expectedBaseline
    }
    return state
  }

  mutating func change(_ kind: MMTApplicationChange.Kind, allowingGap: Bool = false) async throws
    -> MMTApplicationState
  {
    while true {
      while let change = pending.popFirst() {
        if change.kind == kind { return change.state }
      }
      switch try await next() {
      case .changes(let changes): pending = changes[...]
      case .gap where allowingGap: return try await baseline()
      default: throw MMTTestFailure.unexpectedDelivery
      }
    }
  }

  mutating func directory(named base: String) async throws -> MMTApplicationDirectory {
    while true {
      let state = try await change(.directory)
      if let directory = state.directories.first(where: { $0.baseDirectory == base }) {
        return directory
      }
    }
  }
}

private struct MMTOutputProgress: Sendable {
  let video: Int
  let audio: Int
  let seconds: Double
}

private func outputProgress(_ backend: FakeOutput) async -> MMTOutputProgress {
  await OutputActor.run {
    MMTOutputProgress(
      video: backend.videoPTS.count, audio: backend.audioPTS.count,
      seconds: backend.currentTime.seconds)
  }
}

private struct MMTClientLaunch {
  let id = UUID()
  let service: PlaybackServiceID
  let receipt: MMTApplicationReceipt
  let url: URL

  init(_ state: MMTApplicationState) throws {
    let ait = try XCTUnwrap(state.ait)
    let app = try XCTUnwrap(ait.applications.first)
    XCTAssertEqual(app.organizationID, 0x1234)
    XCTAssertEqual(app.applicationID, 0x0102_0304)
    XCTAssertEqual(app.controlCode, 1)
    guard case .http(let entry) = app.entry, let url = URL(string: entry),
      url.scheme == "http", url.host == "127.0.0.1"
    else {
      throw MMTTestFailure.invalidEntry
    }
    self.url = url
    service = state.service
    receipt = ait.receipt
  }

  func canAdopt(in observation: MMTApplicationReception, currentLaunch: UUID) async -> Bool {
    let current = await observation.isCurrent(receipt)
    return current && currentLaunch == id
  }
}

private func documentBase(_ server: HTTPFixtureServer) -> URL {
  server.url.deletingLastPathComponent().appendingPathComponent("bs4k", isDirectory: true)
}

private func testHTTPClient() -> URLSession {
  let configuration = URLSessionConfiguration.ephemeral
  configuration.timeoutIntervalForRequest = 4
  configuration.timeoutIntervalForResource = 5
  return URLSession(configuration: configuration)
}

private func download(_ url: URL, using client: URLSession) async throws -> Data {
  let (body, response) = try await client.data(from: url)
  guard response.url == url, let http = response as? HTTPURLResponse else {
    throw MMTTestFailure.invalidEntry
  }
  guard http.statusCode == 200 else { throw MMTTestFailure.httpStatus(http.statusCode) }
  return body
}

private func sha256(_ bytes: Data) -> String {
  SHA256.hash(data: bytes).map { String(format: "%02x", $0) }.joined()
}

private enum MMTTestFailure: Error, Equatable {
  case invalidEntry
  case httpStatus(Int)
  case deadline, endOfObservation, expectedBaseline, unexpectedDelivery
}
