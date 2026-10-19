// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

struct CaptionRequestKey: Sendable, Equatable {
  let source: PlaybackSourceID
  let observation: AcquisitionIdentity
  let scope: CaptionScope
  let epoch: UInt64
  let component: PlaybackTrackID?
  let plane: CaptionPlane
  let output: CaptionOutputID
  let selectionRevision: UInt64
  let renderRevision: UInt64
  let fontRevision: UInt64
  let documentSerial: UInt64
  let visible: Bool
}
struct CaptionRenderResult: Sendable {
  let key: CaptionRequestKey
  let document: CaptionDocument?
  let image: CaptionImage?
  let position: PlaybackTime
  let state: CaptionDisplayState
  let failure: CaptionFailure?
}
actor CaptionCoordinator {
  private struct Slot: Hashable {
    let output: CaptionOutputID
    let plane: CaptionPlane
  }
  private struct Request: Sendable {
    let key: CaptionRequestKey
    let document: CaptionDocument
    let time: PlaybackTime
    let fonts: CaptionFontSettings
    let raster: KirinoCaptionRenderRequest
  }
  private struct Configuration {
    var settings = CaptionSettings()
    var selection: UInt64 = 0
    var render: UInt64 = 0
    var font: UInt64 = 0
  }
  private var targets: [CaptionOutputID: CaptionTarget] = [:]
  private var targetRevisions: [CaptionOutputID: UInt64] = [:]
  private var configurations: [CaptionPlane: Configuration] = [:]
  private var pending: [Slot: Request] = [:]
  private var running: Set<Slot> = []
  private var desired: [Slot: CaptionRequestKey] = [:]
  private var appliedOutputs: [CaptionOutputID: AppliedCaptionSnapshot] = [:]
  private var confirmedResults: [CaptionOutputID: [CaptionPlane: CaptionRenderResult]] = [:]
  private let didConfirm: @Sendable () -> Void
  private let apply: @Sendable (CaptionRenderResult) async -> Void
  private let raster:
    @Sendable (CaptionDocument, KirinoCaptionRenderRequest, CaptionFontSettings) async throws ->
      CaptionImage
  init(
    raster:
      @escaping @Sendable (CaptionDocument, KirinoCaptionRenderRequest, CaptionFontSettings)
      async throws -> CaptionImage = { try await $0.render(request: $1, fonts: $2) },
    didConfirm: @escaping @Sendable () -> Void = {},
    apply: @escaping @Sendable (CaptionRenderResult) async -> Void
  ) {
    self.apply = apply
    self.raster = raster
    self.didConfirm = didConfirm
  }
  func setSettings(_ value: CaptionSettings, plane: CaptionPlane) -> (
    selection: UInt64, render: UInt64, font: UInt64
  ) {
    var config = configurations[plane] ?? Configuration()
    if value.component != config.settings.component
      || value.language != config.settings.language
    {
      config.selection &+= 1
    }
    if value.fonts != config.settings.fonts { config.font &+= 1 }
    if value != config.settings { config.render &+= 1 }
    config.settings = value
    configurations[plane] = config
    for output in [CaptionOutputID.normal, .pictureInPicture] {
      let slot = Slot(output: output, plane: plane)
      desired[slot] = nil
      pending[slot] = nil
    }
    return (config.selection, config.render, config.font)
  }
  @discardableResult
  func setTarget(_ target: CaptionTarget, output: CaptionOutputID) throws -> Bool {
    guard target.isValid else { throw PlaybackFailure.invalidValue }
    guard targets[output] != target else { return false }
    targets[output] = target
    targetRevisions[output, default: 0] &+= 1
    for plane in [CaptionPlane.caption, .superimpose] {
      let slot = Slot(output: output, plane: plane)
      desired[slot] = nil
      pending[slot] = nil
    }
    return true
  }
  func invalidate() {
    desired.removeAll()
    pending.removeAll()
  }
  func request(
    timeline: CaptionTimeline?, catalog: PlaybackCatalog, at time: PlaybackTime,
    scope: CaptionScope, output: CaptionOutputID = .normal
  ) async {
    timeline?.advance(at: time)
    for plane in [CaptionPlane.caption, .superimpose] {
      let config = configurations[plane] ?? Configuration()
      let component = config.settings.selectedComponent(in: catalog.tracks, plane: plane)
      var document: CaptionDocument?
      var failure: CaptionFailure?
      do {
        if let component {
          document = try timeline?.select(
            component: component, plane: plane, at: time, settings: config.settings,
            revision: config.selection)
        }
      } catch { failure = CaptionFailure(error) }
      let key = CaptionRequestKey(
        source: catalog.sourceID, observation: catalog.observation,
        scope: scope, epoch: time.epoch, component: component, plane: plane, output: output,
        selectionRevision: config.selection,
        renderRevision: config.render &+ (targetRevisions[output] ?? 0),
        fontRevision: config.font, documentSerial: document?.serial ?? 0,
        visible: config.settings.visible)
      let slot = Slot(output: output, plane: plane)
      desired[slot] = key
      if let document, document.state == .available, config.settings.visible, failure == nil {
        var raster = (targets[output] ?? CaptionTarget(pixelWidth: 960, pixelHeight: 540))
          .request
        raster.render_revision = key.renderRevision
        raster.font_revision = config.font
        pending[slot] = Request(
          key: key, document: document, time: time, fonts: config.settings.fonts,
          raster: raster)
      } else {
        pending[slot] = nil
        let missing: CaptionDisplayState =
          config.settings.component == .automatic ? .unobserved : .pending
        await apply(
          CaptionRenderResult(
            key: key, document: document, image: nil, position: time,
            state: !config.settings.visible
              ? .hidden : failure != nil ? .failed : document?.state ?? missing,
            failure: failure))
      }
    }
    schedule()
  }
  private func schedule() {
    for output in [CaptionOutputID.normal, .pictureInPicture] {
      for plane in [CaptionPlane.caption, .superimpose] {
        let slot = Slot(output: output, plane: plane)
        guard running.count < 2, !running.contains(slot),
          let request = pending.removeValue(forKey: slot)
        else { continue }
        running.insert(slot)
        Task { [self] in
          let result: CaptionRenderResult
          do {
            let image = try await raster(
              request.document, request.raster, request.fonts)
            result = CaptionRenderResult(
              key: request.key, document: request.document, image: image,
              position: request.time, state: .available, failure: nil)
          } catch {
            result = CaptionRenderResult(
              key: request.key, document: request.document, image: nil,
              position: request.time, state: .failed,
              failure: CaptionFailure(error))
          }
          await completed(result, slot: slot)
        }
      }
    }
  }
  private func completed(_ result: CaptionRenderResult, slot: Slot) async {
    running.remove(slot)
    if desired[slot] == result.key { await apply(result) }
    schedule()
  }
}

