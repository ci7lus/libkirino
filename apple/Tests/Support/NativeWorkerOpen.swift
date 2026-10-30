// SPDX-License-Identifier: MPL-2.0
import KirinoAppleBridge

func openTestMediaWorker(
  _ source: UnsafePointer<KirinoSource>?,
  _ request: UnsafePointer<KirinoAppleWorkerConfig>?,
  _ worker: UnsafeMutablePointer<OpaquePointer?>
) -> KirinoStatus {
  var config = request?.pointee ?? KirinoAppleWorkerConfig()
  let observer = config.demux.observer
  let timeSource = config.time_probe_source
  var timeProbe = config.time_probe
  var identity: OpaquePointer?
  let owner: OpaquePointer
  if let observer {
    owner = kirino_analysis_identity(observer)!
  } else {
    let status = kirino_source_identity_create(&identity)
    guard status == KIRINO_OK, let identity else { return status }
    owner = identity
  }
  defer { kirino_source_identity_release(identity) }
  config.demux.observer = nil
  config.time_probe_source = nil
  config.time_probe.observer = nil
  var prepared: OpaquePointer?
  let status = kirino_apple_open_input(source, owner, &config, &prepared, config.open_result)
  guard status == KIRINO_OK else {
    worker.pointee = nil
    return status
  }
  return kirino_apple_worker_open_prepared(
    &prepared, observer, timeSource, &timeProbe,
    worker, config.open_result, config.failure_result)
}
