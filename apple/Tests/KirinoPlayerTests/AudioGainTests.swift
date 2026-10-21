// SPDX-License-Identifier: MPL-2.0
import AVFoundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class AudioGainTests: XCTestCase, @unchecked Sendable {
  static func pcm<T>(
    _ values: [T], flags: AudioFormatFlags, bits: UInt32, channels: UInt32 = 1,
    layoutTag: AudioChannelLayoutTag? = nil
  )
    throws
    -> CMSampleBuffer
  {
    var asbd = AudioStreamBasicDescription(
      mSampleRate: 48000, mFormatID: kAudioFormatLinearPCM,
      mFormatFlags: flags | kAudioFormatFlagIsPacked, mBytesPerPacket: bits / 8 * channels,
      mFramesPerPacket: 1,
      mBytesPerFrame: bits / 8 * channels, mChannelsPerFrame: channels, mBitsPerChannel: bits,
      mReserved: 0)
    var layout = AudioChannelLayout()
    layout.mChannelLayoutTag =
      layoutTag
      ?? (channels == 2 ? kAudioChannelLayoutTag_Stereo : kAudioChannelLayoutTag_Mono)
    var format: CMAudioFormatDescription?
    var status = CMAudioFormatDescriptionCreate(
      allocator: nil, asbd: &asbd, layoutSize: MemoryLayout<AudioChannelLayout>.size,
      layout: &layout, magicCookieSize: 0,
      magicCookie: nil, extensions: nil, formatDescriptionOut: &format)
    guard status == noErr, let format else { throw SyntheticSampleError.status(status) }
    var block: CMBlockBuffer?
    status = CMBlockBufferCreateWithMemoryBlock(
      allocator: nil, memoryBlock: nil, blockLength: values.count * MemoryLayout<T>.stride,
      blockAllocator: kCFAllocatorDefault, customBlockSource: nil, offsetToData: 0,
      dataLength: values.count * MemoryLayout<T>.stride, flags: 0, blockBufferOut: &block)
    guard status == noErr, let block else { throw SyntheticSampleError.status(status) }
    status = values.withUnsafeBytes {
      CMBlockBufferReplaceDataBytes(
        with: $0.baseAddress!, blockBuffer: block, offsetIntoDestination: 0,
        dataLength: $0.count)
    }
    guard status == noErr else { throw SyntheticSampleError.status(status) }
    var sample: CMSampleBuffer?
    status = CMAudioSampleBufferCreateReadyWithPacketDescriptions(
      allocator: nil, dataBuffer: block, formatDescription: format,
      sampleCount: values.count / Int(channels),
      presentationTimeStamp: CMTime(value: 7, timescale: 1), packetDescriptions: nil,
      sampleBufferOut: &sample)
    guard status == noErr, let sample else { throw SyntheticSampleError.status(status) }
    return sample
  }
  static func bytes(_ sample: CMSampleBuffer) throws -> Data {
    let block = try XCTUnwrap(CMSampleBufferGetDataBuffer(sample))
    var data = Data(count: CMBlockBufferGetDataLength(block))
    let status = data.withUnsafeMutableBytes {
      CMBlockBufferCopyDataBytes(
        block, atOffset: 0, dataLength: $0.count, destination: $0.baseAddress!)
    }
    XCTAssertEqual(status, noErr)
    return data
  }
  static func values<T>(_ sample: CMSampleBuffer, as: T.Type) throws -> [T] {
    let data = try bytes(sample)
    return data.withUnsafeBytes { buffer in
      stride(from: 0, to: buffer.count, by: MemoryLayout<T>.stride).map {
        buffer.loadUnaligned(fromByteOffset: $0, as: T.self)
      }
    }
  }
  static func gain(_ source: CMSampleBuffer, _ gain: Float, maxBytes: Int = 1 << 20) throws -> (
    CMSampleBuffer, UInt64
  ) {
    var result: Unmanaged<CMSampleBuffer>?
    var count: UInt64 = 0
    XCTAssertEqual(
      kirino_apple_audio_copy_with_gain(source, gain, maxBytes, &result, &count), KIRINO_OK)
    return (try XCTUnwrap(result).takeRetainedValue(), count)
  }
  func testFloatClipSanitizeAndOriginalMetadata() throws {
    let source = try Self.pcm(
      [Float(0.25), -0.75, .nan], flags: kAudioFormatFlagIsFloat, bits: 32)
    let original = try Self.bytes(source)
    let (copy, count) = try Self.gain(source, 2)
    XCTAssertEqual(try Self.values(copy, as: Float.self), [0.5, -1, 0])
    XCTAssertEqual(count, 1)
    XCTAssertEqual(try Self.bytes(source), original)
    XCTAssertEqual(
      CMSampleBufferGetPresentationTimeStamp(copy),
      CMSampleBufferGetPresentationTimeStamp(source))
    XCTAssertEqual(CMSampleBufferGetDuration(copy), CMSampleBufferGetDuration(source))
    XCTAssertEqual(CMSampleBufferGetNumSamples(copy), CMSampleBufferGetNumSamples(source))
    XCTAssertTrue(
      CMFormatDescriptionEqual(
        CMSampleBufferGetFormatDescription(copy)!,
        otherFormatDescription: CMSampleBufferGetFormatDescription(source)!))
    let (unity, unityCount) = try Self.gain(source, 1)
    XCTAssertEqual(try Self.values(unity, as: Float.self), [0.25, -0.75, 0])
    XCTAssertEqual(unityCount, 1)
    let (zero, _) = try Self.gain(source, 0)
    XCTAssertEqual(try Self.values(zero, as: Float.self), [0, 0, 0])
  }
  func testCopyCostIncludesEveryTimingEntryAndBoundsAllocation() throws {
    let source = try Self.pcm([Float(0.25), -0.75], flags: kAudioFormatFlagIsFloat, bits: 32)
    let timings = (0..<2).map { index in
      CMSampleTimingInfo(
        duration: CMTime(value: 1, timescale: 48000),
        presentationTimeStamp: CMTime(value: 336000 + Int64(index), timescale: 48000),
        decodeTimeStamp: .invalid)
    }
    var replacement: CMSampleBuffer?
    XCTAssertEqual(
      timings.withUnsafeBufferPointer {
        CMSampleBufferCreateCopyWithNewTiming(
          allocator: nil, sampleBuffer: source, sampleTimingEntryCount: $0.count,
          sampleTimingArray: $0.baseAddress!, sampleBufferOut: &replacement)
      }, noErr)
    let sample = try XCTUnwrap(replacement)
    var timingCount = 0
    var sizeCount = 0
    var cost = 0
    _ = CMSampleBufferGetSampleTimingInfoArray(
      sample, entryCount: 0, arrayToFill: nil, entriesNeededOut: &timingCount)
    _ = CMSampleBufferGetSampleSizeArray(
      sample, entryCount: 0, arrayToFill: nil, entriesNeededOut: &sizeCount)
    XCTAssertEqual(timingCount, 2)
    XCTAssertEqual(kirino_apple_audio_copy_cost(sample, &cost), KIRINO_OK)
    XCTAssertEqual(
      cost,
      8 + timingCount * MemoryLayout<CMSampleTimingInfo>.stride + sizeCount
        * MemoryLayout<Int>.stride)
    let original = try Self.bytes(sample)
    for gain: Float in [0, 0.5, 1, 2] {
      let copy = try Self.gain(sample, gain, maxBytes: cost).0
      XCTAssertEqual(
        CMSampleBufferGetPresentationTimeStamp(copy),
        CMSampleBufferGetPresentationTimeStamp(sample))
      XCTAssertEqual(try Self.bytes(sample), original)
      if gain != 1 {
        var output: Unmanaged<CMSampleBuffer>?
        var count: UInt64 = 0
        XCTAssertEqual(
          kirino_apple_audio_copy_with_gain(sample, gain, cost - 1, &output, &count),
          KIRINO_LIMIT)
        XCTAssertNil(output)
      }
    }
  }
  func testChannelDescriptionsAndDoublePrecisionRemainOwned() throws {
    let source = try Self.pcm(
      [Double(0.75), -0.75, 0.25, -0.25], flags: kAudioFormatFlagIsFloat, bits: 64,
      channels: 2)
    let copy = try Self.gain(source, 2).0
    XCTAssertEqual(try Self.values(copy, as: Double.self), [1, -1, 0.5, -0.5])
    let description = try XCTUnwrap(CMSampleBufferGetFormatDescription(copy))
    XCTAssertEqual(
      CMAudioFormatDescriptionGetStreamBasicDescription(description)?.pointee
        .mChannelsPerFrame, 2)
    var size = 0
    let layout = try XCTUnwrap(
      CMAudioFormatDescriptionGetChannelLayout(description, sizeOut: &size))
    XCTAssertEqual(layout.pointee.mChannelLayoutTag, kAudioChannelLayoutTag_Stereo)
    XCTAssertEqual(CMSampleBufferGetNumSamples(copy), 2)
    let unsupported = try Self.pcm(
      [Float(0.25)], flags: kAudioFormatFlagIsFloat | kAudioFormatFlagIsNonInterleaved,
      bits: 32)
    var output: Unmanaged<CMSampleBuffer>?
    var count: UInt64 = 0
    XCTAssertEqual(
      kirino_apple_audio_copy_with_gain(unsupported, 2, 1000, &output, &count),
      KIRINO_UNSUPPORTED)
    XCTAssertNil(output)
  }
  func testIntegerSaturationAndUnsignedSilence() throws {
    let signed = try Self.pcm(
      [Int16(20000), -20000], flags: kAudioFormatFlagIsSignedInteger, bits: 16)
    XCTAssertEqual(try Self.values(Self.gain(signed, 2).0, as: Int16.self), [32767, -32768])
    let wide = try Self.pcm(
      [Int32.max, Int32.min], flags: kAudioFormatFlagIsSignedInteger, bits: 32)
    XCTAssertEqual(try Self.values(Self.gain(wide, 2).0, as: Int32.self), [.max, .min])
    let unsigned = try Self.pcm([UInt8(0), 128, 255], flags: 0, bits: 8)
    XCTAssertEqual(try Self.values(Self.gain(unsigned, 0).0, as: UInt8.self), [128, 128, 128])
    XCTAssertEqual(try Self.values(Self.gain(unsigned, 2).0, as: UInt8.self), [0, 128, 255])
  }
  func testFiniteAttenuationAndInvalidGainLimits() throws {
    let source = try Self.pcm(
      [Double(1.5), -.infinity, .infinity], flags: kAudioFormatFlagIsFloat, bits: 64)
    XCTAssertEqual(try Self.values(Self.gain(source, 1).0, as: Double.self), [1.5, 0, 0])
    for gain: Float in [-0.01, 2.01, .nan, -.infinity, .infinity] {
      var result: Unmanaged<CMSampleBuffer>?
      var count: UInt64 = 99
      XCTAssertEqual(
        kirino_apple_audio_copy_with_gain(source, gain, 1000, &result, &count),
        KIRINO_INVALID_DATA)
      XCTAssertNil(result)
      XCTAssertEqual(count, 0)
    }
    var result: Unmanaged<CMSampleBuffer>?
    var count: UInt64 = 99
    XCTAssertEqual(
      kirino_apple_audio_copy_with_gain(source, 2, 1, &result, &count), KIRINO_LIMIT)
    XCTAssertNil(result)
  }
}

