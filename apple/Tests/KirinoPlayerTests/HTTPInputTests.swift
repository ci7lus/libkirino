// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import Network
import XCTest

@testable import KirinoPlayer

final class HTTPInputTests: XCTestCase, @unchecked Sendable {
  func testContextCarriesAnalysisWitnessIntoConditionalPreparationWithFreshHeaders() async throws {
    let server = try HTTPFixtureServer(.range, size: 8192, reopenMode: .conditionalRange)
    defer { server.stop() }
    let counter = HeaderCounter()
    let context = try PlaybackSourceContext(
      .http(
        .init(
          url: server.url, kind: .recording,
          headers: { ["X-Fixture-Token": String(await counter.next())] })))
    let result = try await AnalysisRunner.run(
      source: context,
      request: .init(information: .input, maxInputBytes: 4096))
    let prepared = try PreparedSource(context)
    let opened = try await prepared.open(purpose: .prepare)
    defer { opened.driver.cancel() }
    XCTAssertEqual(opened.sourceID, result.format.sourceID)
    XCTAssertEqual(opened.identityEvidence.confidence, .verified)
    let (bytes, failure) = await InputTestDriver.drain(opened.driver)
    XCTAssertNil(failure)
    XCTAssertEqual(bytes, server.body)
    XCTAssertEqual(server.requests.count, 2)
    XCTAssertTrue(server.requests[0].lowercased().contains("x-fixture-token: 1\r\n"))
    XCTAssertTrue(server.requests[1].lowercased().contains("x-fixture-token: 2\r\n"))
    XCTAssertTrue(server.requests[1].lowercased().contains("if-range: \"fixture-v1\"\r\n"))
  }
  func testContextRejectsChangedRecordingAfterAnalysis() async throws {
    for mode in [HTTPFixtureServer.Mode.reopenChanged, .reopenLength, .reopenIgnored] {
      let server = try HTTPFixtureServer(mode, size: 8192)
      defer { server.stop() }
      let context = try PlaybackSourceContext(.http(.init(url: server.url, kind: .recording)))
      _ = try await AnalysisRunner.run(
        source: context,
        request: .init(information: .input, maxInputBytes: 4096))
      do {
        let opened = try await PreparedSource(context).open(purpose: .prepare)
        opened.driver.cancel()
        XCTFail("Changed representation reused the analyzed source")
      } catch { XCTAssertEqual(error as? InputFailure, .sourceChanged) }
      XCTAssertEqual(server.requests.count, 2)
    }
  }
  func testContextPreservesUncertaintyWhenLaterOpenHasAStrongValidator() async throws {
    let server = try HTTPFixtureServer(
      .range, size: 8192,
      validatorHeaders: [1: "ETag: W/\"fixture-v1\"\r\n"])
    defer { server.stop() }
    let context = try PlaybackSourceContext(.http(.init(url: server.url, kind: .recording)))
    _ = try await AnalysisRunner.run(
      source: context,
      request: .init(information: .input, maxInputBytes: 4096))
    let opened = try await PreparedSource(context).open(purpose: .prepare)
    opened.driver.cancel()
    await opened.driver.join()
    XCTAssertEqual(opened.identityEvidence.confidence, .uncertain)
    XCTAssertFalse(server.requests[1].lowercased().contains("if-range:"))
  }
  func testLiveContextDoesNotShareIdentitiesAcrossIndependentReceptions() async throws {
    let server = try HTTPFixtureServer(.live, size: 8192)
    defer { server.stop() }
    let context = try PlaybackSourceContext(.http(.init(url: server.url, kind: .live)))
    let a = try PreparedSource(context)
    let b = try PreparedSource(context)
    let first = try await a.open(purpose: .prepare)
    first.driver.cancel()
    await first.driver.join()
    let second = try await b.open(purpose: .prepare)
    second.driver.cancel()
    await second.driver.join()
    let third = try await b.open(purpose: .prepare)
    third.driver.cancel()
    await third.driver.join()
    XCTAssertNotEqual(first.sourceID, second.sourceID)
    XCTAssertNotEqual(second.sourceID, third.sourceID)
    XCTAssertNil(context.witness)
    XCTAssertEqual(server.requests.count, 3)
  }
  func testTransportPayloadCountIncludesTransferDetachedBySeekAndCancel() async throws {
    let server = try HTTPFixtureServer(.rangeDelayed, size: 32768, reopenMode: .range)
    defer { server.stop() }
    let input = HTTPInput(request: .init(url: server.url, kind: .recording))
    _ = try await input.open()
    inputAssertEqual(await InputTestDriver.read(input), .bytes(server.body.prefix(4096), offset: 0))
    XCTAssertEqual(input.transportBytesReceived, 4096)
    XCTAssertEqual(input.seek(8192, whence: KIRINO_SEEK_SET).actual_offset, 8192)
    let (bytes, failure) = await InputTestDriver.drain(input)
    await input.join()
    XCTAssertNil(failure)
    XCTAssertEqual(bytes, server.body.suffix(from: 8192))
    XCTAssertEqual(input.transportBytesReceived, 4096 + 24576)
    input.cancel()
    await input.join()
    XCTAssertEqual(input.transportBytesReceived, 4096 + 24576)

    let cancelled = HTTPInput(request: .init(url: server.url, kind: .recording), capacity: 4096)
    _ = try await cancelled.open()
    _ = await InputTestDriver.read(cancelled)
    let receivedBeforeCancel = cancelled.transportBytesReceived
    XCTAssertGreaterThan(receivedBeforeCancel, 0)
    cancelled.cancel()
    await cancelled.join()
    XCTAssertGreaterThanOrEqual(cancelled.transportBytesReceived, receivedBeforeCancel)
  }

