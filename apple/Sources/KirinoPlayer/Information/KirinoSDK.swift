// SPDX-License-Identifier: MPL-2.0
import Foundation

public enum KirinoSDK {
  public static func sbomData() throws -> Data {
    guard let bundle = Bundle(identifier: "io.github.ci7lus.libkirino.framework.kirinoapplebridge"),
      let url = bundle.url(forResource: "SBOM.spdx", withExtension: "jsonld")
    else { throw CocoaError(.fileReadNoSuchFile) }
    return try Data(contentsOf: url)
  }
}
