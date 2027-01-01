// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import KirinoAppleBridge

struct PlaybackMonitorInterval: Sendable {
  let milliseconds: Int
  var protectsVideoDeadline = false
}

struct PlaybackLimits: Sendable {
  let maxCaptionDocumentBytes, maxCaptionSnapshots, maxCaptionImageBytes, maxCaptionImages: Int
  let maxPiPInFlight = 2
  let maxPiPPending = 1
  let maxPiPYUVBytes = 2 * Int(kirino_video_default_limits().max_image_bytes)
  /// Pooled 8-bit buffers mapped for an SDR screen: ten at 4K, seven at 8K.
  let maxSDRDisplayBytes: Int
  let maxPiPRetainedFrames = 8
  let maxCaptionGPUBytes = 128 * 1024 * 1024
  let maxMediaBytes: Int
  /// Shared native video storage for one session: decoder backing,
  /// conversion and every retained copy. This is the memory bound.
  /// The pending total admits two 8K image envelopes per lane and retained
  /// output three; neither is scaled to the stream. A 10-bit 8K frame is
  /// smaller than an envelope, so output retains four of them: the displayed
  /// frame and three ahead, which real-time 8K presentation needs. Pending
  /// video is also limited to 31 frames and retained history to 256, so they
  /// hold about ten and sixteen 10-bit 4K frames, and history up to about 128
  /// 8-bit 1080 frames; all are charged here.
  let maxVideoBytes: Int
  let maxPendingMedia = 32
  var pendingBytesPerKind: Int { maxPendingBytes / 2 }
  func pendingCount(_ kind: PlaybackTrack.Kind) -> Int { kind == .audio ? 127 : 31 }
  let maxPendingBytes: Int
  let inputBufferBytes = 64 * 1024
  // BS8K MMT carries about 8 MB/s and repeats its TLV context about every
  // 4.2 MB; preparation covers a lost context plus demux initialization.
  let maxPrepareBytes: UInt64 = 32 * 1024 * 1024
  let maxRecoveryBytes: UInt64
  /// Compressed video the decoder may take after damage before a frame comes
  /// out. High-bitrate video needs several megabytes to reach the next random
  /// access point, and more when that one is damaged too.
  let maxVideoRecoveryBytes: UInt64
  let maxPrepareMilliseconds: UInt32
  let maxRecoveryMilliseconds: UInt32
  /// How long the audio renderer may refuse audio the buffering clock has passed.
  let maxLateAudioRefusalMilliseconds: UInt32
  /// Compressed packets the native worker queues per kind. The bridge accepts
  /// at most its own defaults, 64 MiB video, 8 MiB audio and 4096 packets.
  let maxVideoPacketBytes: Int
  let maxAudioPacketBytes: Int
  let maxPacketCount: Int
  let maxKDFrames = 8
  let maxKDBytes = 128 * 1024 * 1024
  var monitorMilliseconds = 10
  /// Steady playback is also pumped by every delivered media unit and the output keeps
  /// a lead of many frames, so the monitor only needs about one 29.97 Hz frame period.
  var steadyMonitorMilliseconds = 33
  /// A backpressured renderer can accept just one field on its next wake.
  /// Retry sooner while queued video has at most two monitor periods of headroom.
  func steadyMonitorInterval(videoLead: CMTime, rate: Double) -> PlaybackMonitorInterval {
    guard videoLead.isNumeric, rate > 0 else {
      return PlaybackMonitorInterval(milliseconds: steadyMonitorMilliseconds)
    }
    let leadMilliseconds = videoLead.seconds * 1000 / rate
    let retrySoon = leadMilliseconds <= Double(steadyMonitorMilliseconds * 2)
    // An occluded macOS window can delay a wake by two more frame periods.
    // Protect the last long wait too, before switching to short retries.
    return PlaybackMonitorInterval(
      milliseconds: retrySoon ? monitorMilliseconds : steadyMonitorMilliseconds,
      protectsVideoDeadline: leadMilliseconds <= Double(steadyMonitorMilliseconds * 3))
  }
  /// How long a full audio renderer may drain before it is asked again. On iOS each
  /// question is a round trip to the media server.
  let audioRefusalPause = Duration.milliseconds(100)
  /// Audio may wait only while this much is still ahead of the clock.
  let audioWaitLeadMilliseconds = 250
  func audioCanWait(lead: CMTime, rate: Double) -> Bool {
    guard lead.isNumeric, rate > 0 else { return false }
    return lead.seconds * 1000 / rate >= Double(audioWaitLeadMilliseconds)
  }
  /// Steady pumping may reuse the displayed-frame copy for one display refresh.
  let steadyDisplayedReuse = Duration.milliseconds(16)
  /// How far behind the clock the renderer may still put a frame on screen.
  let maxDisplayLag = CMTime(value: 1, timescale: 5)
  let maxRetainedOutputFrames: Int
  let maxRetainedOutputBytes: Int
  let seekPrerollMilliseconds: UInt32 = 2000
  /// An MMT time seek starts this far before the time at its estimated byte
  /// position, so that an estimate error rarely starts it after the time.
  var mmtSeekBackoffMilliseconds: Int64 = 3000
  /// An MMT time seek that lands this much after the time is estimated once
  /// more from where it landed.
  let mmtSeekRetryLatenessMilliseconds: Int64 = 1000
  init(connectionTimeout: Duration) {
    precondition(
      connectionTimeout >= .milliseconds(1)
        && connectionTimeout <= .milliseconds(Int64(UInt32.max)))
    let parts = connectionTimeout.components
    let milliseconds =
      parts.seconds * 1000
      + parts.attoseconds / 1_000_000_000_000_000
      + (parts.attoseconds % 1_000_000_000_000_000 == 0 ? 0 : 1)
    self.init(maxPrepareMilliseconds: UInt32(milliseconds))
  }
  init(
    maxCaptionDocumentBytes: Int = 16 * 1024 * 1024, maxCaptionSnapshots: Int = 32,
    maxCaptionImageBytes: Int = 512 * 1024 * 1024, maxCaptionImages: Int = 32,
    maxMediaBytes: Int = Int(kirino_video_default_limits().max_image_bytes),
    maxVideoBytes: Int = Int(kirino_video_default_limits().max_bytes),
    maxPendingBytes: Int = 4 * Int(kirino_video_default_limits().max_image_bytes),
    maxPrepareMilliseconds: UInt32 = 60000, maxRecoveryMilliseconds: UInt32 = 5000,
    maxLateAudioRefusalMilliseconds: UInt32 = 1000,
    maxRecoveryBytes: UInt64 = 8 * 1024 * 1024,
    maxVideoRecoveryBytes: UInt64 = 32 * 1024 * 1024,
    maxRetainedOutputFrames: Int = 256,
    maxRetainedOutputBytes: Int = 3 * Int(kirino_video_default_limits().max_image_bytes),
    maxSDRDisplayBytes: Int = 384 * 1024 * 1024,
    maxVideoPacketBytes: Int = 64 * 1024 * 1024, maxAudioPacketBytes: Int = 8 * 1024 * 1024,
    maxPacketCount: Int = 4096
  ) {
    self.maxSDRDisplayBytes = maxSDRDisplayBytes
    precondition(
      maxCaptionDocumentBytes > 0 && maxCaptionSnapshots > 0 && maxCaptionImageBytes > 0
        && maxCaptionImages > 0)
    self.maxCaptionDocumentBytes = maxCaptionDocumentBytes
    self.maxCaptionSnapshots = maxCaptionSnapshots
    self.maxCaptionImageBytes = maxCaptionImageBytes
    self.maxCaptionImages = maxCaptionImages
    precondition(maxMediaBytes > 0 && maxMediaBytes <= Int.max / 2)
    precondition(maxPendingBytes >= 2 * maxMediaBytes)
    self.maxMediaBytes = maxMediaBytes
    precondition(maxVideoBytes >= maxMediaBytes)
    self.maxVideoBytes = maxVideoBytes
    self.maxPendingBytes = maxPendingBytes
    precondition(maxRetainedOutputFrames > 0 && maxRetainedOutputBytes >= maxMediaBytes)
    self.maxRetainedOutputFrames = maxRetainedOutputFrames
    self.maxRetainedOutputBytes = maxRetainedOutputBytes
    precondition(
      maxPrepareMilliseconds > 0 && maxRecoveryMilliseconds > 0
        && maxLateAudioRefusalMilliseconds > 0)
    self.maxPrepareMilliseconds = maxPrepareMilliseconds
    self.maxRecoveryMilliseconds = maxRecoveryMilliseconds
    self.maxLateAudioRefusalMilliseconds = maxLateAudioRefusalMilliseconds
    precondition(maxRecoveryBytes > 0 && maxVideoRecoveryBytes > 0)
    self.maxRecoveryBytes = maxRecoveryBytes
    self.maxVideoRecoveryBytes = maxVideoRecoveryBytes
    precondition(maxVideoPacketBytes > 0 && maxAudioPacketBytes > 0 && maxPacketCount > 0)
    self.maxVideoPacketBytes = maxVideoPacketBytes
    self.maxAudioPacketBytes = maxAudioPacketBytes
    self.maxPacketCount = maxPacketCount
  }
}
