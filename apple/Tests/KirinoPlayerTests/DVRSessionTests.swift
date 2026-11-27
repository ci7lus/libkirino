// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class DVRSessionTests: XCTestCase, @unchecked Sendable {
  func testReceiverContinuingAfterSealReportsEachEventOnce() async throws {
    let input = try LiveInputSession(
      request: .init(url: URL(string: "http://127.0.0.1/unused")!, kind: .live),
      configuration: .init(maxTotalBytes: 256 << 20))
    let scope = try NativeDVRScope(
      configuration: .init(
        buffers: .init(pastBufferBytes: 1 << 20, futureBufferBytes: 0)), input: input)
    let bytes = dvrTransport()
    XCTAssertEqual(
      bytes.withUnsafeBytes {
        kirino_dvr_feed(scope.handle, $0.bindMemory(to: UInt8.self).baseAddress, $0.count, 0, nil)
      }, KIRINO_OK)
    func seal() throws -> DVRHistoryEnd {
      var position = try XCTUnwrap(scope.snapshot(lifecycle: .receiving).ranges.first).begin.native
      var entry: OpaquePointer?
      XCTAssertEqual(kirino_dvr_entry_prepare(scope.handle, &position, &entry, nil), KIRINO_OK)
      defer { kirino_dvr_entry_release(entry) }
      var committed = KirinoDVREntryResult()
      XCTAssertEqual(kirino_dvr_entry_commit(entry, &committed, nil), KIRINO_OK)
      defer {
        kirino_dvr_reader_release(committed.reader)
        kirino_dvr_snapshot_release(committed.snapshot)
      }
      XCTAssertEqual(committed.window.state, KIRINO_DVR_SEALED)
      return try XCTUnwrap(DVRHistoryEnd(scope.statusValue().last_history_end))
    }
    let first = try seal()

    let id = UUID()
    let offset = UInt64(bytes.count)
    let queue = InputBuffer(capacity: bytes.count, offset: offset)
    XCTAssertTrue(queue.appendWithoutWaiting(bytes))
    let driver = SharedLiveInput(
      queue: queue, owner: input, id: id,
      capabilities: .init(finite: false, seekable: false, length: nil), witness: .unobserved)
    let lease = LiveInputLease(
      id: id, kind: .captureFeed, receptionID: 1, connectionRevision: 1,
      sourceID: scope.identity.id, startOffset: offset, identity: scope.identity, driver: driver)
    let seals = AsyncStream<DVRReceiveEnd>.makeStream()
    let receiver = DVRReceiver(
      scope: scope, lease: lease, generation: 1,
      sealed: {
        seals.continuation.yield($0)
        return true
      }, ended: { _ in })
    addTeardownBlock {
      receiver.cancel()
      await receiver.join()
    }
    func waitUntilDrained(at end: UInt64) async throws {
      let deadline = ContinuousClock.now + .seconds(3)
      while queue.position < end || queue.waitingReaders == 0 {
        guard ContinuousClock.now < deadline else { throw URLError(.timedOut) }
        try await Task.sleep(for: .milliseconds(2))
      }
    }
    try await waitUntilDrained(at: offset * 2)
    XCTAssertEqual(kirino_dvr_clear(scope.handle, true, nil), KIRINO_OK)
    XCTAssertTrue(queue.appendWithoutWaiting(bytes))
    try await waitUntilDrained(at: offset * 3)
    let second = try seal()
    XCTAssertNotEqual(first.revision, second.revision)
    XCTAssertTrue(queue.appendWithoutWaiting(bytes))
    queue.finish()
    await receiver.join()
    seals.continuation.finish()
    var received: [DVRReceiveEnd.Cause] = []
    for await event in seals.stream { received.append(event.cause) }
    XCTAssertEqual(received, [.windowSealed(first), .windowSealed(second)])
    XCTAssertEqual(queue.position, 4 * offset)
  }

  func testPresentedPositionResolvesAfterCaptureQueueDiscardsInput() throws {
    let input = try LiveInputSession(
      request: .init(url: URL(string: "http://127.0.0.1/unused")!, kind: .live),
      configuration: .init(maxTotalBytes: 256 << 20))
    let scope = try NativeDVRScope(
      configuration: .init(
        buffers: .init(pastBufferBytes: 1 << 20, futureBufferBytes: 0)), input: input)
    let source = KirinoSourceID(value: 901)
    XCTAssertEqual(kirino_dvr_bind_source(scope.handle, source, 1, 1, nil), KIRINO_OK)
    let transport = dvrTransport()
    let frameBytes = 4 * 188  // PAT, PMT, PCR and video PES in dvrTransport().
    let chunkBytes = frameBytes - 17  // Leave a partial TS packet on either side of the gap.
    let fanout = LiveInputFanout()
    let queue = fanout.add(UUID(), kind: .captureFeed, capacity: chunkBytes)
    for (chunk, offset) in stride(from: 0, to: transport.count, by: chunkBytes).enumerated() {
      let end = min(offset + chunkBytes, transport.count)
      fanout.publish(transport.subdata(in: offset..<end), offset: UInt64(offset))
      if chunk == 4 { continue }  // Leave the reader full when chunk 5 arrives.
      guard case .bytes(let bytes, let physicalOffset) = queue.read(chunkBytes) else {
        return XCTFail("Expected captured TS packets")
      }
      bytes.withUnsafeBytes {
        XCTAssertEqual(
          kirino_dvr_feed(
            scope.handle, $0.bindMemory(to: UInt8.self).baseAddress,
            bytes.count, physicalOffset, nil), KIRINO_OK)
      }
    }
    XCTAssertEqual(fanout.discardedCaptureBytes, chunkBytes)
    let frame = 12
    var proof = KirinoDVRSourcePosition()
    proof.reception_id = 1
    proof.connection_revision = 1
    proof.raw_observation = KirinoObservationID(source: source, acquisition_epoch: 1)
    proof.ts_service_id = 100
    proof.pes_offset = UInt64(frame * frameBytes + 3 * 188)
    proof.raw_pts90k = UInt64((frame + 1) * 90000)
    var result = KirinoDVRPositionResult()
    XCTAssertEqual(
      kirino_dvr_resolve_source_position(scope.handle, &proof, &result, nil), KIRINO_OK)
    XCTAssertEqual(result.reason, KIRINO_DVR_AVAILABLE)
  }

  func testRetainedSnapshotAllowsRefreshWithDefaultQuota() async throws {
    let part = dvrTransport()
    var body = Data()
    for index in 0..<512 {
      body.append(dvrShiftedTimestamps(part, ticks: UInt64(index * 16 * 90000)))
    }
    let server = try HTTPFixtureServer(.live, body: body)
    let input = try LiveInputSession(
      request: .init(url: server.url, kind: .live),
      configuration: .init(maxTotalBytes: 64 << 20, dvrIngressBytes: 16 << 20))
    let dvr = try DVRSession(
      configuration: .init(
        buffers: .init(pastBufferBytes: 16 << 20, futureBufferBytes: 16 << 20),
        resourceLimits: .init(maxTotalBytes: 40 << 20)))
    addTeardownBlock {
      _ = await dvr.cancel()
      server.stop()
    }
    try await dvr.start(input)
    var latest: DVRSnapshot? = try await dvr.snapshot()
    let deadline = ContinuousClock.now + .seconds(5)
    while await dvr.status().lifecycle == .receiving, ContinuousClock.now < deadline {
      try await Task.sleep(for: .milliseconds(1))
    }
    let completed = await dvr.status()
    // EOF is an input error for a live stream; retained history remains readable.
    XCTAssertEqual(completed.lifecycle, .failed)
    XCTAssertEqual(completed.lastReceiveEnd?.cause, .inputFailure(.ioError, nil))
    latest = try await dvr.snapshot()
    XCTAssertGreaterThanOrEqual(latest!.retainedEnd, UInt64(body.count - 188))
    XCTAssertEqual(latest!.ranges.count, 1)
    let native = await dvr.native
    let scope = try XCTUnwrap(native)
    var before = KirinoDVRMemoryUsage()
    _ = kirino_dvr_memory_usage(scope.handle, &before)
    var held: [DVRSnapshot] = []
    for _ in 0..<3 { held.append(try await dvr.snapshot()) }
    XCTAssertEqual(held.map { $0.ranges.count }, [1, 1, 1])
    var during = KirinoDVRMemoryUsage()
    _ = kirino_dvr_memory_usage(scope.handle, &during)
    held.removeAll()
    var after = KirinoDVRMemoryUsage()
    _ = kirino_dvr_memory_usage(scope.handle, &after)
    XCTAssertGreaterThan(during.used_bytes, before.used_bytes)
    XCTAssertEqual(after.used_bytes, before.used_bytes)
    latest = nil
  }
  func testPastBytesZeroDisablesDVRButNotExplicitRecording() async throws {
    let server = try HTTPFixtureServer(.persistentDelayed, size: 32768, initialBytes: 4096)
    defer { server.stop() }
    let input = try LiveInputSession(
      request: HTTPRequest(url: server.url, kind: .live),
      configuration: .init(maxTotalBytes: 8 * 1024 * 1024))
    let dvr = try DVRSession(
      configuration: .init(
        buffers: .init(pastBufferBytes: 0, futureBufferBytes: 1880),
        resourceLimits: .init(maxTotalBytes: 4 * 1024 * 1024)))
    try await dvr.start(input)
    XCTAssertEqual(server.requests.count, 0)
    inputAssertEqual(await input.statistics().reservedBytes, 0)
    let snapshot = try await dvr.snapshot()
    XCTAssertTrue(snapshot.ranges.isEmpty)
    XCTAssertEqual(snapshot.reason, .disabled)
    let path = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    defer { try? FileManager.default.removeItem(at: path) }
    let job = try await dvr.record(from: .liveEdge, to: path)
    XCTAssertEqual(server.requests.count, 1)
    server.releaseDelayedBodies()
    try await job.finish()
    let result = await job.result()
    XCTAssertTrue(result.recording)
    let final = try await dvr.finish()
    XCTAssertEqual(final.reason, .disabled)
    inputAssertEqual(await input.statistics().activeHTTPRequests, 0)
  }
  func testAutomaticAndExplicitIndexEntryConfiguration() throws {
    let buffers = PlaybackBufferConfiguration(pastBufferBytes: 188 * 64, futureBufferBytes: 0)
    var limits = DVRResourceLimits()
    XCTAssertNil(limits.indexEntries)
    XCTAssertEqual(
      try DVRConfiguration(buffers: buffers, resourceLimits: limits).native.max_index_entries,
      KIRINO_DVR_AUTOMATIC_INDEX_ENTRIES)
    for entries in [0, 512, 8192, 32768] {
      limits.indexEntries = entries
      XCTAssertEqual(
        try DVRConfiguration(buffers: buffers, resourceLimits: limits).native.max_index_entries,
        UInt64(entries))
    }
    limits.indexEntries = -1
    XCTAssertThrowsError(try DVRConfiguration(buffers: buffers, resourceLimits: limits).native)
  }
  func testInvalidAndOverflowConfiguration() throws {
    for buffers in [
      PlaybackBufferConfiguration(pastBufferBytes: -1, futureBufferBytes: 0),
      .init(pastBufferBytes: 1, futureBufferBytes: 188),
      .init(pastBufferBytes: Int.max, futureBufferBytes: 188),
    ] {
      XCTAssertThrowsError(try DVRSession(configuration: .init(buffers: buffers)))
    }
  }
  func testDVRFinishDoesNotCloseLivePlayback() async throws {
    let server = try HTTPFixtureServer(.persistentDelayed, body: dvrTransport())
    defer { server.stop() }
    let input = try LiveInputSession(
      request: HTTPRequest(url: server.url, kind: .live),
      configuration: .init(maxTotalBytes: 8 * 1024 * 1024))
    let playback = try await input.attach(.livePlayback)
    var limits = DVRResourceLimits(maxTotalBytes: 4 * 1024 * 1024)
    limits.jobs = 0
    let dvr = try DVRSession(
      configuration: .init(
        buffers: .init(pastBufferBytes: 188 * 64, futureBufferBytes: 188 * 64),
        resourceLimits: limits))
    try await dvr.start(input)
    XCTAssertEqual(server.requests.count, 1)
    _ = try await dvr.finish()
    inputAssertEqual(await input.statistics().activeHTTPRequests, 1)
    server.releaseDelayedBodies()
    guard case .bytes = await InputTestDriver.read(playback.driver) else {
      return XCTFail("playback ended")
    }
    await input.detach(playback)
  }
  func testFutureLimitClosesHTTPWithoutRecording() async throws {
    let server = try HTTPFixtureServer(.persistentDelayed, body: dvrTransport())
    defer { server.stop() }
    let input = try LiveInputSession(
      request: HTTPRequest(url: server.url, kind: .live),
      configuration: .init(maxTotalBytes: 8 * 1024 * 1024))
    var limits = DVRResourceLimits(maxTotalBytes: 4 * 1024 * 1024)
    limits.jobs = 0
    let dvr = try DVRSession(
      configuration: .init(
        buffers: .init(pastBufferBytes: 188 * 64, futureBufferBytes: 0),
        resourceLimits: limits))
    try await dvr.start(input)
    var snapshot = try await dvr.snapshot()
    let deadline = ContinuousClock.now + .seconds(2)
    while snapshot.ranges.isEmpty, ContinuousClock.now < deadline {
      await Task.yield()
      snapshot = try await dvr.snapshot()
    }
    let position = try XCTUnwrap(snapshot.ranges.first?.begin)
    let native = await dvr.native
    let scope = try XCTUnwrap(native)
    var pos = position.native
    var window = KirinoDVRWindowResult()
    XCTAssertEqual(dvrEnterWindow(scope.handle, &pos, &window), KIRINO_OK)
    server.releaseDelayedBodies()
    while await input.statistics().activeHTTPRequests != 0, ContinuousClock.now < deadline {
      await Task.yield()
    }
    inputAssertEqual(await input.statistics().activeHTTPRequests, 0)
    let final = try await dvr.snapshot()
    XCTAssertEqual(final.reason, .futureLimit)
    _ = await dvr.cancel()
  }

  func testCancelJoinsPendingCaptureOpen() async throws {
    let gate = DVRHeaderGate()
    let server = try HTTPFixtureServer(.persistent, body: dvrTransport())
    defer { server.stop() }
    let input = try LiveInputSession(
      request: HTTPRequest(
        url: server.url, kind: .live,
        headers: { await gate.headers() }), configuration: .init(maxTotalBytes: 8 * 1024 * 1024))
    var limits = DVRResourceLimits(maxTotalBytes: 4 * 1024 * 1024)
    limits.jobs = 0
    let dvr = try DVRSession(
      configuration: .init(
        buffers: .init(pastBufferBytes: 188 * 64, futureBufferBytes: 188 * 64),
        resourceLimits: limits))
    let starting = Task { try await dvr.start(input) }
    while await gate.calls == 0 { await Task.yield() }
    let cancellation = Task { await dvr.cancel() }
    for _ in 0..<100 { await Task.yield() }
    inputAssertEqual(await input.statistics().activeHTTPRequests, 0)
    await gate.release()
    _ = await cancellation.value
    do {
      try await starting.value
      XCTFail("cancelled start succeeded")
    } catch {}
    inputAssertEqual(await input.statistics().activeHTTPRequests, 0)
  }

  func testPlaybackAndDVRUseOneHTTPRequestInBothStartOrders() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
    let body = try Data(contentsOf: root.appendingPathComponent(".local/fixtures/avc-stereo.ts"))
    for dvrFirst in [true, false] {
      let server = try HTTPFixtureServer(.persistent, body: body)
      defer { server.stop() }
      let gate = DVRHeaderGate()
      let input = try LiveInputSession(
        request: HTTPRequest(
          url: server.url, kind: .live,
          headers: { await gate.headers() }),
        configuration: .init(
          maxTotalBytes: 32 * 1024 * 1024,
          liveReaderBytes: 4 * 1024 * 1024, dvrIngressBytes: 4 * 1024 * 1024))
      let dvr = try DVRSession(
        configuration: .init(
          buffers: .init(pastBufferBytes: 524288, futureBufferBytes: 524288),
          resourceLimits: .init(maxTotalBytes: 16 * 1024 * 1024)))
      let output = await OutputActor.run {
        let backend = FakeOutput()
        backend.autoComplete = true
        return AppleOutput(backend: backend)
      }
      let session = PlaybackSession(output: output, workerFactory: { MediaWorker() })
      let startingDVR: Task<Void, Error>
      let preparing: Task<PlaybackCatalog, Error>
      if dvrFirst {
        startingDVR = Task { try await dvr.start(input) }
        while await gate.calls == 0 { await Task.yield() }
        preparing = Task { try await session.prepare(input) }
      } else {
        preparing = Task { try await session.prepare(input) }
        while await gate.calls == 0 { await Task.yield() }
        startingDVR = Task { try await dvr.start(input) }
      }
      let deadline = ContinuousClock.now + .seconds(3)
      while await input.statistics().reservedBytes < 24 * 1024 * 1024,
        ContinuousClock.now < deadline
      {
        await Task.yield()
      }
      await gate.release()
      try await startingDVR.value
      _ = try await preparing.value
      XCTAssertEqual(server.requests.count, 1)
      inputAssertEqual(await gate.calls, 1)
      await session.pause()
      inputAssertEqual(await input.statistics().activeHTTPRequests, 1)
      _ = try await dvr.finish()
      inputAssertEqual(await input.statistics().activeHTTPRequests, 0)
      await session.stop()
    }
  }

  func testFutureLimitKeepsRecordingOnSameConnection() async throws {
    let server = try HTTPFixtureServer(.persistentDelayed, body: dvrTransport())
    defer { server.stop() }
    let input = try LiveInputSession(
      request: HTTPRequest(url: server.url, kind: .live),
      configuration: .init(maxTotalBytes: 16 * 1024 * 1024))
    let dvr = try DVRSession(
      configuration: .init(
        buffers: .init(pastBufferBytes: 188 * 64, futureBufferBytes: 0),
        resourceLimits: .init(maxTotalBytes: 8 * 1024 * 1024)))
    try await dvr.start(input)
    var snapshot = try await dvr.snapshot()
    let deadline = ContinuousClock.now + .seconds(3)
    while snapshot.ranges.isEmpty, ContinuousClock.now < deadline {
      await Task.yield()
      snapshot = try await dvr.snapshot()
    }
    let position = try XCTUnwrap(snapshot.ranges.first?.begin)
    let path = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    defer {
      if FileManager.default.fileExists(atPath: path.path) {
        try? FileManager.default.removeItem(at: path)
      }
    }
    let job = try await dvr.record(from: .liveEdge, to: path)
    let native = await dvr.native
    let scope = try XCTUnwrap(native)
    var pos = position.native
    var window = KirinoDVRWindowResult()
    XCTAssertEqual(dvrEnterWindow(scope.handle, &pos, &window), KIRINO_OK)
    let retained = try await dvr.snapshot().retainedEnd
    server.releaseDelayedBodies()
    var saved = 0
    while saved == 0, ContinuousClock.now < deadline {
      if FileManager.default.fileExists(atPath: path.path) {
        saved = (try Data(contentsOf: path)).count
      }
      await Task.yield()
    }
    XCTAssertGreaterThan(saved, 0)
    inputAssertEqual(await input.statistics().activeHTTPRequests, 1)
    inputAssertEqual(try await dvr.snapshot().retainedEnd, retained)
    XCTAssertEqual(server.requests.count, 1)
    try await job.finish()
    let result = await job.result()
    XCTAssertEqual(result.end, .finished)
    XCTAssertGreaterThan(result.completePacketBytes, 0)
    inputAssertEqual(await input.statistics().activeHTTPRequests, 0)
    _ = await dvr.cancel()
  }

}