extension AudioGainTests {
  @OutputActor func testReplayBackpressureAndMuteUseOriginalPCMOnce() async throws {
    let backend = FakeOutput()
    backend.autoComplete = true
    let output = AppleOutput(backend: backend)
    _ = await output.flush(at: .zero, epoch: 1)
    let source = try Self.pcm([Float(0.25), -0.25], flags: kAudioFormatFlagIsFloat, bits: 32)
    let original = try Self.bytes(source)
    var accepted: [CMSampleBuffer] = []
    backend.onAudioSample = { accepted.append($0) }
    output.setVolume(2, muted: false)
    backend.audioResult = .backpressure
    XCTAssertEqual(output.enqueueAudio(source, epoch: 1), .backpressure)
    backend.audioResult = .accepted
    XCTAssertEqual(output.enqueueAudio(source, epoch: 1), .accepted)
    output.flushAudio(revision: 2)
    XCTAssertEqual(output.enqueueAudio(source, epoch: 1, revision: 2), .accepted)
    XCTAssertEqual(accepted.count, 2)
    for sample in accepted {
      XCTAssertEqual(try Self.values(sample, as: Float.self), [0.5, -0.5])
    }
    output.setVolume(0.5, muted: true)
    XCTAssertEqual(output.gain, 0.5)
    XCTAssertTrue(backend.muted)
    output.setVolume(0.5, muted: false)
    XCTAssertFalse(backend.muted)
    XCTAssertEqual(backend.savedVolume, 1)
    let flushes = backend.audioFlushCount
    XCTAssertEqual(output.enqueueAudio(source, epoch: 1, revision: 2), .accepted)
    XCTAssertEqual(try Self.values(accepted[2], as: Float.self), [0.125, -0.125])
    XCTAssertEqual(try Self.values(accepted[0], as: Float.self), [0.5, -0.5])
    XCTAssertEqual(backend.audioFlushCount, flushes)
    XCTAssertEqual(try Self.bytes(source), original)
    XCTAssertEqual(output.enqueueAudio(source, epoch: 0, revision: 2), .stale)
    XCTAssertEqual(accepted.count, 3)
    let nonfinite = try Self.pcm([Float.nan], flags: kAudioFormatFlagIsFloat, bits: 32)
    XCTAssertEqual(output.enqueueAudio(nonfinite, epoch: 1, revision: 2), .accepted)
    XCTAssertEqual(output.nonfiniteAudioSamples, 1)
  }
  @OutputActor func testQueuedGainChangeHasBoundedTimestampLead() async throws {
    let backend = FakeOutput()
    backend.autoComplete = true
    let output = AppleOutput(backend: backend)
    _ = await output.flush(at: .zero, epoch: 1)
    var accepted: [CMSampleBuffer] = []
    backend.onAudioSample = { accepted.append($0) }
    let base = try SyntheticSamples.audio(frames: 4800)
    for index in 0..<3 {
      var timing = CMSampleTimingInfo(
        duration: CMTime(value: 1, timescale: 48000),
        presentationTimeStamp: CMTime(value: Int64(index), timescale: 10),
        decodeTimeStamp: .invalid)
      var next: CMSampleBuffer?
      XCTAssertEqual(
        CMSampleBufferCreateCopyWithNewTiming(
          allocator: nil, sampleBuffer: base, sampleTimingEntryCount: 1,
          sampleTimingArray: &timing, sampleBufferOut: &next), noErr)
      XCTAssertEqual(output.enqueueAudio(try XCTUnwrap(next), epoch: 1), .accepted)
    }
    backend.currentTime = CMTime(value: 1, timescale: 20)
    output.setVolume(2, muted: false)
    var timing = CMSampleTimingInfo(
      duration: CMTime(value: 1, timescale: 48000),
      presentationTimeStamp: CMTime(value: 3, timescale: 10), decodeTimeStamp: .invalid)
    var next: CMSampleBuffer?
    XCTAssertEqual(
      CMSampleBufferCreateCopyWithNewTiming(
        allocator: nil, sampleBuffer: base, sampleTimingEntryCount: 1,
        sampleTimingArray: &timing, sampleBufferOut: &next), noErr)
    XCTAssertEqual(output.enqueueAudio(try XCTUnwrap(next), epoch: 1), .accepted)
    let lead = CMTimeGetSeconds(
      CMTimeSubtract(CMSampleBufferGetPresentationTimeStamp(accepted[3]), backend.currentTime)
    )
    XCTAssertEqual(lead, 0.25, accuracy: 0.000001)
    XCTAssertLessThanOrEqual(lead, 3 * 0.1)
    let first = try Self.values(accepted[0], as: Float.self)
    let last = try Self.values(accepted[3], as: Float.self)
    XCTAssertEqual(last[100], first[100] * 2, accuracy: 0.000001)
  }
}
