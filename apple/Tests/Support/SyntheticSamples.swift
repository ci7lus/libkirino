// SPDX-License-Identifier: MPL-2.0
import AVFoundation
import CoreGraphics
import CoreText
import CoreVideo

enum SyntheticSampleError: Error { case status(OSStatus) }
enum SyntheticSamples {
  static func video(at pts: CMTime = .zero) throws -> CMSampleBuffer {
    var pixel: CVPixelBuffer?
    let attributes = [kCVPixelBufferIOSurfacePropertiesKey: [:]] as CFDictionary
    var status = CVPixelBufferCreate(nil, 64, 48, kCVPixelFormatType_32BGRA, attributes, &pixel)
    guard status == noErr, let pixel else { throw SyntheticSampleError.status(status) }
    CVPixelBufferLockBaseAddress(pixel, [])
    if let base = CVPixelBufferGetBaseAddress(pixel) {
      memset(base, 100, CVPixelBufferGetDataSize(pixel))
      let info =
        CGBitmapInfo.byteOrder32Little.rawValue | CGImageAlphaInfo.premultipliedFirst.rawValue
      if let context = CGContext(
        data: base, width: 64, height: 48, bitsPerComponent: 8,
        bytesPerRow: CVPixelBufferGetBytesPerRow(pixel), space: CGColorSpaceCreateDeviceRGB(),
        bitmapInfo: info)
      {
        let attributes =
          [kCTFontAttributeName: CTFontCreateWithName("Menlo" as CFString, 12, nil)] as CFDictionary
        let text = CFAttributedStringCreate(
          nil, String(format: "%.3f", CMTimeGetSeconds(pts)) as CFString, attributes)!
        let line = CTLineCreateWithAttributedString(text)
        context.textPosition = CGPoint(x: 2, y: 18)
        CTLineDraw(line, context)
      }
    }
    CVPixelBufferUnlockBaseAddress(pixel, [])
    var description: CMVideoFormatDescription?
    status = CMVideoFormatDescriptionCreateForImageBuffer(
      allocator: kCFAllocatorDefault, imageBuffer: pixel, formatDescriptionOut: &description)
    guard status == noErr, let description else { throw SyntheticSampleError.status(status) }
    var timing = CMSampleTimingInfo(
      duration: CMTime(value: 1, timescale: 30), presentationTimeStamp: pts,
      decodeTimeStamp: .invalid)
    var sample: CMSampleBuffer?
    status = CMSampleBufferCreateReadyWithImageBuffer(
      allocator: kCFAllocatorDefault, imageBuffer: pixel, formatDescription: description,
      sampleTiming: &timing, sampleBufferOut: &sample)
    guard status == noErr, let sample else { throw SyntheticSampleError.status(status) }
    return sample
  }
  static func audio(at pts: CMTime = .zero, frames: Int = 4800) throws -> CMSampleBuffer {
    var asbd = AudioStreamBasicDescription(
      mSampleRate: 48000, mFormatID: kAudioFormatLinearPCM,
      mFormatFlags: kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked, mBytesPerPacket: 4,
      mFramesPerPacket: 1, mBytesPerFrame: 4, mChannelsPerFrame: 1, mBitsPerChannel: 32,
      mReserved: 0)
    var description: CMAudioFormatDescription?
    var status = CMAudioFormatDescriptionCreate(
      allocator: kCFAllocatorDefault, asbd: &asbd, layoutSize: 0, layout: nil, magicCookieSize: 0,
      magicCookie: nil, extensions: nil, formatDescriptionOut: &description)
    guard status == noErr, let description else { throw SyntheticSampleError.status(status) }
    var data: CMBlockBuffer?
    status = CMBlockBufferCreateWithMemoryBlock(
      allocator: kCFAllocatorDefault, memoryBlock: nil, blockLength: frames * 4,
      blockAllocator: kCFAllocatorDefault, customBlockSource: nil, offsetToData: 0,
      dataLength: frames * 4, flags: 0, blockBufferOut: &data)
    guard status == noErr, let data else { throw SyntheticSampleError.status(status) }
    let values = (0..<frames).map { Float(sin(2 * Double.pi * 440 * Double($0) / 48000) * 0.15) }
    status = values.withUnsafeBytes {
      CMBlockBufferReplaceDataBytes(
        with: $0.baseAddress!, blockBuffer: data, offsetIntoDestination: 0, dataLength: $0.count)
    }
    guard status == noErr else { throw SyntheticSampleError.status(status) }
    var sample: CMSampleBuffer?
    status = CMAudioSampleBufferCreateReadyWithPacketDescriptions(
      allocator: kCFAllocatorDefault, dataBuffer: data, formatDescription: description,
      sampleCount: frames, presentationTimeStamp: pts, packetDescriptions: nil,
      sampleBufferOut: &sample)
    guard status == noErr, let sample else { throw SyntheticSampleError.status(status) }
    return sample
  }
}
