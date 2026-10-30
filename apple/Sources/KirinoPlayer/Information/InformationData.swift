// SPDX-License-Identifier: MPL-2.0
import Foundation

let informationCopyPrefix = 16
func informationData(pointer: UnsafeRawPointer?, count: Int, storage: InformationStorage?) -> Data {
  guard count > 0, let pointer else { return Data() }
  let allocation = UnsafeMutableRawPointer.allocate(
    byteCount: count + informationCopyPrefix, alignment: 16)
  allocation.initializeMemory(as: UInt8.self, repeating: 0, count: informationCopyPrefix)
  allocation.advanced(by: informationCopyPrefix).copyMemory(from: pointer, byteCount: count)
  let buffer = Data(
    bytesNoCopy: allocation, count: count + informationCopyPrefix,
    deallocator: .custom { pointer, _ in
      withExtendedLifetime(storage) { pointer.deallocate() }
    })
  // A nonzero range keeps small payloads from discarding the quota-owning buffer.
  return buffer[informationCopyPrefix..<informationCopyPrefix + count]
}
