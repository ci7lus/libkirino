// SPDX-License-Identifier: MPL-2.0
import CoreGraphics
import XCTest

@testable import KirinoPlayer

#if os(macOS)
  import AppKit
  private typealias CaptionTestView = NSView
#else
  import UIKit
  private typealias CaptionTestView = UIView
#endif

@MainActor final class CaptionDisplayBindingTests: XCTestCase {
  func testRegistrationReservationRevokesTasksBeforeActorArrival() async {
    let session = await PlaybackSession()
    let registration = session.captionDisplayRegistration
    let old = registration.reserve()
    let next = registration.reserve()
    await session.updateCaptionDisplay(
      token: old, sequence: 100,
      geometry: .init(pointSize: .init(width: 12, height: 12), backingScale: 1))
    inputAssertEqual(await session.captionDisplayGeometry, nil)
    await session.updateCaptionDisplay(
      token: next, sequence: 2,
      geometry: .init(pointSize: .init(width: 30, height: 20), backingScale: 2))
    registration.revoke(old)
    await session.updateCaptionDisplay(
      token: next, sequence: 1,
      geometry: .init(pointSize: .init(width: 1, height: 1), backingScale: 1))
    inputAssertEqual(
      await session.captionDisplayGeometry?.pointSize, CGSize(width: 30, height: 20))
    registration.revoke(next)
    await session.synchronizeCaptionDisplay()
    inputAssertEqual(await session.captionDisplayGeometry, nil)
  }
  func testViewDetachReplacementAndWeakLifetimes() async {
    let session = await PlaybackSession()
    #if os(macOS)
      var host: NSView?
      let next = NSView(frame: CGRect(x: 0, y: 0, width: 640, height: 360))
    #else
      var host: UIView?
      let next = UIView(frame: CGRect(x: 0, y: 0, width: 640, height: 360))
    #endif
    weak var weakHost: CaptionTestView?
    var binding: CaptionDisplayBinding?
    autoreleasepool {
      host = CaptionTestView(frame: CGRect(x: 0, y: 0, width: 320, height: 180))
      weakHost = host
      binding = CaptionDisplayBinding(session: session, view: host!)
      XCTAssertEqual(host?.subviews.count, 1)
      XCTAssertFalse(host!.subviews[0].isHidden)
      binding?.attach(to: next)
      XCTAssertTrue(host!.subviews.isEmpty)
      host = nil
    }
    XCTAssertNil(weakHost)
    XCTAssertEqual(next.subviews.count, 1)
    binding?.detach()
    XCTAssertTrue(next.subviews.isEmpty)
    binding?.attach(to: next)
    binding = nil
    for _ in 0..<10 { await Task.yield() }
    XCTAssertTrue(next.subviews.isEmpty)
    inputAssertEqual(await session.captionDisplayGeometry, nil)
  }
  #if os(macOS)
    func testTrackingViewFollowsLayoutAndWindowWithoutTakingOverHost() async {
      let session = await PlaybackSession()
      let window = NSWindow(
        contentRect: CGRect(x: 0, y: 0, width: 320, height: 180), styleMask: [.borderless],
        backing: .buffered, defer: false)
      let host = NSView(frame: window.contentView!.bounds)
      window.contentView!.addSubview(host)
      let binding = CaptionDisplayBinding(session: session, view: host)
      host.layoutSubtreeIfNeeded()
      for _ in 0..<20 { await Task.yield() }
      inputAssertEqual(await session.captionDisplayGeometry?.pointSize, host.bounds.size)
      host.frame.size = CGSize(width: 640, height: 400)
      host.layoutSubtreeIfNeeded()
      for _ in 0..<20 { await Task.yield() }
      inputAssertEqual(await session.captionDisplayGeometry?.pointSize, host.bounds.size)
      host.removeFromSuperview()
      for _ in 0..<20 { await Task.yield() }
      inputAssertEqual(await session.captionDisplayGeometry, nil)
      binding.detach()
    }
    func testLiveResizePublishesOnlyTheFinalGeometry() async {
      let session = await OutputActor.run {
        PlaybackSession(
          output: AppleOutput(backend: FakeOutput()), workerFactory: { MediaWorker() })
      }
      let window = NSWindow(
        contentRect: CGRect(x: 0, y: 0, width: 320, height: 180), styleMask: [.borderless],
        backing: .buffered, defer: false)
      let otherWindow = NSWindow(
        contentRect: .zero, styleMask: [.borderless], backing: .buffered, defer: false)
      let host = NSView(frame: window.contentView!.bounds)
      window.contentView!.addSubview(host)
      let binding = CaptionDisplayBinding(session: session, view: host)
      defer { binding.detach() }
      host.layoutSubtreeIfNeeded()
      await session.synchronizeCaptionDisplay()
      let initial = CaptionDisplayGeometry(
        pointSize: CGSize(width: 320, height: 180), backingScale: window.backingScaleFactor)
      inputAssertEqual(await session.captionDisplayGeometry, initial)
      let revision = session.captionDisplayRegistration.snapshot.revision

      let notifications = NotificationCenter.default
      notifications.post(name: NSWindow.willStartLiveResizeNotification, object: window)
      for size in [CGSize(width: 400, height: 240), CGSize(width: 520, height: 300)] {
        host.setFrameSize(size)
        host.layoutSubtreeIfNeeded()
        await session.synchronizeCaptionDisplay()
        inputAssertEqual(await session.captionDisplayGeometry, initial)
      }
      notifications.post(name: NSWindow.didEndLiveResizeNotification, object: otherWindow)
      await session.synchronizeCaptionDisplay()
      inputAssertEqual(await session.captionDisplayGeometry, initial)
      XCTAssertEqual(session.captionDisplayRegistration.snapshot.revision, revision)

      notifications.post(name: NSWindow.didEndLiveResizeNotification, object: window)
      await session.synchronizeCaptionDisplay()
      inputAssertEqual(
        await session.captionDisplayGeometry,
        CaptionDisplayGeometry(
          pointSize: CGSize(width: 520, height: 300),
          backingScale: window.backingScaleFactor))
      XCTAssertEqual(session.captionDisplayRegistration.snapshot.revision, revision + 1)
    }

