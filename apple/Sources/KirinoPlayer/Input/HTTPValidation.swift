// SPDX-License-Identifier: MPL-2.0
import Foundation

/// Validate every refreshed header set before issuing a request.
internal func validatedHTTPHeaders(_ headers: [String: String]) throws -> [String: String] {
  var normalized = Set<String>()
  for (name, value) in headers {
    guard !name.isEmpty,
      name.utf8.allSatisfy({ byte in
        byte == 0x21 || (0x23...0x27).contains(byte) || (0x2A...0x2B).contains(byte)
          || (0x2D...0x2E).contains(byte) || (0x30...0x39).contains(byte) || byte == 0x5E
          || byte == 0x5F || byte == 0x60 || (0x41...0x5A).contains(byte)
          || (0x61...0x7A).contains(byte) || byte == 0x7C || byte == 0x7E
      })
    else {
      throw InputFailure.invalidRequest
    }
    guard value.utf8.allSatisfy({ $0 == 0x09 || ($0 >= 0x20 && $0 != 0x7F) }),
      !value.contains("\r"), !value.contains("\n")
    else {
      throw InputFailure.invalidRequest
    }
    let lower = name.lowercased()
    guard normalized.insert(lower).inserted else {
      throw InputFailure.invalidRequest
    }
    guard lower != "range", lower != "if-range", lower != "accept-encoding" else {
      throw InputFailure.invalidRequest
    }
  }
  return headers
}

internal func applyingHTTPHeaders(_ headers: [String: String], to request: inout URLRequest) {
  for (name, value) in headers { request.setValue(value, forHTTPHeaderField: name) }
}

struct HTTPContentRange: Sendable, Equatable {
  let start: Int64?
  let end: Int64?
  let total: Int64?

  static func parse(_ value: String) -> HTTPContentRange? {
    let pieces = value.split(separator: " ", maxSplits: 1, omittingEmptySubsequences: true)
    guard pieces.count == 2, pieces[0].lowercased() == "bytes" else { return nil }
    let rangeAndTotal = pieces[1].split(
      separator: "/", maxSplits: 1, omittingEmptySubsequences: false)
    guard rangeAndTotal.count == 2 else { return nil }
    let total = rangeAndTotal[1] == "*" ? nil : Int64(rangeAndTotal[1])
    guard rangeAndTotal[1] == "*" || (total ?? -1) >= 0 else { return nil }
    if rangeAndTotal[0] == "*" {
      return HTTPContentRange(start: nil, end: nil, total: total)
    }
    let bounds = rangeAndTotal[0].split(separator: "-", omittingEmptySubsequences: false)
    guard bounds.count == 2, let start = Int64(bounds[0]), let end = Int64(bounds[1]),
      start >= 0, end >= start
    else { return nil }
    return HTTPContentRange(start: start, end: end, total: total)
  }
}

internal func requestForHTTPRedirect(from: URL, to: URL, request: URLRequest) -> URLRequest {
  let sameOrigin =
    from.scheme?.caseInsensitiveCompare(to.scheme ?? "") == .orderedSame
    && from.host?.caseInsensitiveCompare(to.host ?? "") == .orderedSame
    && (from.port ?? defaultHTTPPort(from)) == (to.port ?? defaultHTTPPort(to))
  guard !sameOrigin else { return request }
  var sanitized = request
  // Keep only headers owned by the provider. Every application-supplied
  // header may contain a credential (for example X-API-Key).
  if let fields = request.allHTTPHeaderFields {
    for name in fields.keys {
      let lower = name.lowercased()
      if lower != "range" && lower != "if-range" && lower != "accept-encoding" {
        sanitized.setValue(nil, forHTTPHeaderField: name)
      }
    }
  }
  return sanitized
}

private func defaultHTTPPort(_ url: URL) -> Int? {
  switch url.scheme?.lowercased() {
  case "http": return 80
  case "https": return 443
  default: return nil
  }
}
