// SPDX-License-Identifier: MPL-2.0
import Foundation

/// A TLV multiplex with synthetic 64×64 HEVC, 48 kHz stereo AAC-LATM and
/// independently paced application signalling. Each MPU covers 0.64 s.
struct MMTApplicationLiveFixture: Sendable {
  enum Entry: Sendable {
    case broadcast
    case http(URL)
  }
  enum Service: Int, CaseIterable, Sendable {
    case first, second

    var package: Int { 101 + rawValue }
    var mpt: Int { 0x8000 + rawValue }
    var ait: Int { 0xff02 + 2 * rawValue }
    var dt: Int { ait + 1 }
    var video: Int { 0xf300 + rawValue }
    var audio: Int { 0xf310 + rawValue }
    var data: Int { 0xf340 + rawValue }
    var component: Int { 0x1240 + rawValue }
  }

  static let baseDirectory = "bs4k/"
  static let initialPath = "ui/index.html"
  static let queryPath = "ui/index.html?lang=ja&k=%2F"
  static let html = #"<!doctype html><link rel="stylesheet" href="theme.css"><main>BS4K</main>"#
  static let css = "main{color:#245}"

  let entry: Entry
  let presentationSignals: Bool
  let unusedHTTPBase: URL?

  init(entry: Entry, unusedHTTPBase: URL? = nil, presentationSignals: Bool = false) {
    self.entry = entry
    self.presentationSignals = presentationSignals
    self.unusedHTTPBase = unusedHTTPBase
  }

  var initial: Data { packageList(sequence: 1) + media(groups: 1..<4) }

  func packageList(sequence: Int) -> Data {
    let packages = Service.allCases.flatMap { service -> [UInt8] in
      [UInt8(2)] + be16(service.package) + [0] + be16(service.mpt)
    }
    return signal(packet: 0, sequence: sequence, table(0x80, version: 1, [2] + packages + [0]))
  }

  func media(groups: Range<Int>, timingOffset: Int = 0) -> Data {
    var wire = Data()
    for mpu in groups {
      wire += programmeMap(group: mpu, timingOffset: timingOffset)
      if presentationSignals {
        let body: [UInt8] = [1, 2, 0, 1, 0, 0, 0, 100, 100, 0] + descriptor(0x8002, [0, 0, 0])
        wire += signal(
          packet: Service.first.mpt, sequence: 2 * mpu + 1, table(0x81, version: 1, body))
      }
      for frame in Self.mediaSchedule {
        for service in Service.allCases {
          if frame.audio {
            let sequence = (mpu - 1) * 30 + frame.index + 1
            wire += timedMFU(
              service.audio, sequence: sequence, mpu: mpu,
              sample: frame.index, rap: frame.index == 0, Self.audioMuxElement)
          } else {
            for (index, nal) in Self.videoNALs.enumerated() {
              let sequence = ((mpu - 1) * 16 + frame.index) * Self.videoNALs.count + index + 1
              wire += timedMFU(
                service.video, sequence: sequence, mpu: mpu,
                sample: frame.index, rap: frame.index == 0 && index == 0, be32(nal.count) + nal)
            }
          }
        }
      }
    }
    return wire
  }

  func ntp(group: Int) -> Data {
    let timestamp =
      (UInt64(100) << 32) + UInt64(group) * UInt64(57_600) * (UInt64(1) << 32) / 90_000
    var ip = [UInt8](repeating: 0, count: 96)
    ip[0] = 0x60
    ip[5] = 56
    ip[6] = 17
    ip[8] = 1
    ip[24] = 0xff
    ip[25] = 2
    ip[38] = 1
    ip[39] = 1
    ip[41] = 123
    ip[43] = 123
    ip[45] = 56
    ip[48] = 0x25
    ip[51] = 0xec
    for i in 0..<8 { ip[88 + i] = UInt8(truncatingIfNeeded: timestamp >> (56 - 8 * i)) }
    let pseudo = Array(ip[8..<40]) + [0, 0, 0, 56, 0, 0, 0, 17] + Array(ip[40...])
    var sum: UInt32 = 0
    for i in stride(from: 0, to: pseudo.count, by: 2) {
      sum += UInt32(pseudo[i]) << 8 | UInt32(pseudo[i + 1])
    }
    while sum >> 16 != 0 { sum = (sum & 0xffff) + (sum >> 16) }
    let checksum = UInt16(truncatingIfNeeded: ~sum)
    ip[46] = UInt8(checksum >> 8)
    ip[47] = UInt8(checksum & 255)
    return Data([0x7f, 2] + be16(ip.count) + ip)
  }
  func recording(groups: Range<Int>, applications: Bool = true) -> Data {
    var result = packageList(sequence: 1) + ntp(group: groups.lowerBound - 1)
    for group in groups {
      result += media(groups: group..<(group + 1))
      if applications {
        result += application(version: group, sequence: group)
        result += directory(version: group, sequence: 3 * group)
        result += resources(version: group, sequence: 3 * group + 1, mpu: group)
      }
      if presentationSignals {
        result += nptReference(sequence: group)
        result += event(group: group)
      }
      result += ntp(group: group)
    }
    return result
  }

