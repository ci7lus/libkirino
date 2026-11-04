// SPDX-License-Identifier: MPL-2.0
import KirinoPlayer
import SwiftUI

struct RecordingStartDetails: View {
  let information: RecordingStartInformation?
  var body: some View {
    if let information {
      VStack(alignment: .leading) {
        if let date = information.estimatedDate {
          Text("Estimated recording start: \(date.formatted(date: .abbreviated, time: .standard))")
        } else {
          Text("Recording start is not available yet.")
        }
        Text(
          "\(String(describing: information.state)) · \(String(describing: information.precision)) · \(String(describing: information.reliability))"
        )
        if information.reliability == .continuityAssumed { Text("Head continuity not verified") }
        if information.reliability == .continuityContradicted {
          Text("Contradicting timing evidence")
        }
        DisclosureGroup("Start time details") {
          if let lower = information.lowerBound, let upper = information.upperBound {
            Text("From \(lower.formatted(date: .abbreviated, time: .standard)) (inclusive)")
            Text("Before \(upper.formatted(date: .abbreviated, time: .standard))")
          } else {
            Text("A finite uncertainty range is unavailable.")
          }
          Text("Reason: \(String(describing: information.reason))")
        }
      }.font(.caption)
    }
  }
}
