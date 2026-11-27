// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import XCTest

@testable import KirinoPlayer

final class MediaEvidenceHistoryTests: XCTestCase {
  private func media(
    _ kind: PlaybackTrack.Kind, offset: Int64?, pts: PlaybackTime,
    samplePTS: Int64 = 100
  ) throws -> OwnedMedia {
    var timing = CMSampleTimingInfo(
      duration: CMTime(value: 1, timescale: 1),
      presentationTimeStamp: CMTime(value: samplePTS, timescale: 1), decodeTimeStamp: .invalid)
    var sample: CMSampleBuffer?
    XCTAssertEqual(
      CMSampleBufferCreate(
        allocator: nil, dataBuffer: nil, dataReady: true,
        makeDataReadyCallback: nil, refcon: nil, formatDescription: nil, sampleCount: 1,
        sampleTimingEntryCount: 1, sampleTimingArray: &timing,
        sampleSizeEntryCount: 0, sampleSizeArray: nil, sampleBufferOut: &sample), noErr)
    let stamp = offset.map {
      MediaSourceStamp(
        .init(
          observation: .init(source: .init(value: 1), acquisition_epoch: 1),
          physical_offset: $0), workerGeneration: 2, nativeEpoch: 3, trackRevision: 1,
        pts: pts, duration: .init(value: 1, timescale: 1))
    }
    return OwnedMedia(
      sample: try XCTUnwrap(sample), kind: kind, trackID: .fixture(11),
      nativeEpoch: 3, formatID: 1, bytes: 0, sourceStamp: stamp)
  }
  private func original(
    _ history: MediaEvidenceHistory, at clock: CMTime,
    kind: PlaybackTrack.Kind
  ) -> MediaSourceStamp? {
    history.records.filter { $0.kind == kind }.compactMap(\.stamp)
      .filter { $0.pts.valid && CMTimeCompare($0.pts.cmTime, clock) <= 0 }
      .max { CMTimeCompare($0.pts.cmTime, $1.pts.cmTime) < 0 }
  }
  func testTrimKeepsTiesAndFutureSamplesPerKindInArrivalOrder() throws {
    var history = MediaEvidenceHistory(maxRecordsPerKind: 5)
    let entries: [(PlaybackTrack.Kind, Int64)] = [
      (.video, 4), (.audio, 2), (.video, 2), (.caption, 0), (.video, 1),
      (.audio, 1), (.video, 2), (.audio, 3), (.audio, 4), (.video, 3),
    ]
    for (index, entry) in entries.enumerated() {
      history.append(
        try media(entry.0, offset: Int64(index), pts: .invalid, samplePTS: entry.1),
        epoch: 1)
    }
    func offsets() -> [Int64] { history.records.compactMap { $0.stamp?.offset } }
    history.trim(at: .invalid)
    XCTAssertEqual(offsets(), Array(0..<10))
    history.trim(at: .init(value: 2, timescale: 1))
    XCTAssertEqual(offsets(), [0, 1, 2, 3, 6, 7, 8, 9])
    history.trim(at: .init(value: 2, timescale: 1))
    XCTAssertEqual(offsets(), [0, 1, 2, 3, 6, 7, 8, 9])
    history.trim(at: .init(value: 4, timescale: 1))
    XCTAssertEqual(offsets(), [0, 3, 8])
  }

  func testSelectionMatchesOriginalAcrossOrderKindsAndClocks() throws {
    let inputs: [(PlaybackTrack.Kind, Int64?, PlaybackTime, Int64)] = [
      (.video, 10, .init(value: 1, timescale: 1), 100),
      (.audio, 20, .init(value: 3, timescale: 1), -100),
      (.video, nil, .init(value: 9, timescale: 1), 0),
      (.video, 30, .init(value: 3, timescale: 1), -100),
      (.video, 40, .init(value: 6, timescale: 2), 200),
      (.video, 50, .invalid, 0),
      (.audio, 60, .init(value: 2, timescale: 1), 100),
      (.video, 70, .init(value: 2, timescale: 1), 0),
      (.video, 80, .init(value: 10, timescale: 1), -200),
    ]
    var history = MediaEvidenceHistory(maxRecordsPerKind: 20)
    let clocks: [CMTime] = [
      .init(value: -1, timescale: 1), .zero,
      .init(value: 1, timescale: 1), .init(value: 5, timescale: 2),
      .init(value: 3, timescale: 1), .init(value: 100, timescale: 1),
      .invalid, .indefinite, .positiveInfinity, .negativeInfinity,
    ]
    for count in 0...inputs.count {
      if count > 0 {
        let (kind, offset, pts, samplePTS) = inputs[count - 1]
        history.append(try media(kind, offset: offset, pts: pts, samplePTS: samplePTS), epoch: 3)
      }
      for kind in [PlaybackTrack.Kind.video, .audio, .caption] {
        for clock in clocks {
          XCTAssertEqual(
            history.sourceStamp(at: clock, kind: kind),
            original(history, at: clock, kind: kind), "prefix \(count), \(kind), \(clock)")
        }
      }
    }
    XCTAssertEqual(
      history.sourceStamp(at: CMTime(value: 3, timescale: 1), kind: .video)?.offset, 30)
    XCTAssertEqual(
      history.sourceStamp(at: CMTime(value: 5, timescale: 2), kind: .video)?.offset, 70)
    XCTAssertEqual(history.sourceStamp(at: .invalid, kind: .video)?.offset, 80)
    XCTAssertNil(history.sourceStamp(at: .negativeInfinity, kind: .video))
  }
}
