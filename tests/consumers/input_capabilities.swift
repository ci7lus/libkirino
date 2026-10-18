// SPDX-License-Identifier: MPL-2.0
import KirinoPlayer

// Compile this consumer without @testable. Byte length is never duration.
func inputControls(_ catalog: PlaybackCatalog) -> (
  bytes: UInt64?, timeSeek: Bool, fractionSeek: Bool
) {
  let input = catalog.capabilities
  let apiAvailable = input.timeSeek == .available
  return (catalog.byteLength, apiAvailable, apiAvailable && input.knownTimeRange != nil)
}
