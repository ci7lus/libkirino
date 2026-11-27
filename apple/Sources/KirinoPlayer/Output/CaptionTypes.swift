// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

public enum CaptionComponentSelection: Sendable, Equatable {
  case automatic
  case specified(PlaybackTrackID)
}
public enum CaptionLanguageSelection: Sendable, Equatable {
  case automatic
  case tag(UInt8)
}
public struct CaptionFontSettings: Sendable, Equatable {
  public var families: [String]
  public var languageFamilies: [String: [String]]
  public init(families: [String] = [], languageFamilies: [String: [String]] = [:]) {
    self.families = families
    self.languageFamilies = languageFamilies
  }
  var isValid: Bool {
    func valid(_ names: [String]) -> Bool {
      names.count <= 16
        && names.allSatisfy { !$0.isEmpty && $0.utf8.count <= 255 && !$0.contains("\0") }
    }
    return valid(families) && languageFamilies.count <= 8
      && languageFamilies.allSatisfy {
        $0.key.utf8.count == 3 && $0.key.utf8.allSatisfy { $0 >= 97 && $0 <= 122 }
          && valid($0.value)
      }
  }
}
public struct CaptionSettings: Sendable, Equatable {
  public var visible: Bool
  public var component: CaptionComponentSelection
  public var language: CaptionLanguageSelection
  public var fonts: CaptionFontSettings
  public init(
    visible: Bool = true, component: CaptionComponentSelection = .automatic,
    language: CaptionLanguageSelection = .automatic, fonts: CaptionFontSettings = .init()
  ) {
    self.visible = visible
    self.component = component
    self.language = language
    self.fonts = fonts
  }
  var isValid: Bool {
    if case .tag(let tag) = language, tag > 7 { return false }
    return fonts.isValid
  }
  func selectedComponent(in catalog: PlaybackCatalog, plane: CaptionPlane) -> PlaybackTrackID? {
    let specified: KirinoTrackID
    switch component {
    case .automatic: specified = KirinoTrackID()
    case .specified(let id):
      guard id.value != 0 else { return nil }
      specified = id.native
    }
    let tag: UInt8?
    switch language {
    case .automatic: tag = nil
    case .tag(let value): tag = value
    }
    let id = catalog.selectionInventory.values.withUnsafeBufferPointer {
      kirino_catalog_select_caption(
        $0.baseAddress, $0.count,
        plane == .caption ? KIRINO_CAPTION_PLANE_CAPTION : KIRINO_CAPTION_PLANE_SUPERIMPOSE,
        specified, tag != nil, tag ?? 0)
    }
    return id.value == 0 ? nil : PlaybackTrackID(id)
  }
}
public enum CaptionOutputID: Sendable, Hashable { case normal, pictureInPicture }
public enum CaptionDisplayState: Sendable, Equatable {
  case unobserved, pending, absent, hidden, available, failed
}
public enum CaptionFailure: Sendable, Equatable { case limit, unsupported, renderFailed }
extension CaptionFailure {
  init(_ error: Error) {
    switch error as? PlaybackFailure {
    case .limit: self = .limit
    case .unsupported, .failed(code: Int32(KIRINO_UNSUPPORTED.rawValue)): self = .unsupported
    default: self = .renderFailed
    }
  }
}

final class CaptionDocument: @unchecked Sendable {
  let storeIdentity: UUID?
  let native: OpaquePointer
  let source: PlaybackSourceID
  let observation: AcquisitionIdentity
  let component: PlaybackTrackID
  let plane: CaptionPlane
  let state: CaptionDisplayState
  let serial: UInt64
  let languageTag: UInt8
  let language: String?
  let text: String
  let textComplete: Bool
  let start: PlaybackTime
  let end: PlaybackTime
  let nativeEpoch: UInt64
  let managementRevision: UInt64
  init(adopting native: OpaquePointer, storeIdentity: UUID? = nil) {
    self.storeIdentity = storeIdentity
    self.native = native
    let v = kirino_caption_snapshot_view(native)!.pointee
    source = PlaybackSourceID(value: v.source.value)
    observation = AcquisitionIdentity(
      source: source, acquisitionEpoch: v.observation.acquisition_epoch)
    component = PlaybackTrackID(sourceID: source, value: v.component.value)
    plane = CaptionPlane(v.plane)!
    state =
      v.state == KIRINO_CAPTION_AVAILABLE
      ? .available
      : v.state == KIRINO_CAPTION_ABSENT
        ? .absent : v.state == KIRINO_CAPTION_PENDING ? .pending : .unobserved
    serial = v.document_serial
    languageTag = v.language_tag
    language =
      v.language == 0
      ? nil
      : String(
        bytes: [
          UInt8((v.language >> 16) & 255), UInt8((v.language >> 8) & 255),
          UInt8(v.language & 255),
        ], encoding: .ascii)
    text =
      v.text.map {
        String(
          decoding: UnsafeBufferPointer(
            start: UnsafeRawPointer($0).assumingMemoryBound(to: UInt8.self),
            count: v.text_size),
          as: UTF8.self)
      } ?? ""
    managementRevision = v.management_revision
    textComplete = v.text_complete
    nativeEpoch = v.epoch
    start = PlaybackTime(
      value: v.start.value, timescale: v.start.timescale, epoch: v.start.epoch,
      valid: v.start.valid
    )
    end = PlaybackTime(
      value: v.end.value, timescale: v.end.timescale, epoch: v.end.epoch, valid: v.end.valid)
  }
  deinit { kirino_caption_snapshot_release(native) }
}

