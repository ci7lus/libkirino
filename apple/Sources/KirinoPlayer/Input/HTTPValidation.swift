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

struct HTTPValidator: Sendable, Equatable {
  let name: String
  let value: String
  static func read(_ response: HTTPURLResponse) -> HTTPValidator? {
    if let etag = response.value(forHTTPHeaderField: "ETag"),
      etag.hasPrefix("\""), etag.hasSuffix("\"")
    {
      return HTTPValidator(name: "ETag", value: etag)
    }
    if let modified = response.value(forHTTPHeaderField: "Last-Modified"), !modified.isEmpty {
      return HTTPValidator(name: "Last-Modified", value: modified)
    }
    return nil
  }
}
struct HTTPIdentityWitness: Sendable, Equatable {
  let validator: HTTPValidator?
  let byteLength: UInt64?
  let rangeValidated: Bool
  let representationURL: URL?
}
struct FileIdentityWitness: Sendable, Equatable {
  let device: Int32
  let inode: UInt64
  let byteLength: UInt64
  let modifiedSeconds: Int64
  let modifiedNanoseconds: Int64
  let changedSeconds: Int64
  let changedNanoseconds: Int64
}
enum InputWitness: Sendable, Equatable {
  case unobserved
  case file(FileIdentityWitness)
  case http(HTTPIdentityWitness)
  var evidence: InputIdentityEvidence {
    switch self {
    case .file: InputIdentityEvidence(confidence: .verified, basis: .fileAttributes)
    case .http(let value):
      InputIdentityEvidence(
        confidence: value.validator?.name == "ETag" ? .verified : .uncertain,
        basis: value.validator?.name == "ETag"
          ? .strongETag : value.validator == nil ? .none : .lastModified)
    case .unobserved: InputIdentityEvidence(confidence: .uncertain, basis: .none)
    }
  }
  func validate(reopening current: InputWitness) throws {
    switch (self, current) {
    case (.file(let before), .file(let after)):
      guard before == after else { throw InputFailure.sourceChanged }
    case (.http(let before), .http(let after)):
      guard before.validator == nil || before.validator == after.validator,
        before.byteLength == nil || before.byteLength == after.byteLength,
        !before.rangeValidated || after.rangeValidated,
        before.representationURL == nil
          || before.representationURL == after.representationURL
      else { throw InputFailure.sourceChanged }
    case (.unobserved, _): break
    default: throw InputFailure.sourceChanged
    }
  }
}
