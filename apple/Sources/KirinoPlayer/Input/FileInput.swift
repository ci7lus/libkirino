// SPDX-License-Identifier: MPL-2.0
import Darwin
import Foundation
import KirinoAppleBridge

final class FileInput: InputDriver, @unchecked Sendable {
  private final class OpenFile {
    let descriptor: Int32
    let length: UInt64
    let witness: FileIdentityWitness
    var cursor: UInt64 = 0
    init(descriptor: Int32, length: UInt64, witness: FileIdentityWitness) {
      self.descriptor = descriptor
      self.length = length
      self.witness = witness
    }
    deinit { Darwin.close(descriptor) }
  }
  private enum State {
    case idle
    case opened(OpenFile)
    case cancelled
  }
  private let lock = NSLock()
  private let url: URL
  private var state = State.idle
  init(url: URL) { self.url = url }
  var capabilities: InputCapabilities {
    lock.withLock {
      if case .opened(let file) = state {
        return InputCapabilities(finite: true, seekable: true, length: file.length)
      }
      return InputCapabilities(finite: true, seekable: false, length: nil)
    }
  }

  var identityWitness: InputWitness {
    lock.withLock {
      if case .opened(let file) = state { return .file(file.witness) }
      return .unobserved
    }
  }
  func open() async throws -> InputCapabilities {
    if Task.isCancelled {
      cancel()
      throw InputFailure.cancelled
    }
    return try lock.withLock {
      if case .cancelled = state { throw InputFailure.cancelled }
      guard case .idle = state, url.isFileURL else { throw InputFailure.invalidRequest }
      let descriptor = url.withUnsafeFileSystemRepresentation {
        Darwin.open($0!, O_RDONLY | O_NONBLOCK | O_CLOEXEC)
      }
      guard descriptor >= 0 else { throw InputFailure.ioError }
      var info = stat()
      guard fstat(descriptor, &info) == 0, info.st_mode & S_IFMT == S_IFREG, info.st_size >= 0
      else {
        Darwin.close(descriptor)
        throw InputFailure.ioError
      }
      let witness = FileIdentityWitness(
        device: info.st_dev, inode: info.st_ino,
        byteLength: UInt64(info.st_size), modifiedSeconds: Int64(info.st_mtimespec.tv_sec),
        modifiedNanoseconds: Int64(info.st_mtimespec.tv_nsec),
        changedSeconds: Int64(info.st_ctimespec.tv_sec),
        changedNanoseconds: Int64(info.st_ctimespec.tv_nsec))
      state = .opened(
        OpenFile(descriptor: descriptor, length: UInt64(info.st_size), witness: witness))
      return InputCapabilities(finite: true, seekable: true, length: UInt64(info.st_size))
    }
  }

  func read(_ maximum: Int) -> InputRead {
    lock.withLock {
      if case .cancelled = state { return .failure(.cancelled) }
      guard case .opened(let file) = state else { return .failure(.notOpen) }
      guard maximum > 0 else { return .failure(.invalidRequest) }
      guard file.cursor < file.length else { return .end }
      var bytes = Data(count: min(maximum, 65536, Int(file.length - file.cursor)))
      let start = file.cursor
      let count = bytes.withUnsafeMutableBytes {
        pread(file.descriptor, $0.baseAddress, $0.count, off_t(start))
      }
      guard count > 0 else { return .failure(.ioError) }
      bytes.count = count
      file.cursor += UInt64(count)
      return .bytes(bytes, offset: start)
    }
  }

  func seek(_ offset: Int64, whence: KirinoSeekWhence) -> KirinoSeekResult {
    lock.withLock {
      if case .cancelled = state {
        return KirinoSeekResult(status: KIRINO_CANCELLED, actual_offset: -1)
      }
      guard case .opened(let file) = state else {
        return KirinoSeekResult(status: KIRINO_INVALID_DATA, actual_offset: -1)
      }
      guard
        let position = inputSeekPosition(
          offset, whence: whence, cursor: file.cursor, length: file.length)
      else {
        return KirinoSeekResult(status: KIRINO_INVALID_DATA, actual_offset: -1)
      }
      file.cursor = position
      return KirinoSeekResult(status: KIRINO_OK, actual_offset: Int64(position))
    }
  }
  func cancel() { lock.withLock { state = .cancelled } }
}
