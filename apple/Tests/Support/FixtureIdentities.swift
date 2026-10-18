// SPDX-License-Identifier: MPL-2.0
@testable import KirinoPlayer

extension PlaybackTrackID {
  static func fixture(_ value: Int) -> PlaybackTrackID {
    PlaybackTrackID(sourceID: PlaybackSourceID(value: 0), value: UInt64(value) + (1 << 32))
  }
}
extension PlaybackServiceID {
  static func fixture(_ value: Int) -> PlaybackServiceID {
    PlaybackServiceID(sourceID: PlaybackSourceID(value: 0), value: UInt64(value) + (1 << 32))
  }
}