    func testJoiningALiveResizeWaitsForTheFinalGeometry() async {
      let session = await OutputActor.run {
        PlaybackSession(
          output: AppleOutput(backend: FakeOutput()), workerFactory: { MediaWorker() })
      }
      let window = ResizingTestWindow(
        contentRect: CGRect(x: 0, y: 0, width: 320, height: 180), styleMask: [.borderless],
        backing: .buffered, defer: false)
      window.resizing = true
      let host = NSView(frame: window.contentView!.bounds)
      window.contentView!.addSubview(host)
      let binding = CaptionDisplayBinding(session: session, view: host)
      defer { binding.detach() }
      host.layoutSubtreeIfNeeded()
      await session.synchronizeCaptionDisplay()
      inputAssertEqual(await session.captionDisplayGeometry, nil)

      host.setFrameSize(CGSize(width: 400, height: 240))
      host.layoutSubtreeIfNeeded()
      window.resizing = false
      NotificationCenter.default.post(
        name: NSWindow.didEndLiveResizeNotification, object: window)
      await session.synchronizeCaptionDisplay()
      inputAssertEqual(
        await session.captionDisplayGeometry?.pointSize, CGSize(width: 400, height: 240))
    }

    private final class ResizingTestWindow: NSWindow {
      var resizing = false
      override var inLiveResize: Bool { resizing }
    }

    func testScreenNotificationsJudgeTheScreenAgain() async throws {
      let session = await PlaybackSession()
      let window = NSWindow(
        contentRect: CGRect(x: 0, y: 0, width: 320, height: 180), styleMask: [.borderless],
        backing: .buffered, defer: false)
      let host = NSView(frame: window.contentView!.bounds)
      window.contentView!.addSubview(host)
      let binding = CaptionDisplayBinding(session: session, view: host)
      defer { binding.detach() }
      for (name, object) in [
        (NSWindow.didChangeScreenNotification, window as AnyObject?),
        (NSApplication.didChangeScreenParametersNotification, nil),
      ] {
        for _ in 0..<20 { await Task.yield() }
        let before = session.captionDisplayRegistration.snapshot.revision
        NotificationCenter.default.post(name: name, object: object)
        for _ in 0..<20 { await Task.yield() }
        XCTAssertGreaterThan(
          session.captionDisplayRegistration.snapshot.revision, before, "\(name.rawValue)")
      }
    }
    /// Needs an HDR-capable and an SDR screen for the move; with one kind only, the
    /// initial judgment is checked and the move is not performed.
    func testBindingJudgesTheWindowScreenAndFollowsAMoveBetweenScreens() async throws {
      let session = await PlaybackSession()
      await session.setSDRDisplayMapping(.fixedCurve)
      func expected(_ screen: NSScreen?) -> SDRDisplayMappingState {
        guard let screen else { return .inactive }
        return screen.maximumPotentialExtendedDynamicRangeColorComponentValue > 1
          ? .inactive : .active
      }
      func settled(_ state: SDRDisplayMappingState) async -> Bool {
        for _ in 0..<100 {
          if await session.sdrDisplayMappingState == state { return true }
          try? await Task.sleep(for: .milliseconds(20))
        }
        return false
      }
      let first = try XCTUnwrap(NSScreen.screens.first)
      let window = NSWindow(
        contentRect: CGRect(origin: first.frame.origin, size: CGSize(width: 320, height: 180)),
        styleMask: [.borderless], backing: .buffered, defer: false)
      window.orderFrontRegardless()
      defer { window.orderOut(nil) }
      let host = NSView(frame: window.contentView!.bounds)
      window.contentView!.addSubview(host)
      let binding = CaptionDisplayBinding(session: session, view: host)
      defer { binding.detach() }
      let start = try XCTUnwrap(window.screen)
      let initial = await settled(expected(start))
      XCTAssertTrue(initial, "judged by the window's screen")
      let startHDR = start.maximumPotentialExtendedDynamicRangeColorComponentValue > 1
      guard
        let other = NSScreen.screens.first(where: {
          ($0.maximumPotentialExtendedDynamicRangeColorComponentValue > 1) != startHDR
        })
      else {
        throw XCTSkip("one kind of screen only; the move was not performed")
      }
      window.setFrameOrigin(CGPoint(x: other.frame.midX, y: other.frame.midY))
      XCTAssertEqual(window.screen, other)
      let moved = await settled(expected(other))
      XCTAssertTrue(moved, "a move to the other kind of screen is followed")
    }
  #endif
}
