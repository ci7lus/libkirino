// SPDX-License-Identifier: MPL-2.0
import CoreGraphics
import Foundation
import KirinoAppleBridge
import QuartzCore

struct CaptionScope: Sendable, Equatable {
  let generation: UInt64
  let revision: UInt64
}
final class CaptionPresentationMailbox: @unchecked Sendable {
  enum Command: Sendable {
    case clear(CaptionScope)
    case present(CaptionImage?, PlaybackTime, CaptionScope)
    var scope: CaptionScope {
      switch self {
      case .clear(let scope), .present(_, _, let scope): return scope
      }
    }
    @MainActor func apply(to overlay: CaptionOverlay) {
      switch self {
      case .clear(let scope): overlay.clear(generation: scope.generation)
      case .present(let image, let time, let scope):
        if overlay.generation != scope.generation { overlay.clear(generation: scope.generation) }
        overlay.present(image, at: time, generation: scope.generation)
      }
    }
  }
  private let apply: @MainActor @Sendable (Command) -> Void
  private let lock = NSLock()
  private var scope = CaptionScope(generation: 0, revision: 0)
  private var pending: Command?
  private var scheduled = false
  init(apply: @escaping @MainActor @Sendable (Command) -> Void) { self.apply = apply }
  func update(_ scope: CaptionScope) {
    lock.withLock {
      self.scope = scope
      pending = .clear(scope)
      schedule()
    }
  }
  func clear(scope: CaptionScope) { submit(.clear(scope)) }
  func present(_ image: CaptionImage?, at time: PlaybackTime, scope: CaptionScope) {
    submit(.present(image, time, scope))
  }
  private func submit(_ command: Command) {
    lock.withLock {
      guard command.scope == scope else { return }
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
    while let command = take() {
      guard lock.withLock({ command.scope == scope }) else { continue }
      apply(command)
    }
  }
  private func take() -> Command? {
    lock.withLock {
      guard let command = pending else {
        scheduled = false
        return nil
      }
      pending = nil
      return command
    }
  }
}

public final class CaptionImage: @unchecked Sendable {
  public struct Region: Sendable {
    public let rect: CGRect
    public let image: CGImage
  }
  private let native: OpaquePointer
  public let start: PlaybackTime
  public let end: PlaybackTime
  public let size: CGSize
  public let regions: [Region]
  init(adopting native: OpaquePointer) {
    self.native = native
    let view = kirino_caption_image_view(native)!.pointee
    start = PlaybackTime(
      value: view.start.value, timescale: view.start.timescale, epoch: view.epoch,
      valid: view.start.valid)
    end = PlaybackTime(
      value: view.end.value, timescale: view.end.timescale, epoch: view.epoch, valid: view.end.valid
    )
    size = CGSize(width: Int(view.width), height: Int(view.height))
    regions = UnsafeBufferPointer(start: view.regions, count: view.region_count).compactMap {
      region in
      let bytes = Data(bytes: region.rgba!, count: region.size) as CFData
      guard let provider = CGDataProvider(data: bytes),
        let image = CGImage(
          width: Int(region.width), height: Int(region.height), bitsPerComponent: 8,
          bitsPerPixel: 32, bytesPerRow: region.stride, space: CGColorSpaceCreateDeviceRGB(),
          bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.premultipliedLast.rawValue),
          provider: provider, decode: nil, shouldInterpolate: true, intent: .defaultIntent)
      else { return nil }
      return Region(
        rect: CGRect(
          x: Int(region.x), y: Int(region.y), width: Int(region.width), height: Int(region.height)),
        image: image)
    }
  }
  deinit { kirino_caption_image_release(native) }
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
            ? PlaybackFailure.limit : PlaybackFailure.failed(code: Int32(status.rawValue))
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
  nonisolated public init() {}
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
