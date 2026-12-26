// SPDX-License-Identifier: MPL-2.0
@testable import KirinoPlayer

extension PlaybackLimits {
  /// Leaves pumping to the test. `pump()` returns early while the periodic
  /// monitor is pumping, before the media just received reaches the output.
  func withoutPeriodicPump() -> PlaybackLimits {
    var limits = self
    limits.monitorMilliseconds = 3_600_000
    limits.steadyMonitorMilliseconds = limits.monitorMilliseconds
    return limits
  }
}
