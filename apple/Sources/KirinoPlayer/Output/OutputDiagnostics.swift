// SPDX-License-Identifier: MPL-2.0
#if DEBUG
  import Foundation
  import CoreMedia

  typealias OutputDiagnosticSnapshot = PlaybackVideoOutputSnapshot

  func diagnosticSeconds(_ time: CMTime) -> Double? {
    guard time.isNumeric else { return nil }
    let value = CMTimeGetSeconds(time)
    return value.isFinite ? value : nil
  }

  func diagnosticDomain(_ value: String) -> String {
    var bytes = Array(value.utf8.prefix(96))
    while let last = bytes.last {
      if let result = String(bytes: bytes, encoding: .utf8) { return result }
      _ = last
      bytes.removeLast()
    }
    return ""
  }
#endif
