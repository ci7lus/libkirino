// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import KirinoAppleBridge

@testable import KirinoPlayer

func receiveNextNativeMedia(_ worker: OpaquePointer?, _ media: inout OpaquePointer?) -> KirinoStatus
{
  guard let worker else { return KIRINO_INVALID_DATA }
  var demand = KirinoAppleDemand(audio: true, video: true, position: KirinoTime())
  var view = KirinoAppleStepView()
  var status = kirino_apple_worker_step(worker, &demand, &view)
  for _ in 0..<4096 {
    if status != KIRINO_AGAIN || view.audio.available || view.video.available { break }
    status = kirino_apple_worker_step(worker, &demand, &view)
  }
  let offers = [view.audio, view.video].filter(\.available)
  guard
    let offer = offers.min(by: {
      CMTimeCompare(
        CMTime(value: $0.pts.value, timescale: $0.pts.timescale),
        CMTime(value: $1.pts.value, timescale: $1.pts.timescale)) < 0
    })
  else { return status }
  return kirino_apple_worker_receive(worker, offer.media.kind, offer.sequence, &media)
}

extension WorkerEvents {
  func acknowledgeUnstaged(_ event: WorkerEvent) {
    switch event {
    case .progress(let progress, let generation):
      admission.accept(
        generation: generation, epoch: progress.epoch,
        audio: progress.audioRevision, video: progress.videoRevision)
    case .media(let media, _): media.releaseStaging()
    default: break
    }
    acknowledge()
  }
}
