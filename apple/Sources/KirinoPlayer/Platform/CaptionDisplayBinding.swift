// SPDX-License-Identifier: MPL-2.0

import CoreGraphics
import Foundation

#if os(macOS)
  import AppKit
  private typealias CaptionHostView = NSView
#else
  import UIKit
  private typealias CaptionHostView = UIView
#endif

final class CaptionDisplayRegistration: @unchecked Sendable {
  private let lock = NSLock()
  private var serial: UInt64 = 0
  private var token: UInt64?
  private var sequence: UInt64 = 0
  private var revision: UInt64 = 0
  private var geometry: CaptionDisplayGeometry?
  private var dynamicRange = DisplayDynamicRange.unknown
  var snapshot:
    (revision: UInt64, geometry: CaptionDisplayGeometry?, dynamicRange: DisplayDynamicRange)
  {
    lock.withLock { (revision, geometry, dynamicRange) }
  }
  func reserve() -> UInt64 {
    lock.withLock {
      serial &+= 1
      token = serial
      sequence = 0
      geometry = nil
      dynamicRange = .unknown
      revision &+= 1
      return serial
    }
  }
  @discardableResult func revoke(_ value: UInt64) -> Bool {
    lock.withLock {
      guard token == value else { return false }
      token = nil
      geometry = nil
      dynamicRange = .unknown
      revision &+= 1
      return true
    }
  }
  @discardableResult func publish(
    token value: UInt64, sequence next: UInt64, geometry valueGeometry: CaptionDisplayGeometry?,
    dynamicRange valueRange: DisplayDynamicRange = .unknown
  ) -> Bool {
    lock.withLock {
      guard token == value, next > sequence else { return false }
      sequence = next
      geometry = valueGeometry
      dynamicRange = valueRange
      revision &+= 1
      return true
    }
  }
}
private final class CaptionDisplayLease: @unchecked Sendable {
  let registration: CaptionDisplayRegistration
  let token: UInt64
  init(_ registration: CaptionDisplayRegistration) {
    self.registration = registration
    token = registration.reserve()
  }
  func revoke() { registration.revoke(token) }
  deinit { revoke() }
}

@MainActor public final class CaptionDisplayBinding {
  private weak var session: PlaybackSession?
  private weak var host: CaptionHostView?
  private var tracker: CaptionTrackingView?
  private var lease: CaptionDisplayLease?
  private var sequence: UInt64 = 0
  private var scheduled = false
  #if os(macOS)
    private weak var geometryWindow: NSWindow?
    private var committedGeometry: CaptionDisplayGeometry?

    public convenience init(session: PlaybackSession, view: NSView) {
      self.init(session: session, host: view)
    }
    public func attach(to view: NSView) { connect(to: view) }
  #else
    public convenience init(session: PlaybackSession, view: UIView) {
      self.init(session: session, host: view)
    }
    public func attach(to view: UIView) { connect(to: view) }
  #endif
  private init(session: PlaybackSession, host: CaptionHostView) {
    self.session = session
    connect(to: host)
  }
  public func detach() {
    lease?.revoke()
    lease = nil
    tracker?.removeFromSuperview()
    tracker = nil
    host = nil
    #if os(macOS)
      geometryWindow = nil
      committedGeometry = nil
    #endif
    notifySession()
  }
  private func connect(to view: CaptionHostView) {
    detach()
    guard let session else { return }
    host = view
    lease = CaptionDisplayLease(session.captionDisplayRegistration)
    sequence = 0
    let tracking = CaptionTrackingView(frame: view.bounds)
    tracking.changed = { [weak self] in self?.report() }
    tracker = tracking
    view.addSubview(tracking)
    #if os(macOS)
      tracking.autoresizingMask = [.width, .height]
    #else
      tracking.autoresizingMask = [.flexibleWidth, .flexibleHeight]
    #endif
    report()
  }
  private func report() {
    guard let host, let lease else { return }
    let geometry: CaptionDisplayGeometry?
    let dynamicRange: DisplayDynamicRange
    #if os(macOS)
      let window = host.window
      if window !== geometryWindow {
        geometryWindow = window
        committedGeometry = nil
      }
      let isLiveResizing = tracker?.isLiveResizing == true
      if !isLiveResizing {
        committedGeometry = window.map {
          CaptionDisplayGeometry(
            pointSize: host.bounds.size, backingScale: $0.backingScaleFactor)
        }
      }
      geometry = committedGeometry
      dynamicRange =
        window?.screen.map {
          DisplayDynamicRange(
            potentialHeadroom: $0.maximumPotentialExtendedDynamicRangeColorComponentValue)
        } ?? .unknown
      if isLiveResizing {
        let published = lease.registration.snapshot
        guard geometry != published.geometry || dynamicRange != published.dynamicRange else {
          return
        }
      }
    #else
      geometry = host.window.map { _ in
        CaptionDisplayGeometry(
          pointSize: host.bounds.size, backingScale: host.traitCollection.displayScale)
      }
      dynamicRange =
        host.window?.windowScene.map {
          DisplayDynamicRange(potentialHeadroom: $0.screen.potentialEDRHeadroom)
        } ?? .unknown
    #endif
    sequence &+= 1
    guard
      lease.registration.publish(
        token: lease.token, sequence: sequence, geometry: geometry,
        dynamicRange: dynamicRange)
    else { return }
    notifySession()
  }
  private func notifySession() {
    guard !scheduled else { return }
    scheduled = true
    Task { @MainActor [weak self] in
      guard let self else { return }
      defer { self.scheduled = false }
      while let session = self.session {
        let revision = session.captionDisplayRegistration.snapshot.revision
        await session.synchronizeCaptionDisplay()
        if session.captionDisplayRegistration.snapshot.revision == revision { break }
      }
    }
  }
  deinit {
    lease?.revoke()
    let tracking = tracker
    let target = session
    Task { @MainActor [weak target] in
      tracking?.changed = nil
      tracking?.removeFromSuperview()
      await target?.synchronizeCaptionDisplay()
    }
  }
}

