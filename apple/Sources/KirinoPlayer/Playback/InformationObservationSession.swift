// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

final class InformationInvalidations: @unchecked Sendable {
  private let lock = NSLock()
  private var serial: UInt64 = 0
  private var continuation: AsyncStream<Void>.Continuation?
  var changes: AsyncStream<Void> {
    let pair = AsyncStream.makeStream(of: Void.self, bufferingPolicy: .bufferingNewest(1))
    let previous = lock.withLock {
      let old = continuation
      continuation = pair.continuation
      return old
    }
    previous?.finish()
    return pair.stream
  }
  deinit { continuation?.finish() }
  var revision: UInt64 { lock.withLock { serial } }
  func signal() {
    let target = lock.withLock {
      serial &+= 1
      return continuation
    }
    target?.yield(())
  }
}

public struct InformationWorkStatistics: Sendable, Codable, Equatable {
  public internal(set) var deliveries: UInt64 = 0
  public internal(set) var committedValues: UInt64 = 0
  public internal(set) var suppressedValues: UInt64 = 0
  public internal(set) var serviceMaterializations: UInt64 = 0
  public internal(set) var programProjections: UInt64 = 0
}

struct InformationObservationSignature: Sendable, Equatable {
  let scope: InformationScope
  let state: PlaybackState
  let input, tracks, content, acquisition, clock, history, caption: UInt64
  let displayed: PlaybackTime?
  let materialization: UInt8
}
extension InformationObservationSignature {
  func differsOnlyInDisplayed(from other: Self) -> Bool {
    displayed != other.displayed && scope == other.scope && state == other.state
      && input == other.input && tracks == other.tracks && content == other.content
      && acquisition == other.acquisition && clock == other.clock && history == other.history
      && caption == other.caption && materialization == other.materialization
  }
}
/// Limits reconciliation caused only by a newly displayed frame. Each displayed frame
/// changes the signature, but presented-program boundaries need no frame precision, and
/// caption, SI and clock changes still reconcile immediately.
struct PresentationInformationGate {
  static let interval: Duration = .milliseconds(250)
  private var reconciledAt: ContinuousClock.Instant?
  /// Returns nil when reconciliation may start now, or the delay before it may.
  mutating func delay(
    _ signature: InformationObservationSignature, after last: InformationObservationSignature?,
    now: ContinuousClock.Instant
  ) -> Duration? {
    if let last, let reconciledAt, signature.differsOnlyInDisplayed(from: last) {
      let elapsed = now - reconciledAt
      if elapsed < Self.interval { return Self.interval - elapsed }
    }
    reconciledAt = now
    return nil
  }
}
struct InformationObservationInputs: Sendable {
  let signature: InformationObservationSignature
  let publication: NativeInformationPublication?
  let input: InputInformationSnapshot
  let tracks: TrackInformationSnapshot
  let service: PlaybackServiceID?
  let frozenPublication: NativeInformationPublication?
  let frozenService: PlaybackServiceID?
  let frozenProgram: PresentedProgramInformation?
}

