// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

final class NativeDVRReader: @unchecked Sendable {
  let handle: OpaquePointer
  let scope: NativeDVRScope
  init(handle: OpaquePointer, scope: NativeDVRScope) {
    self.handle = handle
    self.scope = scope
  }
  deinit { kirino_dvr_reader_release(handle) }
}
final class DVRInput: InputDriver, @unchecked Sendable {
  private let reader: NativeDVRReader
  var recordingOriginReader: NativeDVRReader { reader }
  private let copyReservation: NativeDVRBytes
  private var source: KirinoSource { kirino_dvr_reader_source(reader.handle) }
  init(reader: NativeDVRReader) throws {
    self.reader = reader
    copyReservation = try reader.scope.reserve(4096, operation: .reader, stage: .reserve)
  }
  var capabilities: InputCapabilities {
    let source = source
    let info = source.info!(source.context)
    return .init(
      finite: info.finite, seekable: info.seekable, length: info.length_known ? info.length : nil)
  }
  func open() async throws -> InputCapabilities { capabilities }
  func read(_ maximum: Int) -> InputRead {
    guard maximum > 0 else { return .failure(.invalidRequest) }
    let count = min(maximum, 4096)
    var data = Data(count: count)
    let result = data.withUnsafeMutableBytes {
      source.read!(source.context, $0.bindMemory(to: UInt8.self).baseAddress, count)
    }
    switch result.status {
    case KIRINO_OK:
      guard result.count > 0, result.count <= data.count else { return .failure(.ioError) }
      data.removeSubrange(result.count..<data.count)
      return .bytes(data, offset: result.physical_offset)
    case KIRINO_END: return .end
    case KIRINO_AGAIN: return .control
    case KIRINO_CANCELLED: return .failure(.cancelled)
    case KIRINO_SOURCE_CHANGED: return .failure(.sourceChanged)
    case KIRINO_LIMIT: return .failure(.noMemory)
    default: return .failure(.ioError)
    }
  }
  func read(_ maximum: Int, whileWaiting: (() -> Void)?) -> InputRead {
    if let whileWaiting {
      while kirino_dvr_reader_would_wait(reader.handle) {
        whileWaiting()
        usleep(4000)
      }
    }
    return read(maximum)
  }
  func seek(_ offset: Int64, whence: KirinoSeekWhence) -> KirinoSeekResult {
    source.seek!(source.context, offset, whence)
  }
  func cancel() { source.cancel!(source.context) }
  func interrupt() { kirino_dvr_reader_interrupt(reader.handle) }
  deinit { cancel() }
}