  func testPreparedRecordingReopenRetainsStrongIdentityWithoutEchoedETag() async throws {
    let server = try HTTPFixtureServer(.range, size: 8192, reopenMode: .conditionalRange)
    defer { server.stop() }
    let prepared = try PreparedSource(
      PlaybackSourceContext(.http(.init(url: server.url, kind: .recording))))
    let first = try await prepared.open(purpose: .prepare)
    let original = first.driver.identityWitness
    first.driver.cancel()
    await first.driver.join()
    let second = try await prepared.open(purpose: .recordingSeek)
    defer { second.driver.cancel() }
    XCTAssertEqual(second.sourceID, first.sourceID)
    XCTAssertNotEqual(second.id, first.id)
    XCTAssertEqual(second.driver.identityWitness, original)
    XCTAssertEqual(second.identityEvidence, original.evidence)
    XCTAssertEqual(second.identityEvidence.confidence, .verified)
    let (bytes, failure) = await InputTestDriver.drain(second.driver)
    XCTAssertNil(failure)
    XCTAssertEqual(bytes, server.body)
    XCTAssertEqual(server.requests.count, 2)
    XCTAssertTrue(server.requests[1].lowercased().contains("if-range: \"fixture-v1\"\r\n"))
  }

  func testConditionalReopenPreservesIfRangeThroughRedirectToSameFinalURL() async throws {
    let server = try HTTPFixtureServer(
      .range, size: 8192,
      responseModes: [1: .sameOriginRedirect, 3: .sameOriginRedirect, 4: .conditionalRange])
    defer { server.stop() }
    let prepared = try PreparedSource(
      PlaybackSourceContext(.http(.init(url: server.url, kind: .recording))))
    let first = try await prepared.open(purpose: .prepare)
    let original = first.driver.identityWitness
    first.driver.cancel()
    await first.driver.join()
    let second = try await prepared.open(purpose: .recordingSeek)
    defer { second.driver.cancel() }
    XCTAssertEqual(second.driver.identityWitness, original)
    let (bytes, failure) = await InputTestDriver.drain(second.driver)
    XCTAssertNil(failure)
    XCTAssertEqual(bytes, server.body)
    XCTAssertEqual(server.requests.count, 4)
    XCTAssertTrue(server.requests[3].hasPrefix("GET /relocated HTTP/1.1\r\n"))
    for request in server.requests.suffix(2) {
      XCTAssertTrue(request.lowercased().contains("if-range: \"fixture-v1\"\r\n"))
    }
  }

  func testConditionalReopenStillRejectsDifferentFinalURL() async throws {
    let target = try HTTPFixtureServer(.conditionalRange, size: 8192)
    let server = try HTTPFixtureServer(
      .range, size: 8192, redirect: target.url, reopenMode: .redirect)
    defer {
      server.stop()
      target.stop()
    }
    let prepared = try PreparedSource(
      PlaybackSourceContext(.http(.init(url: server.url, kind: .recording))))
    let first = try await prepared.open(purpose: .prepare)
    first.driver.cancel()
    await first.driver.join()
    do {
      let second = try await prepared.open(purpose: .recordingSeek)
      second.driver.cancel()
      XCTFail("matching conditional response changed the final resource URL")
    } catch { inputAssertEqual(error as? InputFailure, .sourceChanged) }
    XCTAssertEqual(server.requests.count, 2)
    XCTAssertEqual(target.requests.count, 1)
    XCTAssertTrue(target.requests[0].lowercased().contains("if-range: \"fixture-v1\"\r\n"))
  }

