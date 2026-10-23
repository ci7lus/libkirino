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
  #endif
}
