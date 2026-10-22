// SPDX-License-Identifier: MPL-2.0
import Foundation

actor DVRHeaderGate {
  private var pending: CheckedContinuation<Void, Never>?
  private var released = false
  private(set) var calls = 0
  func headers() async -> [String: String] {
    calls += 1
    if !released { await withCheckedContinuation { pending = $0 } }
    return ["X-Open": String(calls)]
  }
  func blockNext() { released = false }
  func release() {
    released = true
    pending?.resume()
    pending = nil
  }
}

func dvrTransport() -> Data {
  var fixture = InformationFixture()
  for frame in 0..<16 {
    fixture.add(0, InformationFixture.section(0, 42, [0, 100, 0xe1, 0]))
    fixture.add(0x100, InformationFixture.section(2, 100, [0xe1, 1, 0xf0, 0, 2, 0xe1, 1, 0xf0, 0]))
    let pts = UInt64(90000 + frame * 90000)
    var pcr = [UInt8](repeating: 255, count: 188)
    pcr.replaceSubrange(
      0..<12,
      with: [
        0x47, 1, 1, 0x20 | (fixture.continuity[0x101, default: 0] & 15),
        183, 0x10, UInt8(truncatingIfNeeded: pts >> 25), UInt8(truncatingIfNeeded: pts >> 17),
        UInt8(truncatingIfNeeded: pts >> 9), UInt8(truncatingIfNeeded: pts >> 1),
        UInt8((pts & 1) << 7) | 0x7e, 0,
      ])
    fixture.data.append(contentsOf: pcr)
    let payload: [UInt8] = [
      0, 0, 1, 0xb3, 0x2d, 1, 0xe0, 0x33, 255, 255, 0xe0, 0x18,
      0, 0, 1, 0xb5, 0x14, 0x8a, 0, 1, 0, 0, 0, 0, 1, 0xb8, 0, 8, 0, 0x40,
      0, 0, 1, 0, 0, 15, 255, 0xf8, 0, 0, 1, 0xb7,
    ]
    let pes: [UInt8] =
      [
        0, 0, 1, 0xe0, 0, UInt8(8 + payload.count), 0x80, 0x80, 5,
        UInt8(0x21 | ((pts >> 29) & 14)), UInt8(truncatingIfNeeded: pts >> 22),
        UInt8(((pts >> 14) & 254) | 1), UInt8(truncatingIfNeeded: pts >> 7),
        UInt8(((pts << 1) & 254) | 1),
      ] + payload
    let cc = fixture.continuity[0x101, default: 0]
    fixture.continuity[0x101] = cc &+ 1
    var packet: [UInt8] = [0x47, 0x41, 1, 0x30 | (cc & 15), UInt8(183 - pes.count), 0]
    packet += Array(repeating: 255, count: 188 - pes.count - packet.count)
    packet += pes
    fixture.data.append(contentsOf: packet)
  }
  return fixture.data
}
