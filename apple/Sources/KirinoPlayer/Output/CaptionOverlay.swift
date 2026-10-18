// SPDX-License-Identifier: MPL-2.0
import CoreGraphics
import Foundation
import KirinoAppleBridge
import QuartzCore

public struct CaptionScope: Sendable, Equatable {
  public let generation: UInt64
  public let revision: UInt64
}
final class CaptionPresentationMailbox: @unchecked Sendable {
  enum Command: Sendable {
    case clear(CaptionScope)
    case present(CaptionImage?, PlaybackTime, CaptionScope)
    case visibility(Bool, CaptionScope)
    case holdFrozen(FrozenCoverFrame, CaptionScope)
    case restoreFrozen(FrozenCoverFrame, AppliedCaptionSnapshot, CaptionScope)
    case transition(CaptionScope)
    var scope: CaptionScope {
      switch self {
      case .clear(let scope), .present(_, _, let scope), .visibility(_, let scope),
        .holdFrozen(_, let scope), .restoreFrozen(_, _, let scope), .transition(let scope):
        return scope
      }
    }
    @MainActor func apply(to overlay: CaptionOverlay, surface: VideoSurface? = nil) {
      CATransaction.begin()
      CATransaction.setDisableActions(true)
      defer { CATransaction.commit() }
      switch self {
      case .clear(let scope), .transition(let scope):
        overlay.clear(generation: scope.generation)
        surface?.releaseCover()
      case .present(let image, let time, let scope):
        if overlay.generation != scope.generation {
          overlay.clear(generation: scope.generation)
        }
        overlay.present(image, at: time, generation: scope.generation)
      case .visibility(let visible, _): overlay.setVisible(visible)
      case .holdFrozen(let frame, _): surface?.hold(frame)
      case .restoreFrozen(let frame, let caption, let scope):
        overlay.clear(generation: scope.generation)
        if let position = caption.position {
          overlay.present(caption.image, at: position, generation: scope.generation)
        }
        surface?.hold(frame)
      }
    }
  }
  private let didApply: @Sendable () -> Void
  private let apply: @MainActor @Sendable (Command) -> Void
  private let coverIsReady: @MainActor @Sendable () -> Bool
  private let lock = NSLock()
  private var scope = CaptionScope(generation: 0, revision: 0)
  private var pending: Command?
  private var pendingVisibility: Bool?
  private var pendingControl: Command?
  private var coverRevision: UInt64 = 0
  private var coverReady = false
  private var coverProbe: Task<Void, Never>?
  private var completedTransition: CaptionScope?
  private var lifecycle: UInt64 = 0
  private var scheduled = false
  private var sequence: UInt64 = 0
  private var inFlight = false
  private var sealed = false
  private var applied: AppliedCaptionSnapshot?
  var appliedCaption: AppliedCaptionSnapshot? { lock.withLock { applied } }
  var captionIsApplying: Bool { lock.withLock { inFlight } }
  func seal(scope: CaptionScope) {
    lock.withLock {
      guard scope == self.scope else { return }
      sealed = true
      pending = nil
    }
  }
  func frozenCaption(scope: CaptionScope) -> AppliedCaptionSnapshot? {
    lock.withLock {
      guard sealed, !inFlight, scope == self.scope,
        applied?.scope.generation == scope.generation
      else {
        return nil
      }
      return applied
    }
  }
  init(
    apply: @escaping @MainActor @Sendable (Command) -> Void,
    coverIsReady: @escaping @MainActor @Sendable () -> Bool = { true },
    didApply: @escaping @Sendable () -> Void = {}
  ) {
    self.didApply = didApply
    self.apply = apply
    self.coverIsReady = coverIsReady
  }
  deinit { coverProbe?.cancel() }
  var isCoverReady: Bool { lock.withLock { coverReady } }
  func holdFrozen(_ frame: FrozenCoverFrame, scope: CaptionScope) {
    lock.withLock {
      guard self.scope == scope else { return }
      coverRevision &+= 1
      coverProbe?.cancel()
      coverProbe = nil
      coverReady = false
      completedTransition = nil
      pendingControl = .holdFrozen(frame, scope)
      schedule()
    }
  }
  func restoreFrozen(
    _ frame: FrozenCoverFrame, caption: AppliedCaptionSnapshot, scope: CaptionScope
  ) {
    lock.withLock {
      lifecycle &+= 1
      self.scope = scope
      sealed = true
      pending = nil
      coverRevision &+= 1
      coverProbe?.cancel()
      coverProbe = nil
      coverReady = false
      completedTransition = nil
      pendingControl = .restoreFrozen(frame, caption, scope)
      schedule()
    }
  }
  func transition(to scope: CaptionScope) {
    lock.withLock {
      guard sealed, coverReady, pendingControl == nil else { return }
      pendingControl = .transition(scope)
      schedule()
    }
  }
  func transitionCompleted(generation: UInt64) -> Bool {
    lock.withLock { completedTransition?.generation == generation }
  }
  func cancelTransition() {
    lock.withLock {
      if case .transition = pendingControl { pendingControl = nil }
    }
  }
  func update(_ scope: CaptionScope) {
    lock.withLock {
      self.scope = scope
      lifecycle &+= 1
      coverRevision &+= 1
      coverProbe?.cancel()
      coverProbe = nil
      pendingControl = nil
      coverReady = false
      completedTransition = nil
      sealed = false
      pending = .clear(scope)
      schedule()
    }
  }
  func clear(scope: CaptionScope) { submit(.clear(scope)) }
  func present(_ image: CaptionImage?, at time: PlaybackTime, scope: CaptionScope) {
    submit(.present(image, time, scope))
  }
  func setVisible(_ visible: Bool) {
    lock.withLock {
      pendingVisibility = visible
      schedule()
    }
  }
  private func submit(_ command: Command) {
    lock.withLock {
      guard command.scope == scope, !sealed else { return }
      pending = command
      schedule()
    }
  }
  private func schedule() {
    guard !scheduled else { return }
    scheduled = true
    Task { @MainActor [self] in drain() }
  }
  @MainActor private func drain() {
    while let application = take() {
      let command = application.command
      apply(command)
      lock.withLock {
        inFlight = false
        if application.lifecycle == lifecycle, case .transition(let next) = command {
          scope = next
          sealed = false
          coverReady = false
          completedTransition = next
        }
        sequence &+= 1
        switch command {
        case .clear(let scope), .transition(let scope):
          applied = AppliedCaptionSnapshot(
            scope: scope, sequence: sequence, image: nil, position: nil)
        case .present(let image, let position, let scope):
          applied = AppliedCaptionSnapshot(
            scope: scope, sequence: sequence, image: image, position: position)
        case .restoreFrozen(_, let caption, let scope):
          applied = AppliedCaptionSnapshot(
            scope: scope, sequence: sequence,
            image: caption.image, position: caption.position)
        case .visibility, .holdFrozen: break
        }
      }
      didApply()
      switch command {
      case .holdFrozen, .restoreFrozen: probeCover()
      default: break
      }
    }
  }
  @MainActor private func probeCover() {
    let request = lock.withLock { coverRevision }
    let task = Task { @MainActor [weak self] in
      let initial = ContinuousClock.now + .seconds(1)
      while !Task.isCancelled {
        if self?.checkCover(request: request) != false { return }
        do {
          try await Task.sleep(
            for: .milliseconds(ContinuousClock.now < initial ? 16 : 100))
        } catch { return }
      }
    }
    lock.withLock {
      coverProbe?.cancel()
      if request == coverRevision { coverProbe = task } else { task.cancel() }
    }
  }
  @MainActor private func checkCover(request: UInt64) -> Bool {
    guard lock.withLock({ request == coverRevision }) else { return true }
    guard coverIsReady() else { return false }
    return lock.withLock {
      guard request == coverRevision else { return true }
      coverReady = true
      coverProbe = nil
      return true
    }
  }
  private struct Application {
    let command: Command
    let lifecycle: UInt64
  }
  private func take() -> Application? {
    lock.withLock {
      if let command = pendingControl {
        pendingControl = nil
        inFlight = true
        return Application(command: command, lifecycle: lifecycle)
      }
      if let visible = pendingVisibility {
        pendingVisibility = nil
        inFlight = true
        return Application(command: .visibility(visible, scope), lifecycle: lifecycle)
      }
      guard let command = pending else {
        scheduled = false
        return nil
      }
      pending = nil
      guard command.scope == scope, !sealed else { return nil }
      inFlight = true
      return Application(command: command, lifecycle: lifecycle)
    }
  }
}

