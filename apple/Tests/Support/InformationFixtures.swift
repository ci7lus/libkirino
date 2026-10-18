// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

@testable import KirinoPlayer

struct InformationFixture {
  var data = Data()
  var continuity: [UInt16: UInt8] = [:]
  static func crc(_ bytes: [UInt8]) -> [UInt8] {
    var crc = UInt32.max
    for byte in bytes {
      crc ^= UInt32(byte) << 24
      for _ in 0..<8 { crc = crc & 0x8000_0000 != 0 ? (crc << 1) ^ 0x04c1_1db7 : crc << 1 }
    }
    return bytes + [
      UInt8(truncatingIfNeeded: crc >> 24), UInt8(truncatingIfNeeded: crc >> 16),
      UInt8(truncatingIfNeeded: crc >> 8), UInt8(truncatingIfNeeded: crc),
    ]
  }
  static func section(
    _ table: UInt8, _ ext: UInt16, _ payload: [UInt8], version: UInt8 = 0, number: UInt8 = 0,
    last: UInt8 = 0
  ) -> [UInt8] {
    var b: [UInt8] =
      [
        table, 0xb0, 0, UInt8(ext >> 8), UInt8(truncatingIfNeeded: ext),
        0xc1 | version << 1, number, last,
      ] + payload
    let n = b.count + 1
    b[1] |= UInt8(n >> 8)
    b[2] = UInt8(truncatingIfNeeded: n)
    return crc(b)
  }
  mutating func add(_ pid: UInt16, _ section: [UInt8]) {
    var p = 0
    repeat {
      let first = p == 0
      let n = min(section.count - p, p == 0 ? 183 : 184)
      let cc = continuity[pid, default: 0]
      continuity[pid] = cc &+ 1
      var b: [UInt8] = [
        0x47, UInt8(pid >> 8) | (first ? 0x40 : 0), UInt8(truncatingIfNeeded: pid),
        0x10 | (cc & 15),
      ]
      if first { b.append(0) }
      b += section[p..<p + n]
      b += Array(repeating: 255, count: 188 - b.count)
      data.append(contentsOf: b)
      p += n
    } while p < section.count
  }
  mutating func headers() {
    add(0, Self.section(0, 42, [0, 100, 0xe1, 0]))
    add(0x100, Self.section(2, 100, [0xe1, 1, 0xf0, 0, 0x1b, 0xe1, 1, 0xf0, 3, 0x52, 1, 0x30]))
    add(
      0x11,
      Self.section(
        0x42, 42, [0, 7, 255, 0, 100, 255, 0x80, 8, 0x48, 6, 1, 0, 3, 0x0e, 65, 66]))
  }
  mutating func events(version: UInt8 = 0, empty: Bool = false, firstOnly: Bool = false) {
    let short: [UInt8] = [
      0x4d, 9, 101, 110, 103, 2, 0x0e, 69, 2, 0x0e, 84, 0x4d, 9, 106, 112, 110, 2, 0x0e, 74,
      2, 0x0e, 84,
    ]
    let ext: [UInt8] = [
      0x4e, 14, 0x11, 106, 112, 110, 6, 2, 0x0e, 72, 2, 0x0e, 66, 2, 0x0e, 98, 0x4e, 14, 0x01,
      106, 112, 110, 6, 2, 0x0e, 72, 2, 0x0e, 65, 2, 0x0e, 97,
    ]
    let descriptors = short + ext + [0x54, 4, 0x12, 0x34, 0x56, 0x78, 0xf1, 3, 1, 2, 3]
    var payload: [UInt8] = [0, 42, 0, 7, 1, 0x4e]
    if !empty {
      payload +=
        [3, 232, 0x9e, 0x8b, 9, 0, 0, 0, 0x30, 0, 0x80, UInt8(descriptors.count)]
        + descriptors
    }
    add(0x12, Self.section(0x4e, 100, payload, version: version, number: 0, last: 1))
    if !firstOnly {
      add(
        0x12,
        Self.section(
          0x4e, 100, [0, 42, 0, 7, 1, 0x4e], version: version, number: 1, last: 1))
    }
  }
  mutating func timing() {
    func pcr(_ value: UInt64) -> [UInt8] {
      var b: [UInt8] = [
        0x47, 1, 1, 0x20 | ((continuity[0x101] ?? 0) & 15), 183, 0x10,
        UInt8(truncatingIfNeeded: value >> 25), UInt8(truncatingIfNeeded: value >> 17),
        UInt8(truncatingIfNeeded: value >> 9), UInt8(truncatingIfNeeded: value >> 1),
        UInt8(truncatingIfNeeded: (value & 1) << 7) | 0x7e, 0,
      ]
      b += Array(repeating: 255, count: 188 - b.count)
      return b
    }
    data.append(contentsOf: pcr(900000))
    let pts: UInt64 = 904500
    let cc = continuity[0x101, default: 0]
    continuity[0x101] = cc &+ 1
    var pes: [UInt8] = [
      0x47, 0x41, 1, 0x10 | (cc & 15), 0, 0, 1, 0xe0, 0, 9, 0x80, 0x80, 5,
      0x21 | UInt8(truncatingIfNeeded: (pts >> 29) & 14),
      UInt8(truncatingIfNeeded: pts >> 22), UInt8(truncatingIfNeeded: (pts >> 14) & 0xfe) | 1,
      UInt8(truncatingIfNeeded: pts >> 7), UInt8(truncatingIfNeeded: (pts << 1) & 0xfe) | 1,
      0xaa,
    ]
    pes += Array(repeating: 255, count: 188 - pes.count)
    data.append(contentsOf: pes)
    add(0x14, [0x70, 0x70, 5, 0x9e, 0x8b, 9, 0, 1])
    data.append(contentsOf: pcr(909000))
  }
  mutating func feed(_ a: OpaquePointer, offset: UInt64) -> KirinoStatus {
    data.withUnsafeBytes {
      kirino_analysis_feed(a, $0.bindMemory(to: UInt8.self).baseAddress, $0.count, offset)
    }
  }
}
