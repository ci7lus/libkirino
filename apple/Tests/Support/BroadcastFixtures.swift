// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

@testable import KirinoPlayer

final class BroadcastFixture {
  private(set) var analysis: OpaquePointer?
  let collector: OpaquePointer
  var packets = InformationFixture()
  private var offset: UInt64 = 0
  private(set) var inputData = Data()
  init(limits: KirinoBroadcastLimits = .init()) throws {
    var a: OpaquePointer?
    var config = KirinoAnalysisConfig()
    config.mode = KIRINO_ANALYSIS_CONTINUOUS
    try broadcastStatus(kirino_analysis_create(&config, &a))
    guard let a else { throw BroadcastAccessError.invalidRequest }
    var b: OpaquePointer?
    var limits = limits
    do {
      try broadcastStatus(kirino_broadcast_create(&limits, &b))
      guard let b else { throw BroadcastAccessError.invalidRequest }
      var request = KirinoBroadcastRequest()
      request.mask = UInt32(KIRINO_BROADCAST_CATALOG | KIRINO_BROADCAST_RESOURCES)
      try broadcastStatus(kirino_analysis_set_broadcast(a, b, &request))
      analysis = a
      collector = b
    } catch {
      if let b { kirino_broadcast_release(b) }
      kirino_analysis_destroy(a)
      throw error
    }
    try headers()
  }
  deinit {
    if let analysis { kirino_analysis_destroy(analysis) }
    kirino_broadcast_release(collector)
  }
  func closeInput() {
    if let analysis {
      kirino_analysis_destroy(analysis)
      self.analysis = nil
    }
    _ = kirino_broadcast_process(collector, 0, nil)
  }
  func control() -> BroadcastControl {
    let control = BroadcastControl(collector: NativeBroadcastCollector(retaining: collector))
    let command = control.begin(BroadcastRequest())
    control.publish(command, status: KIRINO_OK)
    return control
  }
  func beginEpoch() throws {
    guard let analysis else { throw BroadcastAccessError.disabled }
    var observation = KirinoObservationID()
    try broadcastStatus(kirino_analysis_begin_epoch(analysis, offset, &observation))
    try headers()
  }
  func configure(_ request: BroadcastRequest, control: BroadcastControl) throws {
    guard let analysis else { throw BroadcastAccessError.disabled }
    let command = control.begin(request)
    let status = request.withNative { kirino_analysis_set_broadcast(analysis, collector, &$0) }
    control.publish(command, status: status)
    try broadcastStatus(status)
    try broadcastStatus(kirino_broadcast_process(collector, 0, nil))
  }
  func headers() throws {
    packets.add(0, InformationFixture.section(0, 42, [0, 100, 0xe1, 0]))
    packets.add(
      0x100,
      InformationFixture.section(
        2, 100,
        [
          0xe1, 1, 0xf0, 0, 0x0d, 0xe1, 0x50, 0xf0, 10, 0x52, 1, 0x40, 0xfd, 5, 0, 7,
          0x1f, 0xf8, 0,
        ]))
    packets.add(0x11, InformationFixture.section(0x42, 42, [0, 7, 255, 0, 100, 255, 0x80, 0]))
    var bit = InformationFixture.section(
      0xc4, 7, [0xe0, 0, 1, 0xf0, 8, 0xd8, 0, 0xce, 4, 0x2f, 0, 2, 0])
    bit[1] |= 0x40
    bit = InformationFixture.crc(Array(bit.dropLast(4)))
    packets.add(0x24, bit)
    try flush()
  }
  func flush() throws {
    guard let analysis else { throw BroadcastAccessError.disabled }
    try broadcastStatus(packets.feed(analysis, offset: offset))
    inputData.append(packets.data)
    offset += UInt64(packets.data.count)
    packets.data.removeAll(keepingCapacity: true)
    try broadcastStatus(kirino_broadcast_process(collector, 0, nil))
  }
  static func u16(_ value: Int) -> [UInt8] {
    [UInt8(truncatingIfNeeded: value >> 8), UInt8(truncatingIfNeeded: value)]
  }
  static func u32(_ value: UInt32) -> [UInt8] {
    [
      UInt8(truncatingIfNeeded: value >> 24), UInt8(truncatingIfNeeded: value >> 16),
      UInt8(truncatingIfNeeded: value >> 8), UInt8(truncatingIfNeeded: value),
    ]
  }
  static func section(
    _ table: UInt8, message: Int, transaction: UInt32, body: [UInt8], ext: UInt16,
    version: UInt8 = 0, number: UInt8 = 0, last: UInt8 = 0
  ) -> [UInt8] {
    InformationFixture.section(
      table, ext,
      [0x11, 3] + u16(message) + u32(transaction) + [0, 0] + u16(body.count) + body,
      version: version, number: number, last: last)
  }
  struct Module {
    let id: UInt16
    let bytes: [UInt8]
    var version: UInt8 = 1
    var declaredSize: UInt32? = nil
  }
  func roster(_ modules: [Module], returnToEntryFlag: Bool? = nil) throws {
    var body =
      Self.u32(0x2000_0001) + Self.u16(2048) + [0, 0] + Self.u32(0) + Self.u32(1_000_000)
      + Self.u16(2) + Self.u16(0) + Self.u16(modules.count)
    for module in modules {
      body +=
        Self.u16(Int(module.id)) + Self.u32(module.declaredSize ?? UInt32(module.bytes.count)) + [
          module.version, 0,
        ]
    }
    let descriptor: [UInt8] = returnToEntryFlag.map { [0xf0, 1, $0 ? 0x80 : 0] } ?? []
    body += Self.u16(descriptor.count) + descriptor
    packets.add(
      0x150, Self.section(0x3b, message: 0x1002, transaction: 0x8000_0005, body: body, ext: 5)
    )
    try flush()
  }
  func removeCarousel() throws {
    packets.add(0x100, InformationFixture.section(2, 100, [0xe1, 1, 0xf0, 0], version: 1))
    try flush()
  }
  func load(_ bytes: [UInt8], version: UInt8 = 1, module: UInt16 = 7) throws {
    try roster([Module(id: module, bytes: bytes, version: version)])
    try body(bytes, version: version, module: module)
  }
  func body(_ bytes: [UInt8], version: UInt8 = 1, module: UInt16 = 7) throws {
    let block = 2048
    let blocks = (bytes.count + block - 1) / block
    for index in 0..<blocks {
      let start = index * block
      let payload = Array(bytes[start..<min(start + block, bytes.count)])
      let data = Self.u16(Int(module)) + [version, 0] + Self.u16(index) + payload
      packets.add(
        0x150,
        Self.section(
          0x3c, message: 0x1003, transaction: 0x2000_0001, body: data, ext: module,
          version: version & 31, number: UInt8(truncatingIfNeeded: index),
          last: UInt8(min(blocks - 1, 255))))
      try flush()
    }
  }
  func key(module: UInt16 = 7) throws -> KirinoModuleKey {
    var selector = KirinoModuleSelector(service_id: 100, module_id: module, component_tag: 0x40)
    var key = KirinoModuleKey()
    try broadcastStatus(kirino_broadcast_module_key(collector, &selector, &key))
    return key
  }
  func bundle(work: BroadcastWorkCounter = .init(), module: UInt16 = 7) throws
    -> NativeBroadcastBundle
  {
    var key = try key(module: module)
    var result = KirinoModuleResult()
    try broadcastStatus(kirino_broadcast_acquire_module(collector, &key, &result))
    try broadcastAccess(result.state)
    guard let bundle = result.bundle else { throw BroadcastAccessError.invalidRequest }
    return NativeBroadcastBundle(adopting: bundle, work: work)
  }
}

