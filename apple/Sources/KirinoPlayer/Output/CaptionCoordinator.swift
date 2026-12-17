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
  let documentState: CaptionDisplayState
  let documentEnd: PlaybackTime
  let managementRevision: UInt64
  let nativeEpoch: UInt64
  let storeIdentity: UUID?
  init(
    source: PlaybackSourceID, observation: AcquisitionIdentity, scope: CaptionScope,
    epoch: UInt64,
    component: PlaybackTrackID?, plane: CaptionPlane, output: CaptionOutputID,
    selectionRevision: UInt64, renderRevision: UInt64, fontRevision: UInt64,
    documentSerial: UInt64, visible: Bool, documentState: CaptionDisplayState = .unobserved,
    documentEnd: PlaybackTime = .invalid, managementRevision: UInt64 = 0,
    nativeEpoch: UInt64 = 0, storeIdentity: UUID? = nil
  ) {
    self.source = source
    self.observation = observation
    self.scope = scope
    self.epoch = epoch
    self.component = component
    self.plane = plane
    self.output = output
    self.selectionRevision = selectionRevision
    self.renderRevision = renderRevision
    self.fontRevision = fontRevision
    self.documentSerial = documentSerial
    self.visible = visible
    self.documentState = documentState
    self.documentEnd = documentEnd
    self.managementRevision = managementRevision
    self.nativeEpoch = nativeEpoch
    self.storeIdentity = storeIdentity
  }

}
struct CaptionRenderResult: Sendable {
  let key: CaptionRequestKey
  let document: CaptionDocument?
  let image: CaptionImage?
  let position: PlaybackTime
  let state: CaptionDisplayState
  let failure: CaptionFailure?
  let fonts: CaptionFontSettings

