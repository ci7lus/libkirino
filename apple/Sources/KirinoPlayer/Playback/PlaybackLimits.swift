// SPDX-License-Identifier: MPL-2.0
struct PlaybackLimits: Sendable {
  let maxMediaBytes = 32 * 1024 * 1024
  let maxPendingMedia = 2
  let maxPendingBytes = 64 * 1024 * 1024
}