  func testMissingEchoStillRequiresStrongConditionalRequestAndSameKnownResource() async throws {
    let strong = HTTPValidator(name: "ETag", value: "\"fixture-v1\"")
    let date = HTTPValidator(name: "Last-Modified", value: "Wed, 21 Oct 2015 07:28:00 GMT")
    for (kind, validator, hasURL) in [
      (HTTPRequest.Kind.recording, date, true), (.live, strong, true), (.recording, strong, false),
    ] {
      let server = try HTTPFixtureServer(.noValidator, size: 8192)
      defer { server.stop() }
      let expected = HTTPIdentityWitness(
        validator: validator, byteLength: 8192,
        rangeValidated: true, representationURL: hasURL ? server.url : nil)
      let input = HTTPInput(request: .init(url: server.url, kind: kind), expected: expected)
      defer { input.cancel() }
      do {
        _ = try await input.open()
        XCTFail("missing echo established an unproven identity")
      } catch { inputAssertEqual(error as? InputFailure, .sourceChanged) }
      XCTAssertEqual(input.bytesFetched, 0)
      XCTAssertEqual(server.requests.count, 1)
      if kind == .live {
        XCTAssertFalse(server.requests[0].lowercased().contains("if-range:"))
      } else {
        XCTAssertTrue(server.requests[0].contains("If-Range: \(validator.value)\r\n"))
      }
      await input.join()
    }
  }

  func testConditionalMissingEchoStillRejectsInvalidRangeLengthAndFallback() async throws {
    for mode in [
      HTTPFixtureServer.Mode.wrongRange, .rangeLengthMismatch, .rangePastEnd,
      .reopenLength, .ignored, .nonAuthoritative,
    ] {
      let server = try HTTPFixtureServer(
        .range, size: 8192, reopenMode: mode,
        validatorHeaders: [2: ""])
      defer { server.stop() }
      let first = HTTPInput(request: .init(url: server.url, kind: .recording))
      _ = try await first.open()
      guard case .http(let original) = first.identityWitness else {
        return XCTFail("no HTTP identity")
      }
      first.cancel()
      await first.join()
      let input = HTTPInput(
        request: .init(url: server.url, kind: .recording), expected: original,
        startOffset: 4096, rangeEnd: 6143)
      defer { input.cancel() }
      do {
        _ = try await input.open()
        XCTFail("invalid conditional response accepted: \(mode)")
      } catch {
        inputAssertEqual(
          error as? InputFailure,
          mode == .reopenLength || mode == .ignored || mode == .nonAuthoritative
            ? .sourceChanged : .ioError)
      }
      XCTAssertEqual(input.bytesFetched, 0)
      XCTAssertTrue(server.requests[1].lowercased().contains("if-range: \"fixture-v1\"\r\n"))
      await input.join()
    }
  }

  func testConditionalReopenRejectsChangedOrWeakEchoedETag() async throws {
    for etag in ["\"fixture-v2\"", "W/\"fixture-v1\""] {
      let server = try HTTPFixtureServer(
        .range, size: 8192,
        validatorHeaders: [2: "ETag: \(etag)\r\n"])
      defer { server.stop() }
      let prepared = try PreparedSource(
        PlaybackSourceContext(.http(.init(url: server.url, kind: .recording))))
      let first = try await prepared.open(purpose: .prepare)
      first.driver.cancel()
      await first.driver.join()
      do {
        let second = try await prepared.open(purpose: .recordingSeek)
        second.driver.cancel()
        XCTFail("contradictory ETag accepted")
      } catch { inputAssertEqual(error as? InputFailure, .sourceChanged) }
      XCTAssertEqual(server.requests.count, 2)
      XCTAssertTrue(server.requests[1].lowercased().contains("if-range: \"fixture-v1\"\r\n"))
    }
  }

  func testWeakInitialETagCannotBecomeVerifiedThroughMissingEcho() async throws {
    let server = try HTTPFixtureServer(
      .range, size: 8192, reopenMode: .noValidator,
      validatorHeaders: [1: "ETag: W/\"fixture-v1\"\r\n"])
    defer { server.stop() }
    let prepared = try PreparedSource(
      PlaybackSourceContext(.http(.init(url: server.url, kind: .recording))))
    let first = try await prepared.open(purpose: .prepare)
    XCTAssertEqual(first.identityEvidence.confidence, .uncertain)
    first.driver.cancel()
    await first.driver.join()
    let second = try await prepared.open(purpose: .recordingSeek)
    second.driver.cancel()
    await second.driver.join()
    XCTAssertEqual(second.identityEvidence.confidence, .uncertain)
    XCTAssertFalse(server.requests[1].lowercased().contains("if-range:"))
  }

  func testShortSegmentsJoinAtAcceptedOffsetsUntilResourceEOF() async throws {
    let server = try HTTPFixtureServer(.shortRange, size: 32771)
    defer { server.stop() }
    let input = HTTPInput(request: .init(url: server.url, kind: .recording), capacity: 4096)
    defer { input.cancel() }
    inputAssertEqual(try await input.open(), .init(finite: true, seekable: true, length: 32771))
    var bytes = Data()
    readLoop: while true {
      switch await InputTestDriver.read(input, maximum: 997) {
      case .bytes(let chunk, let offset):
        XCTAssertEqual(offset, UInt64(bytes.count))
        bytes.append(chunk)
      case .end: break readLoop
      case .control: continue
      case .failure(let failure): return XCTFail("valid segment failed: \(failure)")
      }
      if bytes.count == server.body.count { break }
    }
    inputAssertEqual(await InputTestDriver.read(input), .end)
    await input.join()
    XCTAssertEqual(bytes, server.body)
    XCTAssertEqual(server.requests.count, 5)
    for (index, request) in server.requests.enumerated() {
      XCTAssertTrue(request.lowercased().contains("range: bytes=\(index * 8192)-\r\n"))
      if index > 0 { XCTAssertTrue(request.lowercased().contains("if-range: \"fixture-v1\"")) }
    }
    XCTAssertEqual(server.bodyBytesSentByRequest.values.reduce(0, +), server.body.count)
    XCTAssertEqual(input.bytesFetched, server.body.count)
    XCTAssertEqual(input.transportBytesReceived, Int64(server.body.count))
    XCTAssertLessThanOrEqual(input.peakBufferBytes, 4096)
  }