extension BroadcastFixture {
  func addingResources(to transport: Data) throws -> Data {
    let source = [UInt8](transport)
    var result = Data()
    var inserted = false
    for offset in stride(from: 0, to: source.count - 187, by: 188) {
      var packet = Array(source[offset..<offset + 188])
      let control = (packet[3] >> 4) & 3
      var start = 4
      if control == 3 { start += 1 + Int(packet[4]) }
      if control & 1 != 0, packet[1] & 0x40 != 0, start < 187 {
        start += 1 + Int(packet[start])
        if start + 12 < 188, packet[start] == 2 {
          let count = 3 + (Int(packet[start + 1] & 15) << 8) + Int(packet[start + 2])
          guard start + count <= 188 else { throw BroadcastAccessError.invalidRequest }
          var section = Array(packet[start..<start + count - 4])
          section += [
            0x0d, 0xe1, 0x50, 0xf0, 10, 0x52, 1, 0x40, 0xfd, 5, 0, 7, 0x1f, 0xf8, 0,
          ]
          let length = section.count + 1
          section[1] = (section[1] & 0xf0) | UInt8(length >> 8)
          section[2] = UInt8(truncatingIfNeeded: length)
          section = InformationFixture.crc(section)
          guard start + section.count <= 188 else {
            throw BroadcastAccessError.invalidRequest
          }
          packet.replaceSubrange(
            start..<188,
            with: section + Array(repeating: 255, count: 188 - start - section.count))
          result.append(contentsOf: packet)
          if !inserted {
            result.append(inputData.dropFirst(188 * 4))
            inserted = true
          }
          continue
        }
      }
      result.append(contentsOf: packet)
    }
    guard inserted else { throw BroadcastAccessError.invalidRequest }
    return result
  }
}
