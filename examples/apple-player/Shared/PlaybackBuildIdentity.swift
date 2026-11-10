// SPDX-License-Identifier: MPL-2.0
#if DEBUG
  import Foundation
  import MachO

  struct PlaybackBuildIdentity: Codable, Sendable {
    struct Source: Codable, Sendable {
      let revision: String?
      let dirty: Bool?
      let inputsSHA256: String
    }
    struct Inputs: Codable, Sendable {
      let schemaVersion: Int
      let sample, library: Source
      let nativeSHA256, dependencySHA256: String
    }
    struct Image: Codable, Sendable {
      let name: String
      let uuid: UUID
    }
    let inputs: Inputs?
    let images: [Image]
    static func load(bundle: Bundle = .main) -> Self {
      let inputs = bundle.url(forResource: "BuildIdentity", withExtension: "json")
        .flatMap { try? Data(contentsOf: $0) }
        .flatMap { try? JSONDecoder().decode(Inputs.self, from: $0) }
      return .init(inputs: inputs?.schemaVersion == 1 ? inputs : nil, images: loadedImages())
    }
    private static func loadedImages() -> [Image] {
      let allowed: Set<String> = [
        "KirinoTest.debug.dylib", "libkirino_core.dylib",
        "libkirino_analysis.dylib", "libKirinoDeinterlace.dylib",
        "KirinoNative_kirino_core", "KirinoNative_kirino_analysis",
        "KirinoNative_KirinoDeinterlace",
      ]
      var images: [Image] = []
      for index in 0..<_dyld_image_count() {
        guard let raw = _dyld_get_image_header(index), let path = _dyld_get_image_name(index) else {
          continue
        }
        let name =
          index == 0 ? "executable" : URL(fileURLWithPath: String(cString: path)).lastPathComponent
        guard index == 0 || allowed.contains(name), raw.pointee.magic == MH_MAGIC_64 else {
          continue
        }
        let header = UnsafeRawPointer(raw).assumingMemoryBound(to: mach_header_64.self).pointee
        var cursor = UnsafeRawPointer(raw).advanced(by: MemoryLayout<mach_header_64>.size)
        let end = cursor.advanced(by: Int(header.sizeofcmds))
        for _ in 0..<header.ncmds {
          guard cursor.advanced(by: MemoryLayout<load_command>.size) <= end else { break }
          let command = cursor.load(as: load_command.self)
          guard command.cmdsize >= MemoryLayout<load_command>.size,
            cursor.advanced(by: Int(command.cmdsize)) <= end
          else { break }
          if command.cmd == LC_UUID, command.cmdsize >= MemoryLayout<uuid_command>.size {
            images.append(
              .init(name: name, uuid: UUID(uuid: cursor.load(as: uuid_command.self).uuid)))
            break
          }
          cursor = cursor.advanced(by: Int(command.cmdsize))
        }
      }
      return images
    }
  }
#endif
