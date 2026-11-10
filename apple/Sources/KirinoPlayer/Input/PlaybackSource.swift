// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

public enum PlaybackSource: Sendable {
  case file(URL)
  case http(HTTPRequest)
}

public struct HTTPRequest: Sendable {
  public enum Kind: Sendable { case recording, live }
  public let url: URL
  public let kind: Kind
  public let headers: @Sendable () async throws -> [String: String]
  public init(
    url: URL, kind: Kind,
    headers: @escaping @Sendable () async throws -> [String: String] = { [:] }
  ) {
    self.url = url
    self.kind = kind
    self.headers = headers
  }
}

struct InputCapabilities: Equatable, Sendable {
  let finite: Bool
  let seekable: Bool
  let length: UInt64?
  var native: KirinoSourceInfo {
    KirinoSourceInfo(
      finite: finite, seekable: seekable, length_known: length != nil, length: length ?? 0)
  }
}

public enum InputFailure: String, Error, Equatable, Sendable, Codable {
  case cancelled, ioError, unsupported, invalidRequest, notOpen, noMemory, sourceChanged,
    resourceLimit
  case readerFellBehind
  var status: KirinoStatus {
    switch self {
    case .cancelled: KIRINO_CANCELLED
    case .ioError, .readerFellBehind: KIRINO_IO_ERROR
    case .unsupported: KIRINO_UNSUPPORTED
    case .noMemory: KIRINO_NO_MEMORY
    case .resourceLimit: KIRINO_LIMIT
    case .sourceChanged: KIRINO_SOURCE_CHANGED
    case .invalidRequest, .notOpen: KIRINO_INVALID_DATA
    }
  }
}

enum InputRead: Equatable, Sendable {
  case bytes(Data, offset: UInt64)
  case end
  case control
  case failure(InputFailure)
}

protocol InputDriver: AnyObject, Sendable {
  var capabilities: InputCapabilities { get }
  var identityWitness: InputWitness { get }
  func open() async throws -> InputCapabilities
  func read(_ maximum: Int) -> InputRead
  func seek(_ offset: Int64, whence: KirinoSeekWhence) -> KirinoSeekResult
  func cancel()
  func interrupt()
  func join() async
  /// A read that runs `whileWaiting` on the reading thread while the source has no data.
  func read(_ maximum: Int, whileWaiting: (() -> Void)?) -> InputRead
}

extension InputDriver {
  var identityWitness: InputWitness { .unobserved }
  func read(_ maximum: Int, whileWaiting: (() -> Void)?) -> InputRead { read(maximum) }
  func interrupt() {}
  func join() async {}
}

func inputSeekPosition(_ offset: Int64, whence: KirinoSeekWhence, cursor: UInt64, length: UInt64)
  -> UInt64?
{
  let base: UInt64
  switch whence {
  case KIRINO_SEEK_SET: base = 0
  case KIRINO_SEEK_CUR: base = cursor
  case KIRINO_SEEK_END: base = length
  default: return nil
  }
  if offset < 0 {
    let magnitude = offset.magnitude
    return magnitude <= base ? base - magnitude : nil
  }
  let (position, overflow) = base.addingReportingOverflow(UInt64(offset))
  return !overflow && position <= length && position <= UInt64(Int64.max) ? position : nil
}

private final class InputContext: @unchecked Sendable {
  let driver: any InputDriver
  var control: (() -> Void)?
  var whileWaiting: (() -> Void)?
  init(_ driver: any InputDriver) { self.driver = driver }
}

final class NativeInput: @unchecked Sendable {
  var onInitializationComplete: (() -> Void)?
  private let context: InputContext
  var onControl: (() -> Void)? {
    get { context.control }
    set { context.control = newValue }
  }
  var whileWaiting: (() -> Void)? {
    get { context.whileWaiting }
    set { context.whileWaiting = newValue }
  }
  private let handle: OpaquePointer
  var source: KirinoSource { kirino_apple_input_source(handle) }

  init(_ driver: any InputDriver) throws {
    let context = InputContext(driver)
    self.context = context
    let callbacks = KirinoSource(
      context: Unmanaged.passUnretained(context).toOpaque(),
      info: { p in
        Unmanaged<InputContext>.fromOpaque(p!).takeUnretainedValue().driver.capabilities
          .native
      },
      read: { p, bytes, count in
        guard let bytes, count > 0 else {
          return KirinoReadResult(
            status: KIRINO_INVALID_DATA, count: 0, physical_offset: 0)
        }
        let context = Unmanaged<InputContext>.fromOpaque(p!).takeUnretainedValue()
        let driver = context.driver
        while true {
          switch driver.read(min(count, 65536), whileWaiting: context.whileWaiting) {
          case .bytes(let data, let offset):
            data.copyBytes(to: bytes, count: data.count)
            return KirinoReadResult(
              status: KIRINO_OK, count: data.count, physical_offset: offset)
          case .control:
            Unmanaged<InputContext>.fromOpaque(p!).takeUnretainedValue().control?()
            continue
          case .end:
            return KirinoReadResult(status: KIRINO_END, count: 0, physical_offset: 0)
          case .failure(let error):
            return KirinoReadResult(status: error.status, count: 0, physical_offset: 0)
          }
        }
      },
      seek: { p, offset, whence in
        Unmanaged<InputContext>.fromOpaque(p!).takeUnretainedValue().driver.seek(
          offset, whence: whence)
      },
      cancel: { p in
        Unmanaged<InputContext>.fromOpaque(p!).takeUnretainedValue().driver.cancel()
      },
      retain: { p in _ = Unmanaged<InputContext>.fromOpaque(p!).retain() },
      release: { p in Unmanaged<InputContext>.fromOpaque(p!).release() })
    guard let created = kirino_apple_input_create(callbacks) else {
      throw MediaOpenFailure(
        phase: .inputBridge, error: InputFailure.noMemory,
        nativeStatus: KIRINO_NO_MEMORY)
    }
    handle = created
    withExtendedLifetime(context) {}
  }
  deinit { kirino_apple_input_release(handle) }
}