extension CaptionFontSettings {
  func withNative<T>(_ body: (KirinoCaptionFonts) throws -> T) rethrows -> T {
    let lists = [families] + languageFamilies.keys.sorted().map { languageFamilies[$0]! }
    let buffers = lists.map { names -> UnsafeMutablePointer<UnsafePointer<CChar>?> in
      let buffer = UnsafeMutablePointer<UnsafePointer<CChar>?>.allocate(
        capacity: max(1, names.count))
      for (n, name) in names.enumerated() { buffer[n] = UnsafePointer(strdup(name)) }
      return buffer
    }
    defer {
      for (n, buffer) in buffers.enumerated() {
        for i in lists[n].indices { free(UnsafeMutablePointer(mutating: buffer[i])) }
        buffer.deallocate()
      }
    }
    let languages = languageFamilies.keys.sorted().enumerated().map {
      n, iso -> KirinoCaptionLanguageFonts in
      let code = iso.utf8.reduce(UInt32(0)) { ($0 << 8) | UInt32($1) }
      return KirinoCaptionLanguageFonts(
        language: code,
        fonts: KirinoCaptionFontList(
          families: UnsafePointer(buffers[n + 1]), family_count: lists[n + 1].count))
    }
    return try languages.withUnsafeBufferPointer { entries in
      try body(
        KirinoCaptionFonts(
          common: KirinoCaptionFontList(
            families: UnsafePointer(buffers[0]), family_count: families.count),
          languages: entries.baseAddress, language_count: entries.count))
    }
  }
}
extension CaptionDocument {
  private static let rasterQueue = DispatchQueue(
    label: "org.libkirino.caption-raster", attributes: .concurrent)
  func render(request: KirinoCaptionRenderRequest, fonts: CaptionFontSettings) async throws
    -> CaptionImage
  {
    try await withCheckedThrowingContinuation { continuation in
      Self.rasterQueue.async { [self] in
        do {
          let image: CaptionImage = try fonts.withNative { nativeFonts in
            var config = KirinoCaptionRenderConfig()
            config.fonts = nativeFonts
            var renderer: OpaquePointer?
            var status = kirino_caption_renderer_create(&config, &renderer)
            guard status == KIRINO_OK, let renderer else {
              throw PlaybackFailure.failed(code: Int32(status.rawValue))
            }
            defer { kirino_caption_renderer_destroy(renderer) }
            var request = request
            var image: OpaquePointer?
            status = kirino_caption_snapshot_render(renderer, native, &request, &image)
            guard status == KIRINO_OK, let image else {
              throw status == KIRINO_LIMIT
                ? PlaybackFailure.limit : .failed(code: Int32(status.rawValue))
            }
            return CaptionImage(adopting: image)
          }
          continuation.resume(returning: image)
        } catch { continuation.resume(throwing: error) }
      }
    }
  }
}

public struct AppliedCaptionPlane: Sendable {
  public let state: CaptionDisplayState
  public let visible: Bool
  public let image: CaptionImage?
  public let text: String?
  public let textComplete: Bool
  public let start: PlaybackTime
  public let end: PlaybackTime
  public let component: PlaybackTrackID?
  public let languageTag: UInt8?
  public let language: String?
  public let selectionRevision: UInt64
  public let renderRevision: UInt64
  public let fontRevision: UInt64
  public let documentSerial: UInt64
  public let failure: CaptionFailure?
  let document: CaptionDocument?
  let fonts: CaptionFontSettings
  static let unobserved = AppliedCaptionPlane()
  init(result: CaptionRenderResult? = nil) {
    let doc = result?.document
    state = result?.state ?? .unobserved
    visible = result?.key.visible ?? true
    image = result?.image
    text = state == .available ? doc?.text : nil
    textComplete = doc?.textComplete ?? false
    start = doc?.start ?? .invalid
    end = doc?.end ?? .invalid
    component = result?.key.component
    languageTag = doc?.languageTag
    language = doc?.language
    selectionRevision = result?.key.selectionRevision ?? 0
    renderRevision = result?.key.renderRevision ?? 0
    fontRevision = result?.key.fontRevision ?? 0
    documentSerial = doc?.serial ?? 0
    failure = result?.failure
    document = doc
    fonts = result?.fonts ?? .init()
  }
  private init(_ old: Self, visible: Bool, retainingImage: Bool = true) {
    state = visible ? old.state : .hidden
    self.visible = visible
    image = visible && retainingImage ? old.image : nil
    text = visible ? old.text : nil
    textComplete = old.textComplete
    start = old.start
    end = old.end
    component = old.component
    languageTag = old.languageTag
    language = old.language
    selectionRevision = old.selectionRevision
    renderRevision = old.renderRevision
    fontRevision = old.fontRevision
    documentSerial = old.documentSerial
    failure = old.failure
    document = old.document
    fonts = old.fonts
  }
  func result(
    plane: CaptionPlane, identity: PresentationIdentity, scope: CaptionScope,
    position: PlaybackTime
  ) -> CaptionRenderResult {
    CaptionRenderResult(
      key: CaptionRequestKey(
        source: identity.scope.sourceID,
        observation: document?.observation
          ?? AcquisitionIdentity(source: identity.scope.sourceID, acquisitionEpoch: 0),
        scope: scope, epoch: identity.scope.epoch, component: component, plane: plane,
        output: .normal,
        selectionRevision: selectionRevision, renderRevision: renderRevision,
        fontRevision: fontRevision,
        documentSerial: documentSerial, visible: visible, documentState: state,
        documentEnd: end,
        managementRevision: document?.managementRevision ?? 0,
        nativeEpoch: document?.nativeEpoch ?? 0),
      document: document, image: image, position: position, state: state, failure: failure,
      fonts: fonts)
  }
  func hiding() -> Self { Self(self, visible: false) }
  func releasingImage() -> Self { Self(self, visible: visible, retainingImage: false) }
}