public final class CaptionImage: @unchecked Sendable {
  public struct Region: Sendable {
    public let rect: CGRect
    public let image: CGImage
  }
  public let start: PlaybackTime
  public let end: PlaybackTime
  public let size: CGSize
  public let regions: [Region]
  init(adopting native: OpaquePointer) {
    defer { kirino_caption_image_release(native) }
    let view = kirino_caption_image_view(native)!.pointee
    start = PlaybackTime(
      value: view.start.value, timescale: view.start.timescale, epoch: view.epoch,
      valid: view.start.valid)
    end = PlaybackTime(
      value: view.end.value, timescale: view.end.timescale, epoch: view.epoch,
      valid: view.end.valid)
    size = CGSize(width: Int(view.width), height: Int(view.height))
    regions = UnsafeBufferPointer(start: view.regions, count: view.region_count).compactMap {
      region in
      let bytes = Data(bytes: region.rgba!, count: region.size) as CFData
      guard let provider = CGDataProvider(data: bytes),
        let image = CGImage(
          width: Int(region.width), height: Int(region.height), bitsPerComponent: 8,
          bitsPerPixel: 32, bytesPerRow: region.stride,
          space: CGColorSpaceCreateDeviceRGB(),
          bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.premultipliedLast.rawValue),
          provider: provider, decode: nil, shouldInterpolate: true, intent: .defaultIntent
        )
      else { return nil }
      return Region(
        rect: CGRect(
          x: Int(region.x), y: Int(region.y), width: Int(region.width),
          height: Int(region.height)),
        image: image)
    }
  }
}