  func programmeMap(group: Int, timingOffset: Int = 0) -> Data {
    Service.allCases.reduce(into: Data()) { $0 += mpt($1, mpu: group, timingOffset: timingOffset) }
  }

  func application(
    version: Int, sequence: Int, control: UInt8 = 1, permission: UInt8 = 0x20,
    service: Service = .first,
    descriptorPayload: [UInt8]? = [5, 0, 0x10, 1, 1, 1, 0xe1, 0xff, 0x42]
  ) -> Data {
    let protocolID: Int
    let base: String
    let path: String
    switch entry {
    case .broadcast:
      protocolID = 5
      base = Self.baseDirectory
      path = Self.initialPath
    case .http(let url):
      protocolID = 3
      base = url.absoluteString
      path = Self.queryPath
    }
    let profile = descriptorPayload.map { descriptor(0x8029, $0) } ?? []
    let transport = descriptor(0x802a, be16(protocolID) + [0x42] + string8(base) + [0])
    let location = descriptor(0x802b, Array(path.utf8))
    let permissions = descriptor(0x802c, [1, 0, permission, 0])
    let unused =
      unusedHTTPBase.map {
        descriptor(0x802a, be16(3) + [0x43] + string8($0.absoluteString) + [0])
      } ?? []
    let descriptors = profile + unused + transport + location + permissions
    let applicationID = be16(0x1234) + be32(0x0102_0304)
    let app = applicationID + [control] + be16(0xf000 | descriptors.count) + descriptors
    let body =
      be16(0x0011) + [UInt8(0xc1 | ((version & 31) << 1)), 0, 0]
      + be16(0xf000) + be16(0xf000 | app.count) + app
    return signal(
      packet: service.ait, sequence: sequence, section(0x9c, messageID: [0x80, 0, 0], body))
  }

  func directory(version: Int, sequence: Int, session: UInt8 = 0xff, service: Service = .first)
    -> Data
  {
    let body = string8(Self.baseDirectory) + [1] + be16(1) + [1] + string8("ui/") + be16(0)
    return signal(
      packet: service.dt, sequence: sequence,
      dataTable(0xa3, version: version, session: session, body))
  }

  func resources(
    version: Int, sequence: Int, mpu: Int, html: String = Self.html,
    session: UInt8 = 0xff, service: Service = .first, includeDataUnits: Bool = true,
    dataUnitCount: Int = 3
  ) -> Data {
    let page = Array(html.utf8)
    let css = Array(Self.css.utf8)
    let index =
      be16(2) + indexRecord(1, name: "index.html", mime: "text/html", size: page.count)
      + indexRecord(2, name: "theme.css", mime: "text/css", size: css.count)
    let management =
      be32(mpu) + be32(index.count + page.count + css.count) + [0xb0, 0, 0, 5, 0x80, 0x35, 2, 0, 1]
    let header = be32(9) + be16(service.component) + be32(downloadID) + [1]
    let damt = dataTable(0xa4, version: version, session: session, header + management + [0])
    var wire = signal(packet: service.dt, sequence: sequence, damt)
    guard includeDataUnits else { return wire }
    for (item, bytes) in [index, page, css].prefix(dataUnitCount).enumerated() {
      wire += dataUnit(service, sequence: 3 * mpu + item, mpu: mpu, item: item, bytes)
    }
    return wire
  }

  func unindexedResourceUnits(
    mpu: Int, startingSequence: Int, count: Int, service: Service = .first
  ) -> Data {
    (0..<count).reduce(into: Data()) { wire, index in
      wire += dataUnit(
        service, sequence: startingSequence + index, mpu: mpu, item: 100 + index, [0])
    }
  }

