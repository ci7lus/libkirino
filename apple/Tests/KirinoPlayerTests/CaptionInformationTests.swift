// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

private final class CaptionApplicationGate: @unchecked Sendable {
  let entered = DispatchSemaphore(value: 0)
  let release = DispatchSemaphore(value: 0)
  func waitForEntry() -> DispatchTimeoutResult { entered.wait(timeout: .now() + 1) }
  func hold() {
    entered.signal()
    _ = release.wait(timeout: .now() + 2)
  }
}
final class CaptionInformationTests: XCTestCase, @unchecked Sendable {
  private func wait(_ condition: @Sendable () -> Bool) async {
    let deadline = ContinuousClock.now + .seconds(2)
    while !condition() && ContinuousClock.now < deadline { await Task.yield() }
    XCTAssertTrue(condition())
  }
  static func result(
    plane: CaptionPlane = .caption, state: CaptionDisplayState = .available,
    scope: CaptionScope = CaptionScope(generation: 1, revision: 1),
    width: Int32 = 960, height: Int32 = 540
  ) async throws -> CaptionRenderResult {
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline("p5-two-planes")
    let component = try XCTUnwrap(
      CaptionSettings().selectedComponent(in: catalog.tracks, plane: plane))
    let time = PlaybackTime(value: 3000, timescale: 1000)
    let doc = try XCTUnwrap(
      timeline.select(
        component: component, plane: plane, at: time, settings: CaptionSettings(),
        revision: 1))
    var request = KirinoCaptionRenderRequest()
    request.width = width
    request.height = height
    let image = try await doc.render(request: request, fonts: .init())
    return CaptionRenderResult(
      key: CaptionRequestKey(
        source: catalog.sourceID, observation: catalog.observation, scope: scope, epoch: 0,
        component: component, plane: plane, output: .normal, selectionRevision: 1,
        renderRevision: 1, fontRevision: 0, documentSerial: doc.serial,
        visible: state != .hidden), document: doc, image: state == .available ? image : nil,
      position: time, state: state, failure: state == .failed ? .limit : nil)
  }
  func testDRCSCanHaveImageWithIncompleteText() async throws {
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline("p5-drcs")
    let component = try XCTUnwrap(
      CaptionSettings().selectedComponent(in: catalog.tracks, plane: .caption))
    let doc = try XCTUnwrap(
      timeline.select(
        component: component, plane: .caption,
        at: PlaybackTime(value: 3000, timescale: 1000), settings: CaptionSettings(),
        revision: 1))
    XCTAssertFalse(doc.textComplete)
    var request = KirinoCaptionRenderRequest()
    request.width = 960
    request.height = 540
    let image = try await doc.render(request: request, fonts: .init())
    XCTAssertFalse(image.regions.isEmpty)
    XCTAssertFalse(doc.end.valid)
  }
  func testDataChangesOnlyWithAppliedImage() async throws {
    let result = try await Self.result()
    let gate = CaptionApplicationGate()
    let overlay = CaptionOverlay()
    let mailbox = CaptionPresentationMailbox { command in
      if case .planes = command { gate.hold() }
      command.apply(to: overlay)
    }
    mailbox.update(result.key.scope)
    await wait { mailbox.appliedCaption != nil }
    let before = try XCTUnwrap(mailbox.appliedCaption)
    mailbox.presentPlanes([result], at: result.position, scope: result.key.scope, identity: nil)
    let entered = await Task.detached { gate.waitForEntry() }.value
    XCTAssertEqual(entered, .success)
    XCTAssertEqual(mailbox.appliedCaption?.sequence, before.sequence)
    gate.release.signal()
    await wait { mailbox.appliedCaption?.caption.state == .available }
    let after = try XCTUnwrap(mailbox.appliedCaption)
    XCTAssertGreaterThan(after.sequence, before.sequence)
    XCTAssertEqual(after.caption.text, result.document?.text)
    XCTAssertTrue(after.caption.image === result.image)
    XCTAssertEqual(after.output, .normal)
  }
  func testHiddenAbsentPendingAndFailureAreDistinct() async throws {
    let overlay = CaptionOverlay()
    let mailbox = CaptionPresentationMailbox { $0.apply(to: overlay) }
    let result = try await Self.result()
    mailbox.update(result.key.scope)
    for state in [CaptionDisplayState.hidden, .absent, .pending, .failed] {
      let next = try await Self.result(state: state)
      mailbox.presentPlanes([next], at: next.position, scope: result.key.scope, identity: nil)
      await wait { mailbox.appliedCaption?.caption.state == state }
      XCTAssertNil(mailbox.appliedCaption?.caption.image)
      if state == .failed { XCTAssertEqual(mailbox.appliedCaption?.caption.failure, .limit) }
    }
  }
  @MainActor func testMixedAspectSuperimposeCompletionMatchesAppliedComposite() async throws {
    let older = CaptionScope(generation: 1, revision: 1)
    let latest = CaptionScope(generation: 1, revision: 2)
    let caption = try await Self.result(scope: older)
    let superimpose = try await Self.result(
      plane: .superimpose, scope: latest, width: 640, height: 480)
    let overlay = CaptionOverlay()
    let mailbox = CaptionPresentationMailbox { $0.apply(to: overlay) }
    mailbox.update(latest)
    await wait { mailbox.appliedCaption != nil }
    mailbox.presentPlanes(
      [caption, superimpose], at: superimpose.position, scope: latest, identity: nil)
    await wait { mailbox.appliedCaption?.superimpose.state == .available }
    let applied = try XCTUnwrap(mailbox.appliedCaption?.image)
    let actual = try XCTUnwrap(overlay.image)
    XCTAssertEqual(applied.size, CGSize(width: 640, height: 480))
    XCTAssertEqual(actual.size, applied.size)
    XCTAssertEqual(actual.regions.map(\.rect), applied.regions.map(\.rect))
  }
  func testImageJobCannotPublishCurrentCaption() async throws {
    let overlay = CaptionOverlay()
    let mailbox = CaptionPresentationMailbox { $0.apply(to: overlay) }
    let result = try await Self.result()
    mailbox.update(result.key.scope)
    await wait { mailbox.appliedCaption != nil }
    let sequence = mailbox.appliedCaption?.sequence
    _ = try await Self.result()
    XCTAssertEqual(mailbox.appliedCaption?.sequence, sequence)
    XCTAssertEqual(mailbox.appliedCaption?.superimpose.state, .unobserved)
  }
}