  init(
    key: CaptionRequestKey, document: CaptionDocument?, image: CaptionImage?,
    position: PlaybackTime, state: CaptionDisplayState, failure: CaptionFailure?,
    fonts: CaptionFontSettings = .init()
  ) {
    self.key = key
    self.document = document
    self.image = image
    self.position = position
    self.state = state
    self.failure = failure
    self.fonts = fonts
  }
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
    var frozen = false
  }
  private final class Job: @unchecked Sendable {
    let key: CaptionRequestKey
    var document: CaptionDocument?
    let time: PlaybackTime
    let fonts: CaptionFontSettings
    let raster: KirinoCaptionRenderRequest
    let frozen: Bool
    init(_ r: Request) {
      key = r.key
      document = r.document
      time = r.time
      fonts = r.fonts
      raster = r.raster
      frozen = r.frozen
    }
  }
  private struct Capacity {
    let documents, snapshots, imageBytes, images: Int
    init(_ value: KirinoCaptionUsage) {
      documents = value.document_bytes
      snapshots = value.snapshots
      imageBytes = value.image_bytes
      images = value.images
    }
    func improves(_ old: Self) -> Bool {
      documents < old.documents || snapshots < old.snapshots || imageBytes < old.imageBytes
        || images < old.images
    }
  }
  private struct Failure {
    let key: CaptionRequestKey
    let capacity: Capacity?
  }
  private struct Input {
    let timeline: CaptionTimeline?
    let catalog: PlaybackCatalog
    let time: PlaybackTime
    let scope: CaptionScope
    let output: CaptionOutputID
  }
  private struct FrozenPlane {
    let document: CaptionDocument?
    let component: PlaybackTrackID?
    let selection: UInt64
    let state: CaptionDisplayState
    init(_ plane: AppliedCaptionPlane) {
      document = plane.document
      component = plane.component
      selection = plane.selectionRevision
      state = plane.state
    }
  }
  private struct FrozenInput {
    let planes: [CaptionPlane: FrozenPlane]
    let identity: PresentationIdentity
    let time: PlaybackTime
    let scope: CaptionScope
  }
  private struct Configuration {
    var settings = CaptionSettings()
    var selection: UInt64 = 0
    var render: UInt64 = 0
    var font: UInt64 = 0

    func missingState(for component: PlaybackTrackID?) -> CaptionDisplayState {
      component == nil && settings.component == .automatic ? .unobserved : .pending
    }
  }
  private let admission = CaptionRasterAdmission()
  private let budget: CaptionBudget?
  var jobUsage: (running: Int, pending: Int) { (admission.running, pending.count) }
  private var geometries: [CaptionOutputID: CaptionRasterGeometry] = [:]
  private var targetRevisions: [CaptionOutputID: UInt64] = [:]
  private var configurations: [CaptionPlane: Configuration] = [:]
  /// False plans every PiP plane as hidden, so nothing is rasterized for PiP, and results
  /// planned under the other setting stop being current.
  private(set) var pictureInPictureBurned = true
  private var pending: [Slot: Request] = [:]
  private var running: [Slot: CaptionRequestKey] = [:]
  private var failures: [Slot: Failure] = [:]
  private var successful: [Slot: CaptionRequestKey] = [:]
  private var latestInputs: [CaptionOutputID: Input] = [:]
  private var latestFrozen: FrozenInput?
  private var minimumGeneration: UInt64 = 0
  private var desired: [Slot: CaptionRequestKey] = [:]
  private var appliedOutputs: [CaptionOutputID: AppliedCaptionSnapshot] = [:]
  private var videoRasterCache: [CaptionPlane: CaptionRenderResult] = [:]
  private let didConfirm: @Sendable () -> Void
  private let contentCapacityChanged: @Sendable () async -> Void
  private let apply: @Sendable (CaptionRenderResult) async -> Void
  private let raster:
    @Sendable (CaptionDocument, KirinoCaptionRenderRequest, CaptionFontSettings) async throws ->
      CaptionImage
  init(
    initialGeometry: CaptionRasterGeometry = .pending,
    budget: CaptionBudget? = nil,
    raster:
      @escaping @Sendable (CaptionDocument, KirinoCaptionRenderRequest, CaptionFontSettings)
      async throws -> CaptionImage = { try await $0.render(request: $1, fonts: $2) },
    didConfirm: @escaping @Sendable () -> Void = {},
    contentCapacityChanged: @escaping @Sendable () async -> Void = {},
    apply: @escaping @Sendable (CaptionRenderResult) async -> Void
  ) {
    geometries = [.normal: initialGeometry, .pictureInPicture: initialGeometry]
    self.budget = budget
    self.apply = apply
    self.raster = raster
    self.didConfirm = didConfirm
    self.contentCapacityChanged = contentCapacityChanged
    budget?.observe { [weak self] in await self?.capacityDidChange() }
    admission.observeRelease { [weak self] in await self?.schedule() }
  }
  func setSettings(_ value: CaptionSettings, plane: CaptionPlane) -> (
    selection: UInt64, render: UInt64, font: UInt64
  ) {
    var config = configurations[plane] ?? Configuration()
    guard value != config.settings else {
      return (config.selection, config.render, config.font)
    }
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
    return setGeometry(.ready(target), output: output)
  }
  @discardableResult
  func setGeometry(_ value: CaptionRasterGeometry, output: CaptionOutputID = .normal) -> Bool {
    guard geometries[output] != value else { return false }
    geometries[output] = value
    targetRevisions[output, default: 0] &+= 1
    for plane in [CaptionPlane.caption, .superimpose] {
      let slot = Slot(output: output, plane: plane)
      desired[slot] = nil
      pending[slot] = nil
    }
    return true
  }
  private var normalActive = true
  func setNormalActive(_ active: Bool) {
    guard normalActive != active else { return }
    normalActive = active
    for plane in [CaptionPlane.caption, .superimpose] {
      let slot = Slot(output: .normal, plane: plane)
      desired[slot] = nil
      pending[slot] = nil
      successful[slot] = nil
      failures[slot] = nil
    }
    latestInputs[.normal] = nil
    latestFrozen = nil
  }
  func invalidate(beforeGeneration: UInt64 = .max) {
    minimumGeneration = max(minimumGeneration, beforeGeneration)
    desired = desired.filter { $0.value.scope.generation >= minimumGeneration }
    pending = pending.filter { $0.value.key.scope.generation >= minimumGeneration }
    failures = failures.filter { $0.value.key.scope.generation >= minimumGeneration }
    successful = successful.filter { $0.value.scope.generation >= minimumGeneration }
    if let input = latestFrozen, input.scope.generation < minimumGeneration {
      latestFrozen = nil
    }
    appliedOutputs = appliedOutputs.filter { $0.value.scope.generation >= minimumGeneration }
    videoRasterCache = videoRasterCache.filter {
      $0.value.key.scope.generation >= minimumGeneration
    }
    latestInputs = latestInputs.filter { $0.value.scope.generation >= minimumGeneration }
  }
  private var capacity: Capacity? { budget.map { Capacity($0.usage) } }
  private func recovered(_ failure: Failure) -> Bool {
    guard let current = capacity, let previous = failure.capacity else { return false }
    return current.improves(previous)
  }
  private func capacityDidChange() async {
    await contentCapacityChanged()
    let outputs = Set(failures.filter { recovered($0.value) }.map { $0.key.output })
    for output in [CaptionOutputID.normal, .pictureInPicture] where outputs.contains(output) {
      if output == .normal, let input = latestFrozen {
        await requestFrozen(input)
      } else if let input = latestInputs[output] {
        await request(
          timeline: input.timeline, catalog: input.catalog, at: input.time,
          scope: input.scope, output: output)
      }
    }
  }
  func request(
    timeline: CaptionTimeline?, catalog: PlaybackCatalog, at time: PlaybackTime,
    scope: CaptionScope, output: CaptionOutputID = .normal
  ) async {
    guard scope.generation >= minimumGeneration, output != .normal || normalActive else { return }
    if scope.generation > minimumGeneration { invalidate(beforeGeneration: scope.generation) }
    if output == .normal { latestFrozen = nil }
    latestInputs[output] = Input(
      timeline: timeline, catalog: catalog, time: time, scope: scope, output: output)
    for plane in [CaptionPlane.caption, .superimpose] {
      let config = configurations[plane] ?? Configuration()
      let component = config.settings.selectedComponent(in: catalog, plane: plane)
      var document: CaptionDocument?
      var failure: CaptionFailure?
      do {
        if let component {
          document = try timeline?.select(
            component: component, plane: plane, at: time, settings: config.settings,
            revision: config.selection)
        }
      } catch { failure = CaptionFailure(error) }
      if let doc = document,
        doc.source != catalog.sourceID || doc.observation != catalog.observation
          || doc.component != component || doc.plane != plane
      {
        document = nil
      }
      var state: CaptionDisplayState =
        !config.settings.visible
        ? .hidden
        : failure != nil ? .failed : document?.state ?? config.missingState(for: component)
      let geometry = geometries[output] ?? .pending
      if config.settings.visible {
        switch geometry {
        case .pending: state = .pending
        case .failed(let reason):
          state = .failed
          failure = reason
        case .ready: break
        }
      }
      let key = CaptionRequestKey(
        source: catalog.sourceID, observation: catalog.observation,
        scope: scope, epoch: time.epoch, component: component, plane: plane, output: output,
        selectionRevision: config.selection,
        renderRevision: config.render &+ (targetRevisions[output] ?? 0),
        fontRevision: config.font, documentSerial: document?.serial ?? 0,
        visible: config.settings.visible, documentState: state,
        documentEnd: document?.end ?? .invalid,
        managementRevision: document?.managementRevision ?? 0,
        nativeEpoch: document?.nativeEpoch ?? 0, storeIdentity: document?.storeIdentity)
      let slot = Slot(output: output, plane: plane)
      desired[slot] = key
      if let previous = failures[slot], previous.key == key, !recovered(previous) {
        pending[slot] = nil
        continue
      }
      if successful[slot] == key || running[slot] == key {
        pending[slot] = nil
        continue
      }
      failures[slot] = nil
      if let document, document.state == .available, config.settings.visible, failure == nil,
        case .ready(let target) = geometry
      {
        var raster = target.request
        raster.render_revision = key.renderRevision
        raster.font_revision = config.font
        pending[slot] = Request(
          key: key, document: document, time: time, fonts: config.settings.fonts,
          raster: raster)
      } else {
        pending[slot] = nil
        if failure != nil {
          failures[slot] = Failure(key: key, capacity: capacity)
          successful[slot] = nil
        } else {
          successful[slot] = key
        }
        await apply(
          CaptionRenderResult(
            key: key, document: document,
            image: nil, position: time, state: state, failure: failure))
      }
    }
    schedule()
  }
  func requestFrozen(
    _ receipt: AppliedCaptionSnapshot, identity: PresentationIdentity, scope: CaptionScope
  ) async {
    await requestFrozen(
      FrozenInput(
        planes: [
          .caption: FrozenPlane(receipt.caption),
          .superimpose: FrozenPlane(receipt.superimpose),
        ], identity: identity,
        time: receipt.position ?? identity.pts, scope: scope))
  }
  private func requestFrozen(_ input: FrozenInput) async {
    guard normalActive else { return }
    guard input.scope.generation >= minimumGeneration else { return }
    if input.scope.generation > minimumGeneration {
      invalidate(beforeGeneration: input.scope.generation)
    }
    latestFrozen = input
    latestInputs[.normal] = nil
    for plane in [CaptionPlane.caption, .superimpose] {
      guard let old = input.planes[plane] else { continue }
      let config = configurations[plane] ?? Configuration()
      let document = old.document
      var state: CaptionDisplayState =
        !config.settings.visible ? .hidden : document?.state ?? old.state
      let geometry = geometries[.normal] ?? .pending
      var geometryFailure: CaptionFailure?
      if config.settings.visible {
        switch geometry {
        case .pending: state = .pending
        case .failed(let reason):
          state = .failed
          geometryFailure = reason
        case .ready: break
        }
      }
      let key = CaptionRequestKey(
        source: input.identity.scope.sourceID,
        observation: document?.observation
          ?? .init(source: input.identity.scope.sourceID, acquisitionEpoch: 0),
        scope: input.scope, epoch: input.identity.scope.epoch, component: old.component,
        plane: plane, output: .normal, selectionRevision: old.selection,
        renderRevision: config.render &+ (targetRevisions[.normal] ?? 0),
        fontRevision: config.font,
        documentSerial: document?.serial ?? 0, visible: config.settings.visible,
        documentState: state, documentEnd: document?.end ?? .invalid,
        managementRevision: document?.managementRevision ?? 0,
        nativeEpoch: document?.nativeEpoch ?? 0, storeIdentity: document?.storeIdentity)
      let slot = Slot(output: .normal, plane: plane)
      desired[slot] = key
      if let failure = failures[slot], failure.key == key, !recovered(failure) {
        pending[slot] = nil
        continue
      }
      if successful[slot] == key || running[slot] == key {
        pending[slot] = nil
        continue
      }
      failures[slot] = nil
      if let document, document.state == .available, config.settings.visible,
        case .ready(let target) = geometry
      {
        var raster = target.request
        raster.render_revision = key.renderRevision
        raster.font_revision = key.fontRevision
        pending[slot] = Request(
          key: key, document: document, time: input.time, fonts: config.settings.fonts,
          raster: raster, frozen: true)
      } else {
        pending[slot] = nil
        successful[slot] = key
        await apply(
          CaptionRenderResult(
            key: key, document: document, image: nil, position: input.time,
            state: state, failure: geometryFailure))
      }
    }
    schedule()
  }
  private func schedule() {
    for output in [CaptionOutputID.normal, .pictureInPicture] {
      guard output != .normal || normalActive else { continue }
      for plane in [CaptionPlane.caption, .superimpose] {
        let slot = Slot(output: output, plane: plane)
        guard running.count < 2, running[slot] == nil,
          let request = pending[slot], let permit = admission.acquire()
        else { continue }
        pending[slot] = nil
        running[slot] = request.key
        let job = Job(request)
        Task { [self, job, permit] in
          let result = await perform(job)
          await completed(result, slot: slot)
          withExtendedLifetime(permit) {}
        }
      }
    }
  }
  func renderImage(document: CaptionDocument, target: CaptionTarget, fonts: CaptionFontSettings)
    async throws -> CaptionImage
  {
    guard target.isValid, fonts.isValid else { throw PlaybackFailure.invalidValue }
    try Task.checkCancellation()
    guard let permit = admission.acquire() else { throw PlaybackFailure.limit }
    defer { withExtendedLifetime(permit) {} }
    let image = try await raster(document, target.request, fonts)
    try Task.checkCancellation()
    return image
  }
  private func perform(_ job: Job) async -> CaptionRenderResult {
    defer { job.document = nil }
    do {
      guard let document = job.document else { throw PlaybackFailure.cancelled }
      let image = try await raster(document, job.raster, job.fonts)
      return CaptionRenderResult(
        key: job.key, document: document, image: image, position: job.time,
        state: .available, failure: nil, fonts: job.fonts)
    } catch {
      return CaptionRenderResult(
        key: job.key, document: job.frozen ? job.document : nil, image: nil,
        position: job.time, state: .failed, failure: CaptionFailure(error))
    }
  }
  private func completed(_ result: CaptionRenderResult, slot: Slot) async {
    if desired[slot] == result.key, slot.output != .normal || normalActive {
      if result.failure != nil {
        failures[slot] = Failure(key: result.key, capacity: capacity)
        successful[slot] = nil
      } else {
        successful[slot] = result.key
        failures[slot] = nil
      }
      await apply(result)
    }
    running[slot] = nil
    schedule()
  }

}