  func testNonAuthoritativeBodyIsSequentialAndCannotSatisfyBoundedRange() async throws {
    let server = try HTTPFixtureServer(.nonAuthoritative, size: 16387)
    defer { server.stop() }
    let input = HTTPInput(request: .init(url: server.url, kind: .recording))
    defer { input.cancel() }
    inputAssertEqual(try await input.open(), .init(finite: true, seekable: false, length: 16387))
    let (bytes, failure) = await InputTestDriver.drain(input)
    XCTAssertEqual(bytes, server.body)
    XCTAssertNil(failure)
    XCTAssertEqual(input.seek(1, whence: KIRINO_SEEK_SET).status, KIRINO_UNSUPPORTED)
    let bounded = HTTPInput(
      request: .init(url: server.url, kind: .recording),
      startOffset: 4096, rangeEnd: 8191)
    defer { bounded.cancel() }
    do {
      _ = try await bounded.open()
      XCTFail("203 satisfied a bounded range")
    } catch { inputAssertEqual(error as? InputFailure, .ioError) }
    inputAssertEqual(await InputTestDriver.read(bounded), .failure(.ioError))
    await input.join()
    await bounded.join()
  }

  func testBoundedSegmentsRejectDeclaredOverrunAndLengthMismatch() async throws {
    for mode in [HTTPFixtureServer.Mode.rangePastEnd, .rangeLengthMismatch] {
      let server = try HTTPFixtureServer(mode, size: 16384)
      defer { server.stop() }
      let input = HTTPInput(
        request: .init(url: server.url, kind: .recording),
        startOffset: 4096, rangeEnd: 8191)
      defer { input.cancel() }
      do {
        _ = try await input.open()
        XCTFail("invalid bounded segment accepted")
      } catch { inputAssertEqual(error as? InputFailure, .ioError) }
      inputAssertEqual(await InputTestDriver.read(input), .failure(.ioError))
      await input.join()
      XCTAssertEqual(server.requests.count, 1)
      XCTAssertEqual(input.bytesFetched, 0)
    }
  }

