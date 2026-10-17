// SPDX-License-Identifier: MPL-2.0
import CoreMedia

enum EnqueueResult: Equatable, Sendable { case accepted, backpressure, stale, failed }
enum OutputEvent: Equatable, Sendable {
  case automaticFlush(at: CMTime?)
  case routeChanged
  case failed(code: Int)
}