  func event(group: Int, tag: UInt8 = 40) -> Data {
    let mode: UInt8 = group.isMultiple(of: 2) ? 2 : 0
    let npt = (UInt64(10) << 32) + UInt64(group * 57_600 + 18_000) * (UInt64(1) << 32) / 90_000
    let body: [UInt8] = [0, 0x10, mode] + integer(Int(npt), count: 8) + [1, 7, UInt8(group), 0xa5]
    let descriptors = be16(0xf003) + be16(body.count) + body
    let header = be16(0xf001) + [UInt8(0xc1 | ((group & 31) << 1)), 0, 0]
    return signal(
      packet: tag == 40 ? 0xff10 : 0xff11, sequence: group,
      section(0xa6, messageID: [0x80, 0, 0], header + descriptors))
  }
  private func nptReference(sequence: Int) -> Data {
    let body = integer(100 << 32, count: 8) + integer(10 << 32, count: 8) + [UInt8(0x3f)]
    return signal(
      packet: 0xff11, sequence: sequence,
      section(
        0xa6, messageID: [0x80, 0, 0], be16(0xffff) + [0xc3, 0, 0] + descriptor(0x8021, body)))
  }

  private func dataUnit(_ service: Service, sequence: Int, mpu: Int, item: Int, _ bytes: [UInt8])
    -> Data
  {
    let extensionHeader = [UInt8(0), 0, 0, 8, 0x80, 2, 0, 4] + be32(downloadID)
    let unit = [UInt8(0x20), 0] + be32(mpu) + be32(item) + bytes
    return tlv(
      mmtp(service.data, sequence: sequence, flags: 2, kind: 0)
        + extensionHeader + be16(unit.count) + unit)
  }

  private func mpt(_ service: Service, mpu: Int, timingOffset: Int = 0) -> Data {
    let broadcast: Bool
    if case .broadcast = entry { broadcast = true } else { broadcast = false }
    let routes: [UInt8] =
      presentationSignals && service == .first ? [40, 0, 0xff, 0x10, 41, 0, 0xff, 0x11] : []
    let declaration =
      [UInt8(0x1f), 0x1f, (broadcast ? 0xf0 : 0xb0) | UInt8(routes.isEmpty ? 0 : 2), 0]
      + be16(service.ait)
      + (broadcast ? [0] + be16(service.dt) : []) + routes
    let program = descriptor(0x8034, declaration)
    let video =
      descriptor(0x8011, [0, 0]) + timing(mpu: mpu, ticks: 3600, count: 16, offset: timingOffset)
    let audio =
      descriptor(0x8011, [1, 0x10])
      + descriptor(0x8014, [0xf3, 3, 1, 0x10, 0x11, 0xff, 0x5f, 0x6a, 0x70, 0x6e])
      + timing(mpu: mpu, ticks: 1920, count: 30, offset: timingOffset)
    let data = descriptor(0x8011, be16(service.component)) + descriptor(0x8020, [0, 0x21])
    let media = asset(service.video, "hev1", video) + asset(service.audio, "mp4a", audio)
    let body =
      [UInt8(0xfc), 2] + be16(service.package) + be16(program.count) + program
      + [broadcast ? 3 : 2] + media + (broadcast ? asset(service.data, "aapp", data) : [])
    return signal(
      packet: service.mpt, sequence: presentationSignals ? 2 * mpu : mpu,
      table(0x20, version: 8, body))
  }

  private func timing(mpu: Int, ticks: Int, count: Int, offset: Int = 0) -> [UInt8] {
    let timescale = 90_000
    let anchor = (100 << 32) + (((((mpu - 1) * 57_600 + offset) << 32) + timescale / 2) / timescale)
    let timestamp = descriptor(0x0001, be32(mpu) + integer(anchor, count: 8))
    let header = [UInt8(3)] + be32(timescale) + be16(ticks) + be32(mpu)
    let extended = header + [0, 0, 0, UInt8(count)] + [UInt8](repeating: 0, count: 2 * count)
    return timestamp + descriptor(0x8026, extended)
  }

  private func asset(_ packet: Int, _ type: String, _ descriptors: [UInt8]) -> [UInt8] {
    let identifier = [UInt8(0), 0, 0, 0, 0, 2] + be16(packet) + Array(type.utf8)
    return identifier + [0xfe, 1, 0] + be16(packet) + be16(descriptors.count) + descriptors
  }

  private func timedMFU(
    _ packet: Int, sequence: Int, mpu: Int, sample: Int, rap: Bool, _ payload: [UInt8]
  ) -> Data {
    let unit = [UInt8(0x28), 0] + be32(mpu) + be32(0) + be32(sample) + be32(0) + [0, 0] + payload
    return tlv(
      mmtp(packet, sequence: sequence, flags: rap ? 1 : 0, kind: 0) + be16(unit.count) + unit)
  }