#if os(macOS)
  @MainActor private final class CaptionTrackingView: NSView {
    var changed: (() -> Void)?
    private(set) var isLiveResizing = false
    private var screenObservers: [NSObjectProtocol] = []
    private var windowObservers: [NSObjectProtocol] = []
    override init(frame: NSRect) {
      super.init(frame: frame)
      screenObservers.append(
        NotificationCenter.default.addObserver(
          forName: NSApplication.didChangeScreenParametersNotification, object: nil,
          queue: .main
        ) { [weak self] _ in MainActor.assumeIsolated { self?.changed?() } })
    }
    required init?(coder: NSCoder) { nil }
    isolated deinit {
      for observer in screenObservers + windowObservers {
        NotificationCenter.default.removeObserver(observer)
      }
    }
    override func hitTest(_ point: NSPoint) -> NSView? { nil }
    override func isAccessibilityElement() -> Bool { false }
    override func layout() {
      super.layout()
      changed?()
    }
    override func setFrameSize(_ newSize: NSSize) {
      super.setFrameSize(newSize)
      changed?()
    }
    override func viewDidMoveToWindow() {
      super.viewDidMoveToWindow()
      let center = NotificationCenter.default
      for observer in windowObservers { center.removeObserver(observer) }
      windowObservers.removeAll()
      isLiveResizing = window?.inLiveResize ?? false
      if let window {
        windowObservers = [
          center.addObserver(
            forName: NSWindow.didChangeScreenNotification, object: window, queue: .main
          ) { [weak self] _ in MainActor.assumeIsolated { self?.changed?() } },
          center.addObserver(
            forName: NSWindow.willStartLiveResizeNotification, object: window, queue: .main
          ) { [weak self] _ in MainActor.assumeIsolated { self?.isLiveResizing = true } },
          center.addObserver(
            forName: NSWindow.didEndLiveResizeNotification, object: window, queue: .main
          ) { [weak self] _ in
            MainActor.assumeIsolated {
              self?.isLiveResizing = false
              self?.changed?()
            }
          },
        ]
      }
      changed?()
    }
    override func viewDidChangeBackingProperties() {
      super.viewDidChangeBackingProperties()
      changed?()
    }
  }
#else
  @MainActor private final class CaptionTrackingView: UIView {
    var changed: (() -> Void)?
    private var screenObservers: [NSObjectProtocol] = []
    override init(frame: CGRect) {
      super.init(frame: frame)
      isUserInteractionEnabled = false
      isAccessibilityElement = false
      for name in [
        UIScreen.didConnectNotification, UIScreen.didDisconnectNotification,
        UIScreen.modeDidChangeNotification,
      ] {
        screenObservers.append(
          NotificationCenter.default.addObserver(forName: name, object: nil, queue: .main) {
            [weak self] _ in MainActor.assumeIsolated { self?.changed?() }
          })
      }
      registerForTraitChanges([UITraitDisplayScale.self]) {
        (view: CaptionTrackingView, _: UITraitCollection) in view.changed?()
      }
    }
    required init?(coder: NSCoder) { nil }
    isolated deinit {
      for observer in screenObservers { NotificationCenter.default.removeObserver(observer) }
    }
    override func layoutSubviews() {
      super.layoutSubviews()
      changed?()
    }
    override func didMoveToWindow() {
      super.didMoveToWindow()
      changed?()
    }
  }
#endif
