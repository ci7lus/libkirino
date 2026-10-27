// SPDX-License-Identifier: MPL-2.0
import AVFoundation
import CoreMedia
import KirinoAppleBridge

enum EnqueueResult: Equatable, Sendable { case accepted, backpressure, stale, failed }
enum PictureInPictureRecoveryImage: Sendable {
  case raw(DisplayImageSource)
  case composed(CompositedVideo)
}
enum OutputEvent: Equatable, Sendable {
  case normalVideoRequiresFlush, pictureInPictureVideoRequiresFlush
  case automaticFlush(at: CMTime?)
  case routeChanged
  case failed(
    code: Int, origin: PlaybackDiagnosticOrigin = .outputControl,
    platformError: PlaybackPlatformError? = nil)
}

enum OutputSamples {
  static func canPresentInPictureInPicture(
    _ media: OwnedMedia,
    scope: PresentationScope
  ) -> Bool {
    media.kind == .video && media.workerGeneration == scope.generation
      && media.trackID.sourceID == scope.sourceID && media.sampleID != nil
      && CMSampleBufferGetImageBuffer(media.sample) != nil
  }
  static func isMultichannel(_ sample: CMSampleBuffer) -> Bool {
    channels(sample).map { $0 > 2 } ?? false
  }
  static func layout(_ sample: CMSampleBuffer) -> TrackAudioMetadata.Layout {
    guard let channels = channels(sample) else { return .unknown }
    switch channels {
    case 1: return .mono
    case 2: return .stereo
    case 6:
      guard let format = CMSampleBufferGetFormatDescription(sample) else { return .unknown }
      var size = 0
      guard let layout = CMAudioFormatDescriptionGetChannelLayout(format, sizeOut: &size)
      else { return .other }
      let tag = layout.pointee.mChannelLayoutTag
      return [
        kAudioChannelLayoutTag_MPEG_5_1_A, kAudioChannelLayoutTag_MPEG_5_1_B,
        kAudioChannelLayoutTag_MPEG_5_1_C, kAudioChannelLayoutTag_MPEG_5_1_D,
      ].contains(tag) ? .surround51 : .other
    default: return .other
    }
  }
  private static func channels(_ sample: CMSampleBuffer) -> UInt32? {
    guard let format = CMSampleBufferGetFormatDescription(sample),
      CMFormatDescriptionGetMediaType(format) == kCMMediaType_Audio,
      let asbd = CMAudioFormatDescriptionGetStreamBasicDescription(format),
      asbd.pointee.mFormatID == kAudioFormatLinearPCM
    else { return nil }
    var bytes = 0
    guard kirino_apple_audio_copy_cost(sample, &bytes) == KIRINO_OK, bytes > 0 else {
      return nil
    }
    return asbd.pointee.mChannelsPerFrame
  }
}
