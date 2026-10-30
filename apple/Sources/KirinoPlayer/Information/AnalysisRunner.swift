// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

public struct AnalysisInformation: OptionSet, Sendable, Hashable {
  public let rawValue: UInt32
  public init(rawValue: UInt32) { self.rawValue = rawValue }
  public static let input = Self(rawValue: UInt32(KIRINO_INFO_INPUT))
  public static let inventory = Self(rawValue: UInt32(KIRINO_INFO_INVENTORY))
  public static let components = Self(rawValue: UInt32(KIRINO_INFO_COMPONENTS))
  public static let services = Self(rawValue: UInt32(KIRINO_INFO_SERVICES))
  public static let events = Self(rawValue: UInt32(KIRINO_INFO_EVENTS))
  public static let broadcastTime = Self(rawValue: UInt32(KIRINO_INFO_BROADCAST_TIME))
  public static let clockMapping = Self(rawValue: UInt32(KIRINO_INFO_CLOCK_MAPPING))
  public static let tracks = Self(rawValue: UInt32(KIRINO_INFO_TRACKS))
  public static let codecHeaders = Self(rawValue: UInt32(KIRINO_INFO_CODEC_HEADERS))
  public static let duration = Self(rawValue: UInt32(KIRINO_INFO_DURATION))
  public static let applications = Self(rawValue: UInt32(KIRINO_INFO_APPLICATIONS))
  public static let rawSI = Self(rawValue: UInt32(KIRINO_INFO_RAW_SI))
  public static let resources = Self(rawValue: UInt32(KIRINO_INFO_RESOURCES))
  public static let dataEvents = Self(rawValue: UInt32(KIRINO_INFO_DATA_EVENTS))
  static let media: Self = [.tracks, .codecHeaders, .duration]
}
public struct BroadcastModuleSelector: Sendable, Hashable {
  public let serviceID, moduleID: UInt16
  public let componentTag: UInt8
  public init(serviceID: UInt16, componentTag: UInt8, moduleID: UInt16) {
    self.serviceID = serviceID
    self.componentTag = componentTag
    self.moduleID = moduleID
  }
  var native: KirinoModuleSelector {
    KirinoModuleSelector(
      service_id: serviceID, module_id: moduleID, component_tag: componentTag)
  }
}
public struct AnalysisRequest: Sendable {
  public let information: AnalysisInformation
  public let service: PlaybackServiceSelector
  public let maxInputBytes, maxReads: UInt64
  public let maxRetainedBytes, maxSnapshots: Int
  public let rawPIDs: [UInt16]
  public let modules: [BroadcastModuleSelector]
  public let maxRawSections, maxRawBytes: Int
  public let deadline: Duration
  public init(
    information: AnalysisInformation, service: PlaybackServiceSelector = .automatic,
    maxInputBytes: UInt64 = 64 * 1024 * 1024, maxReads: UInt64 = 65536,
    maxRetainedBytes: Int = 16 * 1024 * 1024, maxSnapshots: Int = 32,
    deadline: Duration = .seconds(5), rawPIDs: [UInt16] = [],
    maxRawSections: Int = 64, maxRawBytes: Int = 256 * 1024,
    modules: [BroadcastModuleSelector] = []
  ) {
    self.information = information
    self.service = service
    self.maxInputBytes = maxInputBytes
    self.maxReads = maxReads
    self.maxRetainedBytes = maxRetainedBytes
    self.maxSnapshots = maxSnapshots
    self.deadline = deadline
    self.rawPIDs = rawPIDs
    self.modules = modules
    self.maxRawSections = maxRawSections
    self.maxRawBytes = maxRawBytes
  }
  func native(milliseconds: UInt32) -> KirinoAnalysisRequest {
    var r = KirinoAnalysisRequest()
    r.information = information.rawValue
    r.selection = service.native
    r.max_input_bytes = maxInputBytes
    r.max_reads = maxReads
    r.max_retained_bytes = maxRetainedBytes
    r.max_snapshots = maxSnapshots
    r.max_milliseconds = milliseconds
    r.raw_request.max_sections = maxRawSections
    r.raw_request.max_bytes = maxRawBytes
    return r
  }
}
public enum AnalysisTermination: Sendable, Equatable {
  case satisfied, eof, byteLimit, readLimit, retainedLimit, deadline, cancelled
  case ioFailure, unsupported, invalidInput, noMemory, sourceChanged, stale
  init(_ value: KirinoAnalysisRunEnd) {
    switch value {
    case KIRINO_RUN_SATISFIED: self = .satisfied
    case KIRINO_RUN_EOF: self = .eof
    case KIRINO_RUN_BYTE_LIMIT: self = .byteLimit
    case KIRINO_RUN_READ_LIMIT: self = .readLimit
    case KIRINO_RUN_RETAIN_LIMIT: self = .retainedLimit
    case KIRINO_RUN_DEADLINE: self = .deadline
    case KIRINO_RUN_CANCELLED: self = .cancelled
    case KIRINO_RUN_UNSUPPORTED: self = .unsupported
    case KIRINO_RUN_INVALID_INPUT: self = .invalidInput
    case KIRINO_RUN_NO_MEMORY: self = .noMemory
    case KIRINO_RUN_SOURCE_CHANGED: self = .sourceChanged
    case KIRINO_RUN_STALE: self = .stale
    default: self = .ioFailure
    }
  }
}
public enum AnalysisFailure: Error, Sendable, Equatable {
  case invalidRequest
  case nativeStatus(Int32)
}
public struct InputFormatInformation: Sendable, Equatable {
  public enum Outer: UInt32, Sendable { case unknown, ts188, ts192, ts204, tlv }
  public enum Inner: UInt32, Sendable { case unknown, ts, mmt }
  public enum State: UInt32, Sendable { case unobserved, insufficient, identified, unrecognized }
  public enum End: UInt32, Sendable {
    case none, eof, byteLimit, readLimit, deadline, cancelled, ioFailure
  }
  public let sourceID: PlaybackSourceID
  public let outer: Outer
  public let inner: Inner
  public let state: State
  public let classificationEnd: End
  public let candidateMask: UInt32
  public let innerReasons, identificationProfiles, observedProfiles: UInt32
  public let hintMismatch: Bool
  public let observedBegin, observedEnd, observedBytes: UInt64
  init(_ v: KirinoInputInfo) {
    sourceID = PlaybackSourceID(value: v.source.value)
    outer = Outer(rawValue: v.outer.rawValue) ?? .unknown
    inner = Inner(rawValue: v.inner.rawValue) ?? .unknown
    state = State(rawValue: v.state.rawValue) ?? .unrecognized
    classificationEnd = End(rawValue: v.end_reason.rawValue) ?? .ioFailure
    candidateMask = v.candidate_mask
    innerReasons = v.inner_reason
    identificationProfiles = v.identification_profiles
    observedProfiles = v.observed_profiles
    hintMismatch = v.hint_mismatch
    observedBegin = v.observed_begin
    observedEnd = v.observed_end
    observedBytes = v.observed_bytes
  }
}
public final class AnalysisResult: @unchecked Sendable {
  let handle: OpaquePointer?
  public let termination: AnalysisTermination
  public let requested, available, unsupported, omitted: AnalysisInformation
  public let format: InputFormatInformation
  public let transportCapabilities: TransportCapabilitySnapshot
  public let observation: AcquisitionIdentity?
  public let selection: ServiceSelectionInformation
  public let recordingTime: RecordingTimeInformation?
  public let inputBytes, readCount: UInt64
  public let retainedBytes: Int
  public let elapsed: Duration
  public let serviceCount, eventCount, trackCount: Int
  public let broadcastTime: PlaybackTime?
  init(
    adopting handle: OpaquePointer?, request: AnalysisInformation,
    termination: AnalysisTermination? = nil, elapsed: Duration
  ) {
    self.handle = handle
    let view = handle.flatMap { kirino_analysis_result_view($0)?.pointee }
    let state = view?.state ?? KirinoAnalysisRunState()
    self.termination = termination ?? AnalysisTermination(state.end)
    requested = request
    available = AnalysisInformation(rawValue: state.satisfied)
    unsupported = AnalysisInformation(rawValue: state.unsupported)
    omitted = AnalysisInformation(rawValue: view?.omitted ?? 0)
    format = InputFormatInformation(state.format)
    transportCapabilities = TransportCapabilitySnapshot(view?.transport_capabilities ?? .init())
    observation =
      state.acquisition.observation.acquisition_epoch == 0
      ? nil : AcquisitionIdentity(state.acquisition.observation)
    selection = ServiceSelectionInformation(state.acquisition.selection)
    recordingTime =
      request.contains(.duration) && state.media_backend_started
      ? RecordingTimeInformation(state.recording_time) : nil
    inputBytes = state.source_bytes
    readCount = state.source_reads
    retainedBytes = state.retained_bytes
    self.elapsed = elapsed
    let si = view?.si.flatMap { kirino_si_snapshot_view($0)?.pointee }
    broadcastTime = si.flatMap {
      $0.broadcast_time.valid ? PlaybackTime($0.broadcast_time) : nil
    }
    serviceCount = si?.service_count ?? 0
    eventCount = si?.event_count ?? 0
    trackCount = view?.media.flatMap { kirino_media_catalog_view($0)?.pointee.track_count } ?? 0
  }
  private let informationExecutor = InformationExecutor()
  public func mmtEvidence() async -> MMTEvidenceSnapshot {
    let view = handle.flatMap { kirino_analysis_result_view($0)?.pointee }
    let summary = view?.state.acquisition ?? KirinoAcquisitionSummary()
    let native = view?.si.map { si -> NativeSIInformation in
      kirino_si_snapshot_retain(si)
      return NativeSIInformation(adopting: si)
    }
    let publication = NativeInformationPublication(
      generation: 0, summary: summary,
      format: format, time: RecordingTimeInformation(view?.state.recording_time ?? .init()),
      si: native, clock: nil, transportCapabilities: transportCapabilities)
    return await informationExecutor.mmtEvidence(publication)
  }
  public func clockInformation() async -> ClockInformationSnapshot {
    await informationExecutor.clock(self)
  }
  public func trackInformation() async -> TrackInformationSnapshot {
    await informationExecutor.tracks(self)
  }
  public func serviceInformation() async -> ServiceInformationSnapshot {
    let summary =
      handle.flatMap { kirino_analysis_result_view($0)?.pointee.state.acquisition }
      ?? KirinoAcquisitionSummary()
    guard let si = handle.flatMap({ kirino_analysis_result_view($0)?.pointee.si }) else {
      return .init(
        stamp: InformationStamp(summary),
        state: unsupported.contains(.services)
          ? .unsupported : omitted.contains(.services) ? .limited : .unobserved,
        programState: unsupported.contains(.events)
          ? .unsupported : omitted.contains(.events) ? .limited : .unobserved)
    }
    kirino_si_snapshot_retain(si)
    let native = NativeSIInformation(adopting: si)
    let state = kirino_analysis_result_view(handle!)!.pointee.state
    let publication = NativeInformationPublication(
      generation: 0, summary: state.acquisition, format: format,
      time: RecordingTimeInformation(state.recording_time), si: native, clock: nil,
      transportCapabilities: transportCapabilities)
    return await informationExecutor.services(publication)
  }
  private let broadcastExecutor = BroadcastExecutor()
  public func broadcastSnapshot() async throws -> BroadcastSnapshot {
    try await broadcastExecutor.analysisSnapshot(self)
  }
  public func module(_ key: BroadcastModuleKey) async throws -> BroadcastModuleSnapshot {
    try await broadcastExecutor.analysisModule(self, key: key)
  }
  deinit { if let handle { kirino_analysis_result_release(handle) } }
}
public enum AnalysisRunner {
  public static func run(source: PlaybackSourceContext, request: AnalysisRequest) async throws
    -> AnalysisResult
  {
    let started = ContinuousClock.now
    guard request.service.isValid else { throw AnalysisFailure.invalidRequest }
    let identity = try source.makeIdentity()
    if case .canonical(let selected) = request.service, selected.sourceID != identity.id {
      return AnalysisResult(
        adopting: nil, request: request.information,
        termination: .sourceChanged, elapsed: started.duration(to: .now))
    }
    return try await run(
      driver: source.makeDriver(), request: request, started: started,
      sourceContext: source, identity: identity)
  }
  static func run(
    driver: any InputDriver, request: AnalysisRequest,
    started: ContinuousClock.Instant = .now,
    sourceContext: PlaybackSourceContext? = nil, identity: SourceIdentity? = nil
  ) async throws -> AnalysisResult {
    guard request.service.isValid, !request.information.isEmpty,
      request.information.rawValue & ~UInt32(KIRINO_INFO_ALL) == 0,
      !request.information.contains(.resources)
        || (!request.modules.isEmpty && request.modules.count <= 256
          && Set(request.modules).count == request.modules.count),
      request.rawPIDs.count <= 64, request.rawPIDs.allSatisfy({ $0 < 0x1fff }),
      request.maxRawSections > 0, request.maxRawSections <= 64, request.maxRawBytes > 0,
      request.maxRetainedBytes >= 0, request.maxSnapshots >= 0, request.deadline > .zero,
      request.deadline <= .milliseconds(Int64(UInt32.max))
    else {
      throw AnalysisFailure.invalidRequest
    }
    let operation = AnalysisOperation(
      driver: driver, sourceContext: sourceContext, identity: identity)
    let deadline = started + request.deadline
    let timer = Task {
      do {
        try await Task.sleep(until: deadline, clock: .continuous)
        operation.cancel(.deadline)
      } catch {}
    }
    defer { timer.cancel() }
    do {
      let result = try await withTaskCancellationHandler {
        if Task.isCancelled { operation.cancel(.cancelled) }
        return try await operation.run(request, started: started, deadline: deadline)
      } onCancel: {
        operation.cancel(.cancelled)
      }
      await driver.join()
      return result
    } catch {
      driver.cancel()
      await driver.join()
      throw error
    }
  }
}
private final class AnalysisOperation: @unchecked Sendable {
  private enum Stage {
    case opening(Task<InputCapabilities, Error>?)
    case native(OpaquePointer)
    case finished
  }
  private let lock = NSLock()
  private let queue = DispatchQueue(label: "org.libkirino.analysis-runner")
  private let driver: any InputDriver
  private let sourceContext: PlaybackSourceContext?
  private let identity: SourceIdentity?
  private var stage = Stage.opening(nil)
  private var interrupted: AnalysisTermination?
  init(driver: any InputDriver, sourceContext: PlaybackSourceContext?, identity: SourceIdentity?) {
    self.driver = driver
    self.sourceContext = sourceContext
    self.identity = identity
  }
  private var reason: AnalysisTermination? { lock.withLock { interrupted } }
  func cancel(_ reason: AnalysisTermination) {
    let active = lock.withLock { () -> Bool in
      if case .finished = stage { return false }
      guard interrupted == nil else { return false }
      interrupted = reason
      switch stage {
      case .opening(let task): task?.cancel()
      case .native(let run): kirino_analysis_run_cancel(run)
      case .finished: break
      }
      return true
    }
    if active { driver.cancel() }
  }
  private func finish() -> AnalysisTermination? {
    lock.withLock {
      stage = .finished
      return interrupted
    }
  }
  func run(
    _ request: AnalysisRequest, started: ContinuousClock.Instant,
    deadline: ContinuousClock.Instant
  ) async throws -> AnalysisResult {
    defer { driver.cancel() }
    let opening = Task { [driver] in try await driver.open() }
    lock.withLock {
      stage = .opening(opening)
      if interrupted != nil { opening.cancel() }
    }
    do {
      _ = try await opening.value
      guard !Task.isCancelled else { throw InputFailure.cancelled }
      if reason == nil { try sourceContext?.accept(driver.identityWitness) }
    } catch {
      let cause =
        finish()
        ?? ((error as? InputFailure) == .sourceChanged
          ? .sourceChanged : error is CancellationError ? .cancelled : .ioFailure)
      return AnalysisResult(
        adopting: nil, request: request.information, termination: cause,
        elapsed: started.duration(to: .now))
    }
    return try await withCheckedThrowingContinuation {
      (done: CheckedContinuation<AnalysisResult, Error>) in
      queue.async { [self] in
        do {
          if ContinuousClock.now >= deadline { cancel(.deadline) }
          if let reason {
            _ = finish()
            done.resume(
              returning: AnalysisResult(
                adopting: nil, request: request.information, termination: reason,
                elapsed: started.duration(to: .now)))
            return
          }
          let remaining = ContinuousClock.now.duration(to: deadline).components
          let milliseconds: Int64
          if remaining.seconds >= Int64(UInt32.max) / 1000 {
            milliseconds = Int64(UInt32.max)
          } else {
            milliseconds =
              remaining.seconds * 1000 + remaining.attoseconds / 1_000_000_000_000_000
          }
          guard milliseconds > 0 else {
            cancel(.deadline)
            let cause = finish()
            done.resume(
              returning: AnalysisResult(
                adopting: nil, request: request.information,
                termination: cause ?? .deadline, elapsed: started.duration(to: .now)
              ))
            return
          }
          let native = try NativeInput(driver)
          var source = native.source
          var r = request.native(milliseconds: UInt32(milliseconds))
          r.identity = identity?.handle
          var raw: OpaquePointer?
          let status = request.rawPIDs.withUnsafeBufferPointer { pids in
            r.broadcast.raw_pids = pids.baseAddress
            r.broadcast.raw_pid_count = pids.count
            return request.modules.map(\.native).withUnsafeBufferPointer { modules in
              r.modules = modules.baseAddress
              r.module_count = modules.count
              return request.information.intersection(.media).isEmpty
                ? kirino_analysis_run_create(&source, &r, &raw)
                : kirino_media_analysis_run_create(&source, &r, &raw)
            }
          }
          guard status == KIRINO_OK, let run = raw else {
            throw AnalysisFailure.nativeStatus(Int32(status.rawValue))
          }
          defer {
            _ = finish()
            kirino_analysis_run_destroy(run)
            withExtendedLifetime(native) {}
          }
          lock.withLock {
            stage = .native(run)
            if interrupted != nil { kirino_analysis_run_cancel(run) }
          }
          while true {
            let status = kirino_analysis_run_step(run)
            guard status == KIRINO_OK else {
              throw AnalysisFailure.nativeStatus(Int32(status.rawValue))
            }
            var state = KirinoAnalysisRunState()
            guard kirino_analysis_run_query(run, &state) == KIRINO_OK else {
              throw AnalysisFailure.nativeStatus(Int32(KIRINO_INVALID_DATA.rawValue))
            }
            if state.end != KIRINO_RUN_ACTIVE { break }
          }
          let cause = finish()
          var result: OpaquePointer?
          let statusResult = kirino_analysis_run_result(run, &result)
          guard statusResult == KIRINO_OK, let result else {
            throw AnalysisFailure.nativeStatus(Int32(statusResult.rawValue))
          }
          done.resume(
            returning: AnalysisResult(
              adopting: result, request: request.information, termination: cause,
              elapsed: started.duration(to: .now)))
        } catch {
          _ = finish()
          done.resume(throwing: error)
        }
      }
    }
  }
}