extension PlaybackSession {
  public func observeInformation(_ interests: Set<InformationInterest>) async throws
    -> InformationObservation
  {
    if interests.contains(.progress), !informationObservations.interests.contains(.progress) {
      positionPublication = PositionPublication()
    }
    let scope = observationSignature().scope
    let id = try informationObservations.register(interests: interests, scope: scope)
    if informationInvalidationConsumer == nil {
      let changes = observationExecutor.invalidations.changes
      informationInvalidationConsumer = Task { [weak self] in
        for await _ in changes {
          guard !Task.isCancelled else { return }
          await self?.informationChanged(force: true)
        }
      }
    }
    informationChanged(force: true)
    return InformationObservation(
      next: { [weak self] in
        try await withCheckedThrowingContinuation { continuation in
          Task { [weak self] in
            guard let self else {
              continuation.resume(returning: nil)
              return
            }
            await self.installInformationWaiter(id: id, waiter: continuation)
          }
        }
      }, cancel: { [weak self] in await self?.cancelInformation(id: id) })
  }
  private func installInformationWaiter(
    id: UUID,
    waiter: CheckedContinuation<InformationDelivery?, Error>
  ) {
    do { try informationObservations.park(id: id, waiter: waiter) } catch {
      waiter.resume(throwing: error)
    }
  }
  func cancelInformation(id: UUID) {
    informationObservations.cancel(id: id)
    if informationObservations.count == 0 {
      informationReconciliation?.cancel()
      informationReconciliation = nil
      informationJob = nil
      informationPresentationRetry?.cancel()
      informationPresentationRetry = nil
      informationInvalidationConsumer?.cancel()
      informationInvalidationConsumer = nil
      informationLastSignature = nil
    }
  }
  func informationProgressChanged(_ position: PlaybackPositionSnapshot, immediate: Bool = false) {
    guard informationObservations.count > 0 else { return }
    if informationObservations.interests.contains(.progress),
      let value = positionPublication.consider(position, now: .now, immediate: immediate)
    {
      informationObservations.commit(
        scope: observationSignature().scope, values: [.progress(value)])
    }
    informationChanged()
  }
  func informationChanged(force: Bool = false) {
    guard informationObservations.count > 0 else { return }
    let signature = observationSignature()
    guard force || signature != informationLastSignature else { return }
    if !force,
      let delay = informationPresentationGate.delay(
        signature, after: informationLastSignature, now: .now)
    {
      guard informationPresentationRetry == nil else { return }
      informationPresentationRetry = Task { [weak self] in
        try? await Task.sleep(for: delay)
        guard !Task.isCancelled else { return }
        await self?.retryPresentationInformation()
      }
      return
    }
    if force || signature.materialization != informationLastSignature?.materialization {
      requestObservationInformationRetry()
    }
    informationLastSignature = signature
    informationDirty = true
    guard informationReconciliation == nil else { return }
    let job = UUID()
    informationJob = job
    informationReconciliation = Task { [weak self] in await self?.reconcileInformation(job: job) }
  }
  private func retryPresentationInformation() {
    informationPresentationRetry = nil
    informationChanged()
  }
  private func reconcileInformation(job: UUID) async {
    while informationDirty && !Task.isCancelled && informationObservations.count > 0 {
      informationDirty = false
      let wanted = informationObservations.interests
      let inputs = observationInputs()
      let scope = inputs.signature.scope
      var values: [InformationValue] = []
      if wanted.contains(.input) { values.append(.input(SemanticInformation.input(inputs.input))) }
      if wanted.contains(.tracks) {
        values.append(
          .tracks(
            await observationExecutor.trackContent(inputs.tracks, publication: inputs.publication)))
      }
      if wanted.contains(.acquisitionDetails) {
        values.append(
          .acquisitionDetails(
            SemanticInformation.acquisition(inputs.publication?.summary ?? .init())))
      }
      if wanted.contains(.services) {
        values.append(.services(await observationExecutor.serviceContent(inputs.publication)))
      }
      let needsNormal = wanted.contains(.presentedProgram) || wanted.contains(.caption(.normal))
      if needsNormal {
        let (receipt, proof) = await observationPresentation()
        if wanted.contains(.presentedProgram) {
          let publication = receipt.frozen ? inputs.frozenPublication : inputs.publication
          let service = receipt.frozen ? inputs.frozenService : inputs.service
          let raw: PresentedProgramInformation
          if receipt.frozen, let frozen = inputs.frozenProgram, frozen.reason != .limit {
            raw = frozen
          } else {
            raw = await observationExecutor.project(
              proof, identity: receipt.identity,
              publication: publication, service: service, at: receipt.position)
          }
          values.append(.presentedProgram(SemanticInformation.program(raw, frozen: receipt.frozen)))
        }
        if wanted.contains(.caption(.normal)) {
          let caption = observationCurrentCaption
          values.append(
            .caption(
              .normal,
              SemanticInformation.caption(
                caption, output: .normal,
                frozen: observationNormalCaptionFrozen)))
        }
      }
      if wanted.contains(.caption(.pictureInPicture)) {
        let receipt = await observationPiPCaption()
        values.append(
          .caption(
            .pictureInPicture,
            SemanticInformation.caption(
              receipt.caption, output: .pictureInPicture, frozen: receipt.frozen)))
      }
      if wanted.contains(.captionContent) {
        values.append(.captionContent(await captionContent()))
      }
      let latest = observationSignature()
      guard !Task.isCancelled, latest.scope == scope,
        latest.tracks == inputs.signature.tracks, latest.state == inputs.signature.state,
        latest.input == inputs.signature.input, latest.content == inputs.signature.content
      else {
        informationDirty = informationObservations.count > 0
        continue
      }
      if wanted.contains(.progress) {
        let value =
          positionPublication.consider(observationPosition, now: .now)
          ?? positionPublication.current!
        values.append(.progress(value))
      }
      informationObservations.commit(scope: scope, values: values)
    }
    if informationJob == job {
      informationReconciliation = nil
      informationJob = nil
    }
  }
  public var informationWorkStatistics: InformationWorkStatistics {
    get async {
      var result = await observationExecutor.workStatistics
      result.deliveries = informationObservations.deliveries
      result.committedValues = informationObservations.committedValues
      result.suppressedValues = informationObservations.suppressedValues
      return result
    }
  }
}
