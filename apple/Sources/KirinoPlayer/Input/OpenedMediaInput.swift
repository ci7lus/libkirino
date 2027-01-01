// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

enum MediaTransport: Sendable, Equatable {
  case ts, mmt
  static let probePrefixBytes = kirino_apple_input_probe_bytes()
  init(_ info: KirinoInputInfo) throws {
    guard info.state == KIRINO_INPUT_IDENTIFIED else { throw InputFailure.unsupported }
    switch info.inner {
    case KIRINO_INNER_TS: self = .ts
    case KIRINO_INNER_MMT: self = .mmt
    default: throw InputFailure.unsupported
    }
  }
  var native: KirinoTransport { self == .ts ? KIRINO_TRANSPORT_TS : KIRINO_TRANSPORT_MMT }
}

struct MediaInputFailure: Error, @unchecked Sendable {
  let status: KirinoStatus
  let report: KirinoDemuxOpenInfo
  let raw: OpenedRawInput
  var failure: PlaybackFailure? = nil
  var phase: PlaybackOpenPhase = .inputClassification
  var platformError: PlaybackPlatformError? = nil
}

final class OpenedMediaInput: @unchecked Sendable {
  let raw: OpenedRawInput
  let native: NativeInput
  let analysis: NativeAnalysis
  let transport: MediaTransport
  let info: KirinoAppleOpenInputInfo
  private var handle: OpaquePointer?
  var driver: any InputDriver { raw.driver }
  var connection: UInt64 { raw.connection }
  var sourceID: PlaybackSourceID { raw.sourceID }
  var dvrClock: DVRClockBinding? { raw.dvrClock }

  init(raw: OpenedRawInput, prepared: PreparedSource, config: inout KirinoAppleWorkerConfig) throws
  {
    self.raw = raw
    native = try NativeInput(raw.driver)
    native.onInitializationComplete = { prepared.finishInitialization(for: raw) }
    config.initialization_context = Unmanaged.passUnretained(native).toOpaque()
    config.initialization_complete = { context in
      Unmanaged<NativeInput>.fromOpaque(context!).takeUnretainedValue().onInitializationComplete?()
    }
    var source = native.source
    var created: OpaquePointer?
    var report = KirinoDemuxOpenInfo()
    let status = kirino_apple_open_input(&source, raw.identity.handle, &config, &created, &report)
    guard status == KIRINO_OK, let created else {
      let platformError =
        status == KIRINO_IO_ERROR ? prepared.primaryHTTPInput(for: raw)?.platformError : nil
      throw MediaInputFailure(
        status: status, report: report, raw: raw, platformError: platformError)
    }
    var phase = PlaybackOpenPhase.inputClassification
    do {
      var value = KirinoAppleOpenInputInfo()
      kirino_apple_open_input_info(created, &value)
      transport = try MediaTransport(value.input)
      phase = .analysisCreate
      analysis = try prepared.mediaAnalysis(for: raw, transport: transport)
      info = value
      handle = created
    } catch let failure as PlaybackFailure {
      kirino_apple_open_input_destroy(created)
      throw MediaInputFailure(
        status: KIRINO_UNSUPPORTED, report: report, raw: raw,
        failure: failure, phase: phase)
    } catch {
      kirino_apple_open_input_destroy(created)
      if error is MediaOpenFailure { throw error }
      throw MediaOpenFailure(phase: phase, error: error)
    }
  }
  func consume(
    probe: UnsafePointer<KirinoSource>? = nil,
    probeConfig: UnsafePointer<KirinoRecordingProbeConfig>? = nil,
    worker: inout OpaquePointer?, report: inout KirinoDemuxOpenInfo,
    failure: inout KirinoAppleFailureDetail
  ) -> KirinoStatus {
    kirino_apple_worker_open_prepared(
      &handle, analysis.handle, probe, probeConfig, &worker, &report, &failure)
  }
  deinit {
    if let handle { kirino_apple_open_input_destroy(handle) }
    withExtendedLifetime(native) {}
  }
}