extension CaptionInformationTests {
  func testChangeImmediatelyBeforeApplyRejectsImageAndText() async throws {
    let result = try await Self.result()
    let gate = CaptionApplicationGate()
    let overlay = CaptionOverlay()
    let observed = AppliedImageProbe()
    let mailbox = CaptionPresentationMailbox { command in
      if case .planes = command {
        gate.hold()
        command.apply(to: overlay)
        observed.record(overlay.image != nil)
      } else {
        command.apply(to: overlay)
      }
    }
    mailbox.update(result.key.scope)
    await wait { mailbox.appliedCaption != nil }
    mailbox.presentPlanes([result], at: result.position, scope: result.key.scope, identity: nil)
    let entered = await Task.detached { gate.waitForEntry() }.value
    XCTAssertEqual(entered, .success)
    let replacement = CaptionScope(generation: 1, revision: 2)
    mailbox.update(replacement)
    gate.release.signal()
    await wait { mailbox.appliedCaption?.scope == replacement }
    XCTAssertEqual(observed.last, false)
    XCTAssertNil(mailbox.appliedCaption?.caption.text)
  }
  func testPiPRequiresMatchingObservedIdentityAndKeepsItsOwnReceipt() async throws {
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline("p5-two-planes")
    let recorder = CaptionResultRecorderForInformation()
    let coordinator = CaptionCoordinator(
      initialGeometry: .ready(CaptionTarget(pixelWidth: 960, pixelHeight: 540)),
      apply: { await recorder.append($0) })
    let scope = CaptionScope(generation: 4, revision: 1)
    let time = PlaybackTime(value: 3000, timescale: 1000, epoch: 8)
    await coordinator.request(
      timeline: timeline, catalog: catalog, at: time, scope: scope, output: .pictureInPicture)
    let deadline = ContinuousClock.now + .seconds(2)
    while await recorder.results.count < 2 && ContinuousClock.now < deadline {
      await Task.yield()
    }
    let recorded = await recorder.results
    let result = try XCTUnwrap(recorded.first { $0.key.plane == .caption })
    let identity = PresentationIdentity(
      scope: PresentationScope(sourceID: catalog.sourceID, generation: 4, epoch: 8),
      nativeEpoch: try XCTUnwrap(result.document).nativeEpoch,
      sampleID: VideoSampleIdentity(serial: 1, decodedFrameSerial: 1, outputIndex: 0),
      trackID: try XCTUnwrap(result.key.component), pts: time, duration: .invalid)
    let initial = await coordinator.information(output: .pictureInPicture, scope: scope)
    XCTAssertEqual(initial.sequence, 0)
    inputAssertTrue(
      await coordinator.confirmApplied(recorded, identity: identity))
    let pip = await coordinator.information(output: .pictureInPicture, scope: scope)
    XCTAssertEqual(pip.caption.state, .available)
    XCTAssertEqual(pip.identity, identity)
    let normal = await coordinator.information(output: .normal, scope: scope)
    XCTAssertEqual(normal.sequence, 0)
    let foreign = PresentationIdentity(
      scope: PresentationScope(
        sourceID: PlaybackSourceID(value: catalog.sourceID.value + 1), generation: 4,
        epoch: 8), nativeEpoch: identity.nativeEpoch, sampleID: nil,
      trackID: identity.trackID,
      pts: time,
      duration: .invalid)
    inputAssertFalse(
      await coordinator.confirmApplied(recorded, identity: foreign))
    inputAssertEqual(
      await coordinator.information(output: .pictureInPicture, scope: scope).sequence,
      pip.sequence)
  }
}
private final class AppliedImageProbe: @unchecked Sendable {
  private let lock = NSLock()
  private var value: Bool?
  var last: Bool? { lock.withLock { value } }
  func record(_ value: Bool) { lock.withLock { self.value = value } }
}
private actor CaptionResultRecorderForInformation {
  var results: [CaptionRenderResult] = []
  func append(_ result: CaptionRenderResult) { results.append(result) }
}
