// SPDX-License-Identifier: MPL-2.0
import Foundation

public struct InformationKinds: OptionSet, Sendable, Equatable {
  public let rawValue: UInt8
  public init(rawValue: UInt8) { self.rawValue = rawValue }
  public static let input = Self(rawValue: 1), tracks = Self(rawValue: 2),
    services = Self(rawValue: 4)
  public static let presentedProgram = Self(rawValue: 8), presentation = Self(rawValue: 16)
  public static let all: Self = [.input, .tracks, .services, .presentedProgram, .presentation]
}
public struct InformationRevisions: Sendable, Equatable {
  public let input, tracks, serviceContent, serviceState, clock, program, presentation: UInt64
  init(
    input: UInt64, tracks: UInt64, serviceContent: UInt64, serviceState: UInt64, clock: UInt64,
    program: UInt64 = 0, presentation: UInt64
  ) {
    self.input = input
    self.tracks = tracks
    self.serviceContent = serviceContent
    self.serviceState = serviceState
    self.clock = clock
    self.program = program
    self.presentation = presentation
  }
}
public struct InformationUpdate: Sendable {
  public let observation: AcquisitionIdentity?
  public let kinds: InformationKinds
  public let revisions: InformationRevisions
  public let sequence: UInt64
  public let resynchronizationRequired: Bool
  public let subscriberLimitReached: Bool
}
final class InformationUpdates: @unchecked Sendable {
  private let lock = NSLock()
  private var subscribers: [UUID: AsyncStream<InformationUpdate>.Continuation] = [:]
  private var latest: InformationUpdate?
  private var sequence: UInt64 = 0
  private var external: InformationRevisions?
  private var presentationRevision: UInt64 = 0
  func stream() -> AsyncStream<InformationUpdate> {
    let pair = AsyncStream.makeStream(
      of: InformationUpdate.self, bufferingPolicy: .bufferingNewest(1))
    let id = UUID()
    lock.withLock {
      guard subscribers.count < 8 else {
        pair.continuation.yield(
          InformationUpdate(
            observation: latest?.observation, kinds: .all,
            revisions: latest?.revisions
              ?? InformationRevisions(
                input: 0, tracks: 0, serviceContent: 0, serviceState: 0, clock: 0,
                presentation: 0), sequence: sequence,
            resynchronizationRequired: true, subscriberLimitReached: true))
        pair.continuation.finish()
        return
      }
      subscribers[id] = pair.continuation
      if let latest { pair.continuation.yield(latest) }
    }
    pair.continuation.onTermination = { [weak self] _ in self?.remove(id) }
    return pair.stream
  }
  private func remove(_ id: UUID) { lock.withLock { _ = subscribers.removeValue(forKey: id) } }
  func publish(observation: AcquisitionIdentity?, revisions: InformationRevisions) {
    lock.withLock {
      if latest?.observation == observation && external == revisions { return }
      if external?.presentation != revisions.presentation { presentationRevision &+= 1 }
      external = revisions
      emit(observation, revisions)
    }
  }
  func presentationChanged() {
    lock.withLock {
      presentationRevision &+= 1
      guard let external else { return }
      emit(latest?.observation, external)
    }
  }
  private func emit(_ observation: AcquisitionIdentity?, _ r: InformationRevisions) {
    sequence &+= 1
    let revisions = InformationRevisions(
      input: r.input, tracks: r.tracks, serviceContent: r.serviceContent,
      serviceState: r.serviceState, clock: r.clock, program: r.program,
      presentation: presentationRevision)
    let update = InformationUpdate(
      observation: observation, kinds: .all, revisions: revisions, sequence: sequence,
      resynchronizationRequired: true, subscriberLimitReached: false)
    latest = update
    for c in subscribers.values { c.yield(update) }
  }
  deinit { for c in subscribers.values { c.finish() } }
}
