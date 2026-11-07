// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

public enum PlaybackDiagnosticOrigin: Sendable, Equatable {
  case workerOpen, workerStep, outputAudio, outputVideo, outputControl, dvrInput, unknown
}
public enum PlaybackPlatformError: Sendable, Equatable {
  case nsError(domain: String, code: Int)
  case coreVideo(code: Int32)
  case osStatus(code: Int32)
}
public struct PlaybackFailureContext: Sendable, Equatable {
  public let generation: UInt64
  public let nativeStatus: Int32?
  public let metadataStatus: Int32?
  public let platformError: PlaybackPlatformError?
  public init(
    generation: UInt64, nativeStatus: Int32? = nil, metadataStatus: Int32? = nil,
    platformError: PlaybackPlatformError? = nil
  ) {
    self.generation = generation
    self.nativeStatus = nativeStatus
    self.metadataStatus = metadataStatus
    self.platformError = platformError
  }
}
extension PlaybackDiagnostic {
  init(nativeStatus: KirinoStatus, origin: PlaybackDiagnosticOrigin, generation: UInt64) {
    self.init(
      code: Int32(nativeStatus.rawValue), recoverable: false,
      limitReached: nativeStatus == KIRINO_LIMIT, origin: origin,
      context: .init(generation: generation, nativeStatus: Int32(nativeStatus.rawValue)))
  }
  static func platform(
    _ error: NSError, origin: PlaybackDiagnosticOrigin,
    generation: UInt64
  ) -> Self {
    Self(
      code: Int32(clamping: error.code), recoverable: false, limitReached: false,
      origin: origin,
      context: .init(
        generation: generation,
        platformError: .nsError(domain: error.domain, code: error.code)))
  }
  init(_ detail: KirinoAppleFailureDetail, generation: UInt64) {
    let origin: PlaybackDiagnosticOrigin
    switch detail.operation {
    case KIRINO_APPLE_FAILURE_WORKER_OPEN: origin = .workerOpen
    case KIRINO_APPLE_FAILURE_WORKER_STEP, KIRINO_APPLE_FAILURE_FRAME_CONVERSION:
      origin = .workerStep
    default: origin = .unknown
    }
    let platform: PlaybackPlatformError?
    if !detail.platform_valid {
      platform = nil
    } else if detail.platform_domain == KIRINO_APPLE_PLATFORM_CORE_VIDEO {
      platform = .coreVideo(code: detail.platform_code)
    } else if detail.platform_domain == KIRINO_APPLE_PLATFORM_OS_STATUS {
      platform = .osStatus(code: detail.platform_code)
    } else {
      platform = nil
    }
    let metadata = detail.metadata_valid ? Int32(detail.metadata_status.rawValue) : nil
    let status = detail.primary_status
    let effective =
      status == KIRINO_OK || status == KIRINO_AGAIN || status == KIRINO_END
      ? (detail.metadata_valid ? detail.metadata_status : status) : status
    self.init(
      code: Int32(effective.rawValue), recoverable: false,
      limitReached: effective == KIRINO_LIMIT, origin: origin,
      context: .init(
        generation: generation, nativeStatus: Int32(status.rawValue),
        metadataStatus: metadata, platformError: platform))
  }
}
