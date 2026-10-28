// SPDX-License-Identifier: MPL-2.0
#if DEBUG
  import Foundation

  struct SessionVideoDiagnostics {
    let stream: AsyncStream<PlaybackVideoDiagnostic>
    let continuation: AsyncStream<PlaybackVideoDiagnostic>.Continuation
    var recorder = VideoStallRecorder()
    var task: Task<Void, Never>?
    var manual = false
    var closedScope: PlaybackVideoDiagnosticScope?
    var sampledAt: UInt64?
    var sampledScope: PlaybackVideoDiagnosticScope?
    var progressReceivedAt: UInt64?
    var operation: (id: UInt64, startedAt: UInt64, scope: PlaybackVideoDiagnosticScope)?
    var operationSerial: UInt64 = 0
    var discardedEnd: Double?
    var displayedPTS: Double?
    var displayedSerial: UInt64?
    var displayedScope: PlaybackVideoDiagnosticScope?
    private var overwritten: UInt64 = 0

    init() {
      let pair = AsyncStream.makeStream(
        of: PlaybackVideoDiagnostic.self, bufferingPolicy: .bufferingNewest(4))
      stream = pair.stream
      continuation = pair.continuation
    }
    mutating func emit(_ report: PlaybackVideoDiagnostic) {
      var report = report
      report.overwrittenReports = overwritten
      if case .dropped = continuation.yield(report) { overwritten &+= 1 }
    }
    mutating func sample(_ sample: PlaybackVideoDiagnosticSample) {
      for report in recorder.sample(sample) { emit(report) }
      sampledAt = sample.uptimeNanoseconds
      sampledScope = sample.scope
    }
    mutating func finish(
      _ boundary: VideoDiagnosticBoundary, at now: UInt64,
      scope: PlaybackVideoDiagnosticScope
    ) {
      if let report = recorder.finish(boundary, at: now) { emit(report) }
      closedScope = scope
      operation = nil
      discardedEnd = nil
      displayedScope = nil
      task?.cancel()
      task = nil
    }
  }
#endif