extension CaptionCoordinator {
  func information(output: CaptionOutputID, scope: CaptionScope) -> AppliedCaptionSnapshot {
    if let receipt = appliedOutputs[output], receipt.scope.generation == scope.generation {
      return receipt
    }
    return AppliedCaptionSnapshot(
      scope: scope, sequence: 0, image: nil, position: nil, output: output)
  }
  @discardableResult
  func confirmApplied(
    _ result: CaptionRenderResult, identity: PresentationIdentity, output: CaptionOutputID
  ) -> Bool {
    let key = result.key
    let slot = Slot(output: output, plane: key.plane)
    guard output == .pictureInPicture, key.output == output, desired[slot] == key,
      identity.scope.sourceID == key.source,
      identity.scope.generation == key.scope.generation,
      identity.scope.epoch == key.epoch, result.document?.nativeEpoch == identity.nativeEpoch
    else { return false }
    var results = confirmedResults[output] ?? [:]
    results[key.plane] = result
    confirmedResults[output] = results
    let sequence = (appliedOutputs[output]?.sequence ?? 0) &+ 1
    appliedOutputs[output] = AppliedCaptionSnapshot(
      scope: key.scope, sequence: sequence, results: Array(results.values),
      position: result.position, output: output, identity: identity)
    didConfirm()
    return true
  }
}