extension CaptionCoordinator {
  func suspendVideoOutput() {
    videoRasterCache.removeAll()
    appliedOutputs[.pictureInPicture] = nil
    latestInputs[.pictureInPicture] = nil
  }
  func information(output: CaptionOutputID, scope: CaptionScope) -> AppliedCaptionSnapshot {
    if let receipt = appliedOutputs[output], receipt.scope.generation == scope.generation {
      return receipt
    }
    return AppliedCaptionSnapshot(
      scope: scope, sequence: 0, image: nil, position: nil, output: output)
  }
  func setPictureInPictureBurned(_ value: Bool) { pictureInPictureBurned = value }
  func videoPlan(
    timeline: CaptionTimeline?, catalog: PlaybackCatalog, identity: PresentationIdentity,
    scope: CaptionScope, target: CaptionTarget
  ) -> PiPCaptionPlan {
    _ = try? setTarget(target, output: .pictureInPicture)
    let time = identity.pts
    let results = [CaptionPlane.caption, .superimpose].map { plane in
      let config = configurations[plane] ?? Configuration()
      let component = config.settings.selectedComponent(in: catalog, plane: plane)
      var document: CaptionDocument?
      var failure: CaptionFailure?
      do {
        if let component {
          document = try timeline?.select(
            component: component, plane: plane, at: time,
            settings: config.settings, revision: config.selection)
        }
      } catch { failure = CaptionFailure(error) }
      if let doc = document,
        doc.source != catalog.sourceID
          || doc.observation != catalog.observation
          || doc.nativeEpoch != identity.nativeEpoch
      {
        document = nil
      }
      let visible = config.settings.visible && pictureInPictureBurned
      let state: CaptionDisplayState =
        !visible
        ? .hidden
        : failure != nil
          ? .failed
          : document?.state ?? config.missingState(for: component)
      let key = CaptionRequestKey(
        source: catalog.sourceID, observation: catalog.observation,
        scope: scope, epoch: time.epoch, component: component, plane: plane,
        output: .pictureInPicture, selectionRevision: config.selection,
        renderRevision: config.render &+ (targetRevisions[.pictureInPicture] ?? 0),
        fontRevision: config.font, documentSerial: document?.serial ?? 0,
        visible: visible, documentState: state,
        documentEnd: document?.end ?? .invalid,
        managementRevision: document?.managementRevision ?? 0,
        nativeEpoch: document?.nativeEpoch ?? 0, storeIdentity: document?.storeIdentity)
      return CaptionRenderResult(
        key: key, document: document, image: nil,
        position: time, state: state, failure: failure, fonts: config.settings.fonts)
    }
    return PiPCaptionPlan(results: results, target: target)
  }
  func renderVideoPlan(_ plan: PiPCaptionPlan) async -> [CaptionRenderResult] {
    var results: [CaptionRenderResult] = []
    for selected in plan.results {
      guard videoKeyIsCurrent(selected.key), !Task.isCancelled else { return [] }
      if let cached = videoRasterCache[selected.key.plane], cached.key == selected.key {
        results.append(
          CaptionRenderResult(
            key: selected.key, document: selected.document,
            image: cached.image, position: selected.position, state: cached.state,
            failure: nil, fonts: cached.fonts))
        continue
      }
      guard selected.state == .available, let document = selected.document else {
        results.append(selected)
        continue
      }
      do {
        guard let permit = admission.acquire() else { throw PlaybackFailure.limit }
        var request = plan.target.request
        request.render_revision = selected.key.renderRevision
        request.font_revision = selected.key.fontRevision
        let image = try await raster(document, request, selected.fonts)
        withExtendedLifetime(permit) {}
        guard videoKeyIsCurrent(selected.key), !Task.isCancelled else { return [] }
        let result = CaptionRenderResult(
          key: selected.key, document: document, image: image,
          position: selected.position, state: .available, failure: nil, fonts: selected.fonts)
        videoRasterCache[selected.key.plane] = result
        results.append(result)
      } catch {
        results.append(
          CaptionRenderResult(
            key: selected.key, document: document, image: nil,
            position: selected.position, state: .failed, failure: CaptionFailure(error))
        )
      }
    }
    return results
  }
  private func videoKeyIsCurrent(_ key: CaptionRequestKey) -> Bool {
    let config = configurations[key.plane] ?? Configuration()
    return key.output == .pictureInPicture && key.scope.generation >= minimumGeneration
      && key.selectionRevision == config.selection && key.fontRevision == config.font
      && key.renderRevision == config.render &+ (targetRevisions[.pictureInPicture] ?? 0)
      && key.visible == (config.settings.visible && pictureInPictureBurned)
  }
  func videoResultsAreCurrent(_ results: [CaptionRenderResult]) -> Bool {
    results.count == 2 && Set(results.map { $0.key.plane }).count == 2
      && results.allSatisfy { videoKeyIsCurrent($0.key) }
  }
  @discardableResult
  func confirmApplied(_ results: [CaptionRenderResult], identity: PresentationIdentity) -> Bool {
    guard identity.sampleID != nil, videoResultsAreCurrent(results),
      results.allSatisfy({ result in
        let key = result.key
        return identity.scope.sourceID == key.source
          && identity.scope.generation == key.scope.generation
          && identity.scope.epoch == key.epoch
          && (result.document == nil
            || result.document?.nativeEpoch == identity.nativeEpoch)
      }), let first = results.first
    else { return false }
    let sequence = (appliedOutputs[.pictureInPicture]?.sequence ?? 0) &+ 1
    appliedOutputs[.pictureInPicture] = AppliedCaptionSnapshot(
      scope: first.key.scope, sequence: sequence, results: results,
      position: identity.pts, output: .pictureInPicture, identity: identity)
    didConfirm()
    return true
  }
}
struct PiPCaptionPlan: Sendable {
  let results: [CaptionRenderResult]
  let target: CaptionTarget
}