  func testIgnoredRangeDoesNotOpenDurationConnection() async throws {
    let server = try HTTPFixtureServer(.ignored, size: 8192)
    defer { server.stop() }
    let prepared = try PreparedSource(
      PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .recording))))
    let primary = try await prepared.open(purpose: .prepare)
    defer { primary.driver.cancel() }
    do {
      let probe = try await prepared.open(purpose: .durationProbe)
      probe.driver.cancel()
      XCTFail("duration opened without validated Range support")
    } catch { inputAssertEqual(error as? InputFailure, .unsupported) }
    inputAssertEqual(server.requests.count, 1)
  }
  func testPreparedRecordingChecksFreshConnections() async throws {
    for mode in [HTTPFixtureServer.Mode.reopenChanged, .reopenLength, .reopenIgnored] {
      let server = try HTTPFixtureServer(mode, size: 8192)
      defer { server.stop() }
      let prepared = try PreparedSource(
        PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .recording))))
      let initial = try await prepared.open(purpose: .prepare)
      initial.driver.cancel()
      do {
        let changed = try await prepared.open(purpose: .recordingSeek)
        changed.driver.cancel()
        XCTFail("changed recording accepted as the same source")
      } catch { inputAssertEqual(error as? InputFailure, .sourceChanged) }
      inputAssertEqual(server.requests.count, 2)
      inputAssertTrue(server.requests.last!.lowercased().contains("if-range: \"fixture-v1\""))
    }
  }
  func testPreparedIdentityAndUncertainValidator() async throws {
    let server = try HTTPFixtureServer(.noValidator, size: 8192)
    defer { server.stop() }
    let counter = HeaderCounter()
    let request = HTTPRequest(
      url: server.url, kind: .recording,
      headers: {
        ["X-Open": String(await counter.next())]
      })
    let prepared = try PreparedSource(PlaybackSourceContext(.http(request)))
    let first = try await prepared.open(purpose: .prepare)
    inputAssertEqual(first.identityEvidence.confidence, .uncertain)
    first.driver.cancel()
    let second = try await prepared.open(purpose: .recordingSeek)
    defer { second.driver.cancel() }
    inputAssertEqual(first.sourceID, second.sourceID)
    inputAssertTrue(first.id != second.id)
    inputAssertEqual(second.identityEvidence.confidence, .uncertain)
    let fresh = try PreparedSource(PlaybackSourceContext(.http(request)))
    let third = try await fresh.open(purpose: .prepare)
    defer { third.driver.cancel() }
    inputAssertTrue(first.sourceID != third.sourceID)
    inputAssertEqual(server.requests.count, 3)
    for (index, text) in server.requests.enumerated() {
      inputAssertTrue(text.lowercased().contains("x-open: \(index + 1)"))
    }
  }
  func testPreparedLiveReconnectCreatesFreshSource() async throws {
    let server = try HTTPFixtureServer(.delayed, size: 8192)
    defer { server.stop() }
    let prepared = try PreparedSource(
      PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .live))))
    let initial = try await prepared.open(purpose: .prepare)
    initial.driver.cancel()
    let reconnect = try await prepared.open(purpose: .liveReconnect)
    defer { reconnect.driver.cancel() }
    inputAssertTrue(initial.sourceID != reconnect.sourceID)
    inputAssertEqual(reconnect.sourceID, prepared.sourceID)
    inputAssertFalse(prepared.capabilities(for: reconnect).finite)
    inputAssertEqual(server.requests.count, 2)
    inputAssertFalse(server.requests.contains { $0.lowercased().contains("\r\nrange:") })
  }
  func testRangeReadSeekAndExactEOF() async throws {
    let server = try HTTPFixtureServer(.range, size: 150003)
    defer { server.stop() }
    let input = HTTPInput(request: HTTPRequest(url: server.url, kind: .recording))
    defer { input.cancel() }
    inputAssertEqual(
      try await input.open(), InputCapabilities(finite: true, seekable: true, length: 150003))
    inputAssertEqual(
      await InputTestDriver.read(input, maximum: 13),
      .bytes(server.body.prefix(13), offset: 0))
    inputAssertEqual(input.seek(100000, whence: KIRINO_SEEK_SET).actual_offset, 100000)
    let (tail, error) = await InputTestDriver.drain(input)
    XCTAssertNil(error)
    inputAssertEqual(tail, server.body.suffix(from: 100000))
    inputAssertEqual(input.seek(0, whence: KIRINO_SEEK_END).actual_offset, 150003)
    inputAssertEqual(await InputTestDriver.read(input), .end)
    inputAssertTrue(
      server.requests.contains { $0.lowercased().contains("if-range: \"fixture-v1\"") })
  }

  func testSequentialRecordingUsesOneOpenEndedRequest() async throws {
    let server = try HTTPFixtureServer(.range, size: 2 * 1024 * 1024 + 31)
    defer { server.stop() }
    let input = HTTPInput(request: HTTPRequest(url: server.url, kind: .recording))
    defer { input.cancel() }
    _ = try await input.open()
    let (bytes, error) = await InputTestDriver.drain(input)
    XCTAssertNil(error)
    XCTAssertEqual(bytes, server.body)
    XCTAssertEqual(server.requests.count, 1)
    XCTAssertTrue(server.requests[0].lowercased().contains("range: bytes=0-\r\n"))
    XCTAssertLessThanOrEqual(input.peakBufferBytes, 65536)
  }

  func testBoundedTailStartsAtOffsetWithoutOpeningHead() async throws {
    let server = try HTTPFixtureServer(.range, size: 1024 * 1024)
    defer { server.stop() }
    let input = HTTPInput(
      request: HTTPRequest(url: server.url, kind: .recording),
      startOffset: 900000, rangeEnd: 999999)
    defer { input.cancel() }
    let capabilities = try await input.open()
    XCTAssertEqual(capabilities.length, UInt64(server.body.count))
    inputAssertEqual(
      await InputTestDriver.read(input, maximum: 13),
      .bytes(server.body.subdata(in: 900000..<900013), offset: 900000))
    let (bytes, error) = await InputTestDriver.drain(input)
    XCTAssertNil(error)
    XCTAssertEqual(bytes, server.body.subdata(in: 900013..<1_000_000))
    XCTAssertEqual(server.requests.count, 1)
    XCTAssertTrue(server.requests[0].lowercased().contains("range: bytes=900000-999999\r\n"))
    await input.join()
    XCTAssertEqual(input.transportBytesReceived, 100000)
  }

  func testBoundedTailRejectsIgnoredRangeWithoutExposure() async throws {
    let server = try HTTPFixtureServer(.ignored)
    defer { server.stop() }
    let input = HTTPInput(
      request: HTTPRequest(url: server.url, kind: .recording),
      startOffset: 4096, rangeEnd: 8191)
    defer { input.cancel() }
    do {
      _ = try await input.open()
      XCTFail("ignored tail range accepted")
    } catch { inputAssertEqual(error as? InputFailure, .ioError) }
    inputAssertEqual(await InputTestDriver.read(input), .failure(.ioError))
    await input.join()
    XCTAssertEqual(server.requests.count, 1)
  }

  func testOpenEndedRecordingExposesPrefixBeforeResponseCompletes() async throws {
    let server = try HTTPFixtureServer(.rangeDelayed, size: 2 * 1024 * 1024)
    defer { server.stop() }
    let input = HTTPInput(request: HTTPRequest(url: server.url, kind: .recording))
    _ = try await input.open()
    inputAssertEqual(await InputTestDriver.read(input), .bytes(server.body.prefix(4096), offset: 0))
    XCTAssertEqual(server.requests.count, 1)
    input.cancel()
    await input.join()
    inputAssertEqual(await InputTestDriver.read(input), .failure(.cancelled))
  }

  func testRepeatedPartialResponsesDeliverTheirPrefixWithoutWaitingForEOF() async throws {
    let body = Data((0..<524288).map { UInt8($0 % 251) })
    let prefixCount = 294913
    for kind in [HTTPRequest.Kind.live, .recording] {
      for attempt in 0..<100 {
        let server = try HTTPFixtureServer(
          kind == .live ? .delayed : .rangeDelayed,
          body: body, initialBytes: prefixCount)
        let input = HTTPInput(request: .init(url: server.url, kind: kind))
        defer {
          input.cancel()
          server.stop()
        }
        _ = try await input.open()
        let timeout = Task {
          do { try await Task.sleep(for: .seconds(3)) } catch { return }
          input.cancel()
        }
        var received = Data()
        readPrefix: while received.count < prefixCount {
          switch await InputTestDriver.read(
            input, maximum: received.isEmpty ? 4096 : min(32768, prefixCount - received.count))
          {
          case .bytes(let bytes, let offset):
            XCTAssertEqual(offset, UInt64(received.count))
            received.append(bytes)
          case .control: continue
          case .end, .failure: break readPrefix
          }
        }
        timeout.cancel()
        input.cancel()
        await input.join()
        XCTAssertEqual(received, body.prefix(prefixCount), "\(kind), attempt \(attempt)")
        if received.count != prefixCount { return }
      }
    }
  }

  func testCancelJoinsWhileDelegateWaitsForFullRing() async throws {
    let server = try HTTPFixtureServer(.range, size: 2 * 1024 * 1024)
    defer { server.stop() }
    let input = HTTPInput(request: HTTPRequest(url: server.url, kind: .recording), capacity: 4096)
    _ = try await input.open()
    let deadline = ContinuousClock.now + .seconds(2)
    while input.peakBufferBytes < 4096, ContinuousClock.now < deadline { await Task.yield() }
    XCTAssertEqual(input.peakBufferBytes, 4096)
    let joined = expectation(description: "full-ring producer joined")
    input.cancel()
    Task {
      await input.join()
      joined.fulfill()
    }
    await fulfillment(of: [joined], timeout: 2)
    inputAssertEqual(await InputTestDriver.read(input), .failure(.cancelled))
    XCTAssertEqual(server.requests.count, 1)
  }

  func testRangeIgnoredStaysStreamingAndBounded() async throws {
    let server = try HTTPFixtureServer(.ignored, size: 2 * 1024 * 1024)
    defer { server.stop() }
    let input = HTTPInput(
      request: HTTPRequest(url: server.url, kind: .recording), capacity: 32768)
    defer { input.cancel() }
    let capabilities = try await input.open()
    inputAssertFalse(capabilities.seekable)
    let first = await InputTestDriver.read(input, maximum: 1)
    inputAssertEqual(first, .bytes(Data([0]), offset: 0))
    XCTAssertLessThan(input.bytesFetched, server.body.count)
    XCTAssertLessThanOrEqual(input.peakBufferBytes, 32768)
    inputAssertEqual(input.seek(1000, whence: KIRINO_SEEK_SET).status, KIRINO_UNSUPPORTED)
    inputAssertEqual(server.requests.count, 1)
  }

  func testCancelUnblocksDelayedRead() async throws {
    let server = try HTTPFixtureServer(.delayed)
    defer { server.stop() }
    let input = HTTPInput(request: HTTPRequest(url: server.url, kind: .recording))
    _ = try await input.open()
    let prefix = await InputTestDriver.read(input)
    inputAssertEqual(prefix, .bytes(server.body.prefix(4096), offset: 0))
    let reading = Task { await InputTestDriver.read(input) }
    input.cancel()
    inputAssertEqual(await reading.value, .failure(.cancelled))
  }

  func testTruncatedRecordingAndLiveEndAreIOErrors() async throws {
    for (mode, kind) in [
      (HTTPFixtureServer.Mode.truncated, HTTPRequest.Kind.recording), (.live, .live),
    ] {
      let server = try HTTPFixtureServer(mode, size: 8192)
      let input = HTTPInput(request: HTTPRequest(url: server.url, kind: kind))
      _ = try await input.open()
      var prefix = Data()
      if mode == .truncated {
        let first = await InputTestDriver.read(input)
        inputAssertEqual(first, .bytes(server.body.prefix(4096), offset: 0))
        prefix = server.body.prefix(4096)
        server.disconnect()
      }
      let (bytes, error) = await InputTestDriver.drain(input)
      inputAssertFalse((prefix + bytes).isEmpty)
      inputAssertEqual(error, .ioError)
      input.cancel()
      server.stop()
    }
  }

  func testOverlongRangeExposesOnlyValidatedPrefixThenFails() async throws {
    let server = try HTTPFixtureServer(.overlongRange, size: 8192)
    defer { server.stop() }
    let input = HTTPInput(request: HTTPRequest(url: server.url, kind: .recording))
    defer { input.cancel() }
    _ = try await input.open()
    let (bytes, error) = await InputTestDriver.drain(input)
    XCTAssertEqual(bytes, server.body)
    inputAssertEqual(error, .ioError)
    await input.join()
  }

  func testInvalidRangesAndHeadersFailBeforeExposure() async throws {
    for mode in [HTTPFixtureServer.Mode.wrongRange, .unsatisfied] {
      let server = try HTTPFixtureServer(mode)
      let input = HTTPInput(request: HTTPRequest(url: server.url, kind: .recording))
      do {
        _ = try await input.open()
        XCTFail("invalid range accepted")
      } catch  where mode == .unsatisfied {
        XCTAssertEqual((error as? HTTPOpenFailure)?.platformError, .httpStatus(code: 416))
      } catch { inputAssertEqual(error as? InputFailure, .ioError) }
      input.cancel()
      server.stop()
    }
    let server = try HTTPFixtureServer(.range)
    defer { server.stop() }
    for headers in [["Range": "bytes=0-1"], ["X-Test": "a\r\nb"], ["A": "a", "a": "b"]] {
      let input = HTTPInput(
        request: HTTPRequest(url: server.url, kind: .recording, headers: { headers }))
      do {
        _ = try await input.open()
        XCTFail("invalid headers accepted")
      } catch { inputAssertEqual(error as? InputFailure, .invalidRequest) }
      input.cancel()
    }
    inputAssertTrue(server.requests.isEmpty)
  }

  func testHeaderProviderFailureAndOpenCancellation() async throws {
    let server = try HTTPFixtureServer(.range)
    defer { server.stop() }
    let bad = HTTPInput(
      request: HTTPRequest(
        url: server.url, kind: .recording, headers: { throw InputFailure.ioError }))
    do {
      _ = try await bad.open()
      XCTFail("provider failure ignored")
    } catch { inputAssertEqual(error as? InputFailure, .ioError) }
    bad.cancel()
    let entered = expectation(description: "header provider entered")
    let release = HeaderGate()
    let input = HTTPInput(
      request: HTTPRequest(
        url: server.url, kind: .recording,
        headers: {
          entered.fulfill()
          await release.wait()
          return [:]
        }))
    let opening = Task { try await input.open() }
    await fulfillment(of: [entered], timeout: 2)
    input.cancel()
    do {
      _ = try await opening.value
      XCTFail("cancelled open succeeded")
    } catch { inputAssertEqual(error as? InputFailure, .cancelled) }
    await release.signal()
    inputAssertTrue(server.requests.isEmpty)
  }

  func testCancelWhileWaitingForHTTPResponse() async throws {
    let server = try HTTPFixtureServer(.headersOnly)
    defer { server.stop() }
    let requested = expectation(description: "HTTP request received")
    server.onRequest = { requested.fulfill() }
    let input = HTTPInput(request: HTTPRequest(url: server.url, kind: .recording))
    let opening = Task { try await input.open() }
    await fulfillment(of: [requested], timeout: 3)
    input.cancel()
    do {
      _ = try await opening.value
      XCTFail("open ignored cancellation")
    } catch { inputAssertEqual(error as? InputFailure, .cancelled) }
  }

  func testFixtureForgetsConnectionClosedBeforeRequest() async throws {
    let server = try HTTPFixtureServer(.persistent, body: Data())
    defer { server.stop() }
    let port = try XCTUnwrap(NWEndpoint.Port(rawValue: server.port))
    let peer = NWConnection(host: "127.0.0.1", port: port, using: .tcp)
    peer.start(queue: DispatchQueue(label: "kirino.test.silent-peer"))
    try await waitForConnections(1, on: server)
    XCTAssertEqual(server.activeConnections, 1)
    peer.cancel()
    try await waitForConnections(0, on: server)
    XCTAssertEqual(server.activeConnections, 0)
    XCTAssertTrue(server.requests.isEmpty)
  }

  private func waitForConnections(_ count: Int, on server: HTTPFixtureServer) async throws {
    let deadline = ContinuousClock.now + .seconds(3)
    while server.activeConnections != count && ContinuousClock.now < deadline {
      try await Task.sleep(for: .milliseconds(2))
    }
  }

  func testCancellationRacingRequestCreationLeavesNoConnection() async throws {
    let server = try HTTPFixtureServer(.persistent, body: Data(repeating: 0, count: 8192))
    defer { server.stop() }
    for _ in 0..<64 {
      let release = HeaderGate()
      let entered = expectation(description: "headers entered")
      let input = HTTPInput(
        request: HTTPRequest(
          url: server.url, kind: .live,
          headers: {
            entered.fulfill()
            await release.wait()
            return [:]
          }))
      let opening = Task { try await input.open() }
      await fulfillment(of: [entered], timeout: 2)
      let cancel = Task.detached {
        await release.signal()
        await Task.yield()
        input.cancel()
      }
      _ = try? await opening.value
      await cancel.value
      inputAssertEqual(await InputTestDriver.read(input), .failure(.cancelled))
    }
    let deadline = ContinuousClock.now + .seconds(3)
    while server.activeConnections > 0 && ContinuousClock.now < deadline {
      try await Task.sleep(for: .milliseconds(2))
    }
    XCTAssertEqual(server.activeConnections, 0)
  }

  func testFiniteStreamingEOFIncludingEmptyRecording() async throws {
    for size in [0, 31] {
      let server = try HTTPFixtureServer(.ignored, size: size)
      let input = HTTPInput(request: HTTPRequest(url: server.url, kind: .recording))
      inputAssertEqual(
        try await input.open(),
        InputCapabilities(finite: true, seekable: false, length: UInt64(size))
      )
      let (bytes, error) = await InputTestDriver.drain(input)
      inputAssertEqual(bytes, server.body)
      XCTAssertNil(error)
      input.cancel()
      server.stop()
    }
  }

  func testRepresentationChangeRejectedAndHeadersRefreshPerRequest() async throws {
    let server = try HTTPFixtureServer(.changed, size: 100000)
    defer { server.stop() }
    let counter = HeaderCounter()
    let input = HTTPInput(
      request: HTTPRequest(
        url: server.url, kind: .recording,
        headers: {
          ["X-Fixture-Token": String(await counter.next())]
        }))
    defer { input.cancel() }
    _ = try await input.open()
    inputAssertEqual(
      await InputTestDriver.read(input, maximum: 13), .bytes(server.body.prefix(13), offset: 0))
    inputAssertEqual(input.seek(65536, whence: KIRINO_SEEK_SET).actual_offset, 65536)
    let (bytes, error) = await InputTestDriver.drain(input)
    inputAssertTrue(bytes.isEmpty)
    inputAssertEqual(error, .sourceChanged)
    inputAssertEqual(server.requests.count, 2)
    inputAssertTrue(server.requests[0].lowercased().contains("x-fixture-token: 1"))
    inputAssertTrue(server.requests[1].lowercased().contains("x-fixture-token: 2"))
  }

  func testLastNativeSourceReleaseReleasesHTTPFacade() async throws {
    let server = try HTTPFixtureServer(.ignored)
    defer { server.stop() }
    var input: HTTPInput? = HTTPInput(request: HTTPRequest(url: server.url, kind: .recording))
    weak var owner = input
    _ = try await input!.open()
    var native: NativeInput? = try NativeInput(input!)
    input = nil
    XCTAssertNotNil(owner)
    native = nil
    XCTAssertNil(owner)
    owner = nil
    XCTAssertNil(native)
  }

  func testCrossOriginRedirectDropsApplicationHeaders() async throws {
    let target = try HTTPFixtureServer(.range, size: 31)
    let redirect = try HTTPFixtureServer(.redirect, size: 0, redirect: target.url)
    defer {
      target.stop()
      redirect.stop()
    }
    let input = HTTPInput(
      request: HTTPRequest(
        url: redirect.url, kind: .recording,
        headers: {
          ["X-Fixture-Token": "fixture-secret"]
        }))
    defer { input.cancel() }
    _ = try await input.open()
    let (bytes, error) = await InputTestDriver.drain(input)
    inputAssertEqual(bytes, target.body)
    XCTAssertNil(error)
    inputAssertEqual(redirect.requests.count, 1)
    inputAssertEqual(target.requests.count, 1)
    inputAssertTrue(
      redirect.requests[0].lowercased().contains("x-fixture-token: fixture-secret"))
    inputAssertFalse(target.requests[0].lowercased().contains("x-fixture-token:"))
    inputAssertTrue(target.requests[0].lowercased().contains("range: bytes=0-"))
  }
}

private actor HeaderGate {
  private var continuation: CheckedContinuation<Void, Never>?
  private var signalled = false
  func wait() async { if !signalled { await withCheckedContinuation { continuation = $0 } } }
  func signal() {
    signalled = true
    continuation?.resume()
    continuation = nil
  }
}

private actor HeaderCounter {
  private var count = 0
  func next() -> Int {
    count += 1
    return count
  }
}
