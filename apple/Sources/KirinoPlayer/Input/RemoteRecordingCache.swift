// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

final class RemoteRecordingCache: @unchecked Sendable {
  let handle: OpaquePointer
  let identity: SourceIdentity
  init(identity: SourceIdentity, configuration: DVRConfiguration) throws {
    self.identity = identity
    var limits = try configuration.nativeLimits()
    var value: OpaquePointer?
    var detail = KirinoDVRFailureDetail()
    let result = kirino_remote_cache_create(
      identity.handle,
      UInt64(configuration.buffers.pastBufferBytes), &limits, &value, &detail)
    try checkDVRResult(result, operation: .cache, stage: .nativeCreate, detail: detail)
    guard let value else {
      throw DVRFailure.precondition(.unavailable, operation: .cache, stage: .nativeCreate)
    }
    handle = value
  }
  func feed(_ data: Data, at offset: UInt64) {
    _ = data.withUnsafeBytes {
      kirino_remote_cache_feed(
        handle, $0.bindMemory(to: UInt8.self).baseAddress, data.count, offset, nil)
    }
  }
  var retainedRange: Range<UInt64>? {
    var begin: UInt64 = 0
    var end: UInt64 = 0
    guard kirino_remote_cache_retained_range(handle, &begin, &end) else { return nil }
    return begin..<end
  }
  func copy(at offset: UInt64, maximum: Int) -> InputRead? {
    var data = Data(count: min(4096, maximum))
    let result = data.withUnsafeMutableBytes {
      kirino_remote_cache_copy(handle, offset, $0.bindMemory(to: UInt8.self).baseAddress, $0.count)
    }
    guard result.status == KIRINO_OK else { return nil }
    data.removeSubrange(result.count..<data.count)
    return .bytes(data, offset: offset)
  }
  func admit(at time: PlaybackTime) throws -> RemoteCacheReader? {
    var result = KirinoDVRReaderResult()
    let requested = KirinoTime(
      value: time.value, timescale: time.timescale, epoch: 0, valid: time.valid)
    var detail = KirinoDVRFailureDetail()
    let status = kirino_remote_cache_reader_create(handle, requested, &result, &detail)
    if status == KIRINO_LIMIT || detail.native_status == KIRINO_LIMIT { return nil }
    try checkDVRResult(status, operation: .cache, stage: .readerCreate, detail: detail)
    guard let reader = result.reader else { return nil }
    return RemoteCacheReader(handle: reader, cache: self, clock: DVRClockBinding(result.clock))
  }
  deinit { kirino_remote_cache_release(handle) }
}
final class RemoteCacheReader: @unchecked Sendable {
  let handle: OpaquePointer
  let cache: RemoteRecordingCache
  let clock: DVRClockBinding
  var source: KirinoSource { kirino_dvr_reader_source(handle) }
  init(handle: OpaquePointer, cache: RemoteRecordingCache, clock: DVRClockBinding) {
    self.handle = handle
    self.cache = cache
    self.clock = clock
  }
  func read(_ maximum: Int) -> InputRead {
    var data = Data(count: min(4096, maximum))
    let result = data.withUnsafeMutableBytes {
      source.read!(source.context, $0.bindMemory(to: UInt8.self).baseAddress, $0.count)
    }
    switch result.status {
    case KIRINO_OK:
      data.removeSubrange(result.count..<data.count)
      return .bytes(data, offset: result.physical_offset)
    case KIRINO_END: return .end
    case KIRINO_AGAIN: return .control
    case KIRINO_CANCELLED: return .failure(.cancelled)
    default: return .failure(.ioError)
    }
  }
  deinit { kirino_dvr_reader_release(handle) }
}
enum RecordingCacheAdmission: Sendable {
  case hit(OpenedRawInput, DVRClockBinding)
  case miss
}
