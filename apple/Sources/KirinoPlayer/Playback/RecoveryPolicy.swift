// SPDX-License-Identifier: MPL-2.0
import CoreMedia

struct RecoveryPolicy: Sendable {
  let limits: PlaybackLimits
  let lowWatermarkFrames = 0
  let highWatermarkFrames = 1
  func starved(at position: CMTime, suppliedEnd: CMTime, pendingFrames: Int, terminal: Bool) -> Bool
  {
    !terminal && pendingFrames <= lowWatermarkFrames && position.isNumeric && suppliedEnd.isNumeric
      && CMTimeCompare(position, suppliedEnd) >= 0
  }
  func canResume(pendingFrames: Int) -> Bool { pendingFrames >= highWatermarkFrames }
}
