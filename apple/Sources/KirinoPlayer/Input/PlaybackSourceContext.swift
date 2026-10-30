// SPDX-License-Identifier: MPL-2.0
import Foundation

public final class PlaybackSourceContext: @unchecked Sendable {
  public let source: PlaybackSource
  private enum Continuity {
    case finite(SourceIdentity, InputWitness?)
    case live
  }
  private let lock = NSLock()
  private var continuity: Continuity

  public init(_ source: PlaybackSource) throws {
    self.source = source
    if case .http(let request) = source, request.kind == .live {
      continuity = .live
    } else {
      continuity = .finite(try SourceIdentity(), nil)
    }
  }
  func makeIdentity() throws -> SourceIdentity {
    let retained = lock.withLock { () -> SourceIdentity? in
      if case .finite(let identity, _) = continuity { return identity }
      return nil
    }
    if let retained { return retained }
    return try SourceIdentity()
  }
  var witness: InputWitness? {
    lock.withLock {
      if case .finite(_, let witness) = continuity { return witness }
      return nil
    }
  }
  @discardableResult
  func accept(_ current: InputWitness) throws -> InputIdentityEvidence {
    try lock.withLock {
      guard case .finite(let identity, let baseline) = continuity else { return current.evidence }
      if case .unobserved = current { throw InputFailure.notOpen }
      try baseline?.validate(reopening: current)
      if baseline == nil { continuity = .finite(identity, current) }
      if let baseline, baseline.evidence.confidence == .uncertain { return baseline.evidence }
      return current.evidence
    }
  }
  func makeDriver(
    capacity: Int = 65536, connectionTimeout: TimeInterval = 60,
    coalescingReads: Bool = false, deferredUntilSeek: Bool = false
  ) -> any InputDriver {
    switch source {
    case .file(let url): return FileInput(url: url)
    case .http(let request):
      let expected: HTTPIdentityWitness?
      if case .http(let value) = witness { expected = value } else { expected = nil }
      return HTTPInput(
        request: request, capacity: capacity, expected: expected,
        connectionTimeout: connectionTimeout, coalescingReads: coalescingReads,
        deferredUntilSeek: deferredUntilSeek)
    }
  }
}