  private func indexRecord(_ item: Int, name: String, mime: String, size: Int) -> [UInt8] {
    be32(item) + be32(size) + [1] + string8(name) + [0] + string8(mime) + [0xff]
  }

  private func dataTable(_ id: UInt8, version: Int, session: UInt8, _ body: [UInt8]) -> [UInt8] {
    section(
      id, messageID: [0x80, 3, 0, 0, 0],
      [1, session, UInt8(0xc1 | ((version & 31) << 1)), 0, 0] + body)
  }

  private func section(_ id: UInt8, messageID: [UInt8], _ body: [UInt8]) -> [UInt8] {
    let withoutCRC = [id] + be16(0xf000 | (body.count + 4)) + body
    let crc = withoutCRC.reduce(UInt32.max) { prior, byte in
      (0..<8).reduce(prior ^ (UInt32(byte) << 24)) { value, _ in
        (value << 1) ^ (value & 0x8000_0000 != 0 ? 0x04c1_1db7 : 0)
      }
    }
    return messageID + be16(withoutCRC.count + 4) + withoutCRC + be32(Int(crc))
  }

  private func table(_ id: UInt8, version: UInt8, _ body: [UInt8]) -> [UInt8] {
    let table = [id, version] + be16(body.count) + body
    return [0, 0, 0] + be32(1 + table.count) + [0] + table
  }

  private func signal(packet: Int, sequence: Int, _ message: [UInt8]) -> Data {
    tlv(mmtp(packet, sequence: sequence, flags: 0, kind: 2) + [0, 0] + message, full: true)
  }

  private func mmtp(_ packet: Int, sequence: Int, flags: UInt8, kind: UInt8) -> [UInt8] {
    [flags, kind] + be16(packet) + be32(100 << 16) + be32(sequence)
  }

  private func tlv(_ mmtp: [UInt8], full: Bool = false) -> Data {
    let compressed = [UInt8(0), 0x10, full ? 0x60 : 0x61] + (full ? Self.ipv6 : []) + mmtp
    return Data([0x7f, 3] + be16(compressed.count) + compressed)
  }

  private func descriptor(_ tag: Int, _ body: [UInt8]) -> [UInt8] {
    be16(tag) + [UInt8(body.count)] + body
  }
  private func string8(_ value: String) -> [UInt8] { [UInt8(value.utf8.count)] + value.utf8 }
  private func be16(_ value: Int) -> [UInt8] { integer(value, count: 2) }
  private func be32(_ value: Int) -> [UInt8] { integer(value, count: 4) }
  private func integer(_ value: Int, count: Int) -> [UInt8] {
    (0..<count).reversed().map { UInt8(truncatingIfNeeded: value >> (8 * $0)) }
  }

  private let downloadID = 0x1fff_ffff
  private static let ipv6: [UInt8] = {
    var bytes = [UInt8](repeating: 0, count: 42)
    bytes[0] = 0x60
    bytes[4] = 17
    bytes[6] = 1
    bytes[22] = 0xff
    bytes.replaceSubrange(38..., with: [0x12, 0x34, 0x56, 0x78])
    return bytes
  }()
  private static let mediaSchedule =
    ((0..<16).map { (ticks: $0 * 3600, audio: false, index: $0) }
    + (0..<30).map { (ticks: $0 * 1920, audio: true, index: $0) }).sorted {
      ($0.ticks, $0.audio ? 1 : 0) < ($1.ticks, $1.audio ? 1 : 0)
    }
  // AUD followed by the synthetic VPS, SPS, PPS and IDR from hevc_fixture::main.
  private static let videoNALs =
    [[UInt8(0x46), 1]]
    + [
      "QAEMAf//AWAAAAMAkAAAAwAAAwAelZgJ",
      "QgEBAWAAAAMAkAAAAwAAAwAeoCCBBZZWaSTK8BaAgAAAAwCAAAADAIQ=",
      "RAHBcrQiQA==", "KAGvE4DmaOP//RfPx/bP",
    ].map { Array(Data(base64Encoded: $0)!) }
  // A synthetic LOAS frame with the first three bytes removed. MMT's AAC
  // depacketizer supplies that header when it extracts the AudioMuxElement.
  private static let audioMuxElement: [UInt8] = [
    0x20, 0, 0x11, 0x90, 0, 8, 0, 0x39, 0, 0, 0, 0, 0, 0, 0x70,
  ]
}