final class CaptionTimeline: @unchecked Sendable {
  private let native: OpaquePointer
  private let queue = DispatchQueue(label: "org.libkirino.caption-render")
  init(adopting native: OpaquePointer) { self.native = native }
  deinit { kirino_apple_captions_release(native) }
  var stats: KirinoAppleCaptionStats { kirino_apple_captions_stats(native) }
  func render(at time: PlaybackTime, width: Int32 = 960, height: Int32 = 540) async throws
    -> CaptionImage
  {
    try await withCheckedThrowingContinuation { continuation in
      queue.async { [self] in
        var image: OpaquePointer?
        let now = KirinoTime(
          value: time.value, timescale: time.timescale, epoch: 0, valid: time.valid)
        let status = kirino_apple_captions_render(native, now, width, height, &image)
        if status == KIRINO_OK, let image {
          continuation.resume(returning: CaptionImage(adopting: image))
        } else {
          let failure =
            status == KIRINO_LIMIT
            ? PlaybackFailure.limit
            : PlaybackFailure.failed(code: Int32(status.rawValue))
          continuation.resume(throwing: failure)
        }
      }
    }
  }
}

@MainActor public final class CaptionOverlay {
  private lazy var rootLayer = CALayer()
  public var layer: CALayer { rootLayer }
  public private(set) var image: CaptionImage?
  public private(set) var position: PlaybackTime?
  public private(set) var generation: UInt64 = 0
  public var isVisible: Bool { !layer.isHidden }
  nonisolated public init() {}
  public func setVisible(_ visible: Bool) { layer.isHidden = !visible }
  public func clear(generation: UInt64) {
    guard generation >= self.generation else { return }
    self.generation = generation
    image = nil
    position = nil
    layer.sublayers = nil
  }
  public func present(_ image: CaptionImage?, at time: PlaybackTime, generation: UInt64) {
    guard generation == self.generation else { return }
    self.image = image
    position = time
    layout(in: layer.bounds)
  }
  public func layout(in bounds: CGRect) {
    CATransaction.begin()
    CATransaction.setDisableActions(true)
    layer.masksToBounds = true
    layer.isGeometryFlipped = true
    layer.frame = bounds
    layer.bounds = CGRect(origin: .zero, size: bounds.size)
    layer.sublayers = nil
    if let image, image.size.width > 0, image.size.height > 0 {
      let scale = min(bounds.width / image.size.width, bounds.height / image.size.height)
      let origin = CGPoint(
        x: (bounds.width - image.size.width * scale) / 2,
        y: (bounds.height - image.size.height * scale) / 2)
      layer.sublayers = image.regions.map { region in
        let child = CALayer()
        child.contents = region.image
        child.frame = CGRect(
          x: origin.x + region.rect.minX * scale, y: origin.y + region.rect.minY * scale,
          width: region.rect.width * scale, height: region.rect.height * scale)
        return child
      }
    }
    CATransaction.commit()
  }
}
