// SPDX-License-Identifier: MPL-2.0
import CoreGraphics
import Foundation
import KirinoAppleBridge
import QuartzCore

public struct CaptionScope: Sendable, Equatable {
  public let generation: UInt64
  public let revision: UInt64
}
final class CaptionApplicationPermit: @unchecked Sendable {
  private let lock = NSLock()
  private var scope = CaptionScope(generation: 0, revision: 0)
  private var active = true
  func setActive(_ value: Bool) { lock.withLock { active = value } }
  func update(_ value: CaptionScope) { lock.withLock { scope = value } }
  func accepts(_ value: CaptionScope) -> Bool { lock.withLock { active && scope == value } }
}
final class CaptionPresentationMailbox: @unchecked Sendable {
  enum Command: Sendable {
    case clear(CaptionScope)
    case present(CaptionImage?, PlaybackTime, CaptionScope, CaptionApplicationPermit)
    case planes(
      [CaptionRenderResult], PlaybackTime, CaptionScope, PresentationIdentity?,
      CaptionApplicationPermit, ResolvedCaptionGeometry?)
    case visibility(Bool, CaptionScope)
    case holdFrozen(FrozenCoverFrame, CaptionScope)
    case restoreFrozen(FrozenCoverFrame, AppliedCaptionSnapshot, CaptionScope)
    case transition(CaptionScope)
    var scope: CaptionScope {
      switch self {
      case .clear(let scope), .present(_, _, let scope, _), .planes(_, _, let scope, _, _, _),
        .visibility(_, let scope),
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
      case .present(let image, let time, let scope, let permit):
        guard permit.accepts(scope) else { return }
        if overlay.generation != scope.generation {
          overlay.clear(generation: scope.generation)
        }
        overlay.present(image, at: time, generation: scope.generation)
      case .planes(let results, let time, let scope, _, let permit, let geometry):
        guard permit.accepts(scope) else { return }
        if let geometry { surface?.setGeometry(mode: geometry.presentation.fit) }
        if overlay.generation != scope.generation {
          overlay.clear(generation: scope.generation)
        }
        overlay.present(
          AppliedCaptionSnapshot.composite(results), at: time,
          generation: scope.generation, presentation: geometry?.presentation)
      case .visibility(let visible, _): overlay.setVisible(visible)
      case .holdFrozen(let frame, _): surface?.hold(frame)
      case .restoreFrozen(let frame, let caption, let scope):
        overlay.clear(generation: scope.generation)
        if let position = caption.position {
          overlay.present(
            caption.image, at: position, generation: scope.generation,
            presentation: caption.geometry?.presentation)
        }
        surface?.hold(frame)
      }
    }
  }
  private var activity = PlaybackOutputActivity.active
  func setActivity(_ value: PlaybackOutputActivity) async {
    let request: UInt64? = lock.withLock {
      guard activity != value else { return nil }
      activity = value
      permit.setActive(value == .active)
      lifecycle &+= 1
      pending = nil
      pendingVisibility = nil
      pendingControl = nil
      coverRevision &+= 1
      coverProbe?.cancel()
      coverProbe = nil
      coverReady = false
      if value != .active {
        applied = applied?.activity(.init(activity: value, routeRevision: lifecycle))
      } else {
        applied = nil
      }
      return lifecycle
    }
    guard let request, value != .active else { return }
    await MainActor.run {
      guard lock.withLock({ lifecycle == request && activity != .active }) else { return }
      apply(.clear(lock.withLock { scope }))
    }
  }
  private let permit = CaptionApplicationPermit()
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
  struct CaptureSnapshot: Sendable {
    let receipt: AppliedCaptionSnapshot?
    let stamp: VideoObservationStamp
    let lifecycle: UInt64
    let isApplying: Bool
    func matches(_ other: Self) -> Bool {
      !isApplying && !other.isApplying && lifecycle == other.lifecycle
        && stamp.revision == other.stamp.revision
    }
  }
  func captureSnapshot() -> CaptureSnapshot {
    lock.withLock {
      CaptureSnapshot(
        receipt: applied,
        stamp: VideoObservationStamp(
          revision: sequence,
          uptimeNanoseconds: DispatchTime.now().uptimeNanoseconds),
        lifecycle: lifecycle,
        isApplying: inFlight || pending != nil || pendingVisibility != nil
          || pendingControl != nil)
    }
  }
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
      permit.update(scope)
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
  @discardableResult
  func transition(to scope: CaptionScope) -> Bool {
    lock.withLock {
      guard sealed, coverReady, pendingControl == nil, completedTransition == nil else {
        return false
      }
      lifecycle &+= 1
      permit.update(scope)
      pending = nil
      pendingControl = .transition(scope)
      schedule()
      return true
    }
  }
  func transitionCompleted(generation: UInt64) -> Bool {
    lock.withLock { completedTransition?.generation == generation }
  }
  func cancelTransition() {
    lock.withLock {
      if case .transition = pendingControl {
        pendingControl = nil
        lifecycle &+= 1
        permit.update(scope)
      }
    }
  }
  func update(_ scope: CaptionScope) {
    lock.withLock {
      self.scope = scope
      permit.update(scope)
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
  func revise(_ scope: CaptionScope) {
    lock.withLock {
      self.scope = scope
      permit.update(scope)
      lifecycle &+= 1
      pending = nil
    }
  }
  func clear(scope: CaptionScope) { submit(.clear(scope)) }
  func presentPlanes(
    _ results: [CaptionRenderResult], at time: PlaybackTime, scope: CaptionScope,
    identity: PresentationIdentity?, frozen: Bool = false,
    geometry: ResolvedCaptionGeometry? = nil
  ) {
    submit(.planes(results, time, scope, identity, permit, geometry), frozen: frozen)
  }
  func present(_ image: CaptionImage?, at time: PlaybackTime, scope: CaptionScope) {
    submit(.present(image, time, scope, permit))
  }
  func setVisible(_ visible: Bool) {
    lock.withLock {
      guard activity == .active else { return }
      pendingVisibility = visible
      schedule()
    }
  }
  private func submit(_ command: Command, frozen: Bool = false) {
    lock.withLock {
      guard activity == .active, command.scope == scope, !sealed || frozen else { return }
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
        guard application.lifecycle == lifecycle else { return }
        if application.lifecycle == lifecycle, case .transition(let next) = command {
          scope = next
          permit.update(next)
          sealed = false
          coverReady = false
          completedTransition = next
        }
        sequence &+= 1
        switch command {
        case .clear(let scope), .transition(let scope):
          applied = AppliedCaptionSnapshot(
            scope: scope, sequence: sequence, image: nil, position: nil)
        case .present(let image, let position, let scope, _):
          applied = AppliedCaptionSnapshot(
            scope: scope, sequence: sequence, image: image, position: position)
        case .planes(let results, let time, let scope, let identity, _, let geometry):
          applied = AppliedCaptionSnapshot(
            scope: scope, sequence: sequence, results: results, position: time,
            identity: identity, geometry: geometry)
        case .restoreFrozen(_, let caption, let scope):
          applied = caption.scoped(scope, sequence: sequence)
        case .visibility(let visible, _):
          if !visible { applied = applied?.hiding(sequence: sequence) }
        case .holdFrozen: break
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
      guard activity == .active else {
        scheduled = false
        return nil
      }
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
      guard command.scope == scope else { return nil }
      inFlight = true
      return Application(command: command, lifecycle: lifecycle)
    }
  }
}

private final class NativeCaptionImage: @unchecked Sendable {
  let pointer: OpaquePointer
  init(adopting pointer: OpaquePointer) { self.pointer = pointer }
  deinit { kirino_caption_image_release(pointer) }
}
public final class CaptionImage: @unchecked Sendable {
  public struct Region: Sendable {
    public let rect: CGRect
    public let image: CGImage
  }
  public struct FontFallbackDiagnostics: Sendable, Equatable {
    /// Number of times the renderer reported an unavailable font family.
    public let missingFontFamilies: Int
    /// Number of times the renderer reported a missing glyph in a font.
    public let missingFontGlyphs: Int

    fileprivate static let zero = Self(missingFontFamilies: 0, missingFontGlyphs: 0)
  }
  public let start: PlaybackTime
  public let end: PlaybackTime
  public let size: CGSize
  public let regions: [Region]
  /// Font fallback diagnostics for this raster, summed across planes in a composite.
  public let fontFallbackDiagnostics: FontFallbackDiagnostics
  private let nativeImage: NativeCaptionImage?
  init(
    start: PlaybackTime, end: PlaybackTime, size: CGSize, regions: [Region],
    fontFallbackDiagnostics: FontFallbackDiagnostics = .zero
  ) {
    nativeImage = nil
    self.start = start
    self.end = end
    self.size = size
    self.regions = regions
    self.fontFallbackDiagnostics = fontFallbackDiagnostics
  }
  convenience init?(combining images: [CaptionImage], canvas: CGSize? = nil) {
    guard let first = images.first else { return nil }
    let canvasSize = canvas ?? first.size
    let regions = images.flatMap { image in
      image.regions.map { region in
        Region(
          rect: CGRect(
            x: region.rect.minX * canvasSize.width / image.size.width,
            y: region.rect.minY * canvasSize.height / image.size.height,
            width: region.rect.width * canvasSize.width / image.size.width,
            height: region.rect.height * canvasSize.height / image.size.height),
          image: region.image)
      }
    }
    let diagnostics = images.reduce(FontFallbackDiagnostics.zero) { total, image in
      let counts = image.fontFallbackDiagnostics
      let (families, familyOverflow) = total.missingFontFamilies.addingReportingOverflow(
        counts.missingFontFamilies)
      let (glyphs, glyphOverflow) = total.missingFontGlyphs.addingReportingOverflow(
        counts.missingFontGlyphs)
      return FontFallbackDiagnostics(
        missingFontFamilies: familyOverflow ? Int.max : families,
        missingFontGlyphs: glyphOverflow ? Int.max : glyphs)
    }
    self.init(
      start: first.start, end: first.end, size: canvasSize, regions: regions,
      fontFallbackDiagnostics: diagnostics)
  }
  init(adopting native: OpaquePointer) {
    nativeImage = NativeCaptionImage(adopting: native)
    let view = kirino_caption_image_view(native)!.pointee
    start = PlaybackTime(
      value: view.start.value, timescale: view.start.timescale, epoch: view.epoch,
      valid: view.start.valid)
    end = PlaybackTime(
      value: view.end.value, timescale: view.end.timescale, epoch: view.epoch,
      valid: view.end.valid)
    size = CGSize(width: Int(view.width), height: Int(view.height))
    fontFallbackDiagnostics = FontFallbackDiagnostics(
      missingFontFamilies: view.missing_font_families,
      missingFontGlyphs: view.missing_font_glyphs)
    regions = UnsafeBufferPointer(start: view.regions, count: view.region_count).enumerated()
      .compactMap {
        index, region in
        guard let image = kirino_apple_caption_copy_region_image(native, index) else {
          return nil
        }
        return Region(
          rect: CGRect(
            x: Int(region.x), y: Int(region.y), width: Int(region.width),
            height: Int(region.height)),
          image: image)
      }
  }
}

final class CaptionStore: @unchecked Sendable {
  let identity = UUID()
  let native: OpaquePointer
  let config: KirinoCaptionConfig
  init(adopting native: OpaquePointer) {
    self.native = native
    config = kirino_apple_captions_identity(native)
  }
  deinit { kirino_apple_captions_release(native) }
  var component: PlaybackTrackID { PlaybackTrackID(config.component) }
  var plane: CaptionPlane { CaptionPlane(config.plane)! }
  func select(at time: PlaybackTime, settings: CaptionSettings, revision: UInt64) throws
    -> CaptionDocument
  {
    try withSnapshot(at: time, settings: settings, revision: revision) { snapshot in
      kirino_caption_snapshot_retain(snapshot)
      return CaptionDocument(adopting: snapshot, storeIdentity: identity)
    }
  }
  func withSnapshot<T>(
    at time: PlaybackTime, settings: CaptionSettings, revision: UInt64,
    _ body: (OpaquePointer) throws -> T
  ) throws -> T {
    var selection = KirinoCaptionSelection()
    selection.component = config.component
    selection.plane = config.plane
    selection.revision = revision
    if case .tag(let tag) = settings.language {
      selection.has_language_tag = true
      selection.language_tag = tag
    }
    var snapshot: OpaquePointer?
    let status = kirino_apple_captions_select(
      native, &selection,
      KirinoTime(
        value: time.value, timescale: time.timescale, epoch: config.epoch, valid: time.valid
      ),
      &snapshot)
    guard status == KIRINO_OK, let snapshot else {
      throw status == KIRINO_LIMIT
        ? PlaybackFailure.limit : .failed(code: Int32(status.rawValue))
    }
    defer { kirino_caption_snapshot_release(snapshot) }
    return try body(snapshot)
  }
}
final class CaptionTimeline: @unchecked Sendable {
  let stores: [CaptionStore]
  init(adopting native: [OpaquePointer]) { stores = native.map { CaptionStore(adopting: $0) } }
  var stats: KirinoAppleCaptionStats {
    stores.reduce(into: KirinoAppleCaptionStats()) { total, store in
      let next = kirino_apple_captions_stats(store.native)
      total.fed += next.fed
      total.rejected += next.rejected
      if next.rejected > 0 { total.last_status = next.last_status }
    }
  }
  func select(
    component: PlaybackTrackID, plane: CaptionPlane, at time: PlaybackTime,
    settings: CaptionSettings, revision: UInt64
  ) throws -> CaptionDocument? {
    try stores.first { $0.component == component && $0.plane == plane }?.select(
      at: time, settings: settings, revision: revision)
  }
  func advance(at time: PlaybackTime, nativeEpoch: UInt64? = nil) {
    for store in stores where nativeEpoch == nil || store.config.epoch == nativeEpoch {
      _ = kirino_apple_captions_advance(
        store.native,
        KirinoTime(
          value: time.value, timescale: time.timescale, epoch: store.config.epoch,
          valid: time.valid))
    }
  }
  func render(at time: PlaybackTime, width: Int32 = 960, height: Int32 = 540) async throws
    -> CaptionImage
  {
    guard let store = stores.first else { throw PlaybackFailure.invalidValue }
    let document = try store.select(at: time, settings: CaptionSettings(), revision: 0)
    var request = KirinoCaptionRenderRequest()
    request.width = width
    request.height = height
    return try await document.render(request: request, fonts: .init())
  }
}

@MainActor public final class CaptionOverlay {
  private lazy var rootLayer = CALayer()
  private var regionContainer: CALayer?
  public var layer: CALayer { rootLayer }
  private var presentation = CaptionPresentationGeometry()
  public private(set) var image: CaptionImage?
  public private(set) var position: PlaybackTime?
  public private(set) var generation: UInt64 = 0
  private(set) var hdrGain: Double?
  public var isVisible: Bool { !layer.isHidden }
  nonisolated public init() {}
  public func setVisible(_ visible: Bool) { layer.isHidden = !visible }
  public func clear(generation: UInt64) {
    guard generation >= self.generation else { return }
    self.generation = generation
    image = nil
    regionContainer = nil
    position = nil
    layer.sublayers = nil
  }
  /// Gain over SDR white for captions above HDR video, or nil for plain SDR contents.
  func setHDRGain(_ gain: Double?) {
    guard gain != hdrGain else { return }
    hdrGain = gain
    regionContainer = nil
    layout(in: layer.bounds)
  }
  private func hdrRegions(of image: CaptionImage) -> [CGImage]? {
    guard let hdrGain else { return nil }
    let regions = image.regions.compactMap { Self.extended($0.image, gain: hdrGain) }
    return regions.count == image.regions.count ? regions : nil
  }
  /// The gain applies to premultiplied components, so edge alpha and black stay as drawn.
  static func extended(_ source: CGImage, gain: Double) -> CGImage? {
    #if arch(x86_64)
      typealias Component = Float
      let byteOrder = CGBitmapInfo.byteOrder32Little
    #else
      typealias Component = Float16
      let byteOrder = CGBitmapInfo.byteOrder16Little
    #endif
    guard let space = CGColorSpace(name: CGColorSpace.extendedLinearSRGB),
      let context = CGContext(
        data: nil, width: source.width, height: source.height,
        bitsPerComponent: MemoryLayout<Component>.size * 8,
        bytesPerRow: 0, space: space,
        bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue
          | CGBitmapInfo.floatComponents.rawValue
          | byteOrder.rawValue)
    else { return nil }
    context.draw(source, in: CGRect(x: 0, y: 0, width: source.width, height: source.height))
    guard let data = context.data else { return nil }
    let scale = Component(gain)
    for row in 0..<context.height {
      let pixels = (data + row * context.bytesPerRow).assumingMemoryBound(to: Component.self)
      for column in 0..<context.width {
        for channel in 0..<3 { pixels[column * 4 + channel] *= scale }
      }
    }
    return context.makeImage()
  }
  public func present(_ image: CaptionImage?, at time: PlaybackTime, generation: UInt64) {
    present(image, at: time, generation: generation, presentation: nil)
  }
  func present(
    _ image: CaptionImage?, at time: PlaybackTime, generation: UInt64,
    presentation: CaptionPresentationGeometry?
  ) {
    guard generation == self.generation else { return }
    if image !== self.image { regionContainer = nil }
    self.image = image
    self.presentation = presentation ?? CaptionPresentationGeometry()
    position = time
    layout(in: layer.bounds)
  }
  public func layout(in bounds: CGRect) {
    CATransaction.begin()
    CATransaction.setDisableActions(true)
    defer { CATransaction.commit() }
    layer.masksToBounds = true
    // Region rects have a top-left origin. AppKit layers start at the bottom left and
    // need flipping; UIKit layers already start at the top left.
    #if os(macOS)
      layer.isGeometryFlipped = true
    #endif
    layer.frame = bounds
    layer.bounds = CGRect(origin: .zero, size: bounds.size)
    guard let image, image.size.width > 0, image.size.height > 0 else {
      layer.sublayers = nil
      return
    }
    let container = regionContainer ?? makeRegionContainer(for: image)
    let frame = presentation.frame(in: bounds.size, raster: image.size)
    let clip = presentation.clip(in: bounds.size, raster: image.size)
    container.frame = clip
    let scaleX = frame.width / image.size.width
    let scaleY = frame.height / image.size.height
    for (region, child) in zip(image.regions, container.sublayers ?? []) {
      child.frame = CGRect(
        x: frame.minX - clip.minX + region.rect.minX * scaleX,
        y: frame.minY - clip.minY + region.rect.minY * scaleY,
        width: region.rect.width * scaleX, height: region.rect.height * scaleY)
    }
  }
  private func makeRegionContainer(for image: CaptionImage) -> CALayer {
    let container = CALayer()
    container.masksToBounds = true
    let hdr = hdrRegions(of: image)
    container.sublayers = image.regions.enumerated().map { index, region in
      let child = CALayer()
      child.contents = hdr?[index] ?? region.image
      child.wantsExtendedDynamicRangeContent = hdr != nil
      return child
    }
    if hdrGain == nil || hdr != nil { regionContainer = container }
    layer.sublayers = [container]
    return container
  }
}
