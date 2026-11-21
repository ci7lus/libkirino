// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoPlayer

@testable import KirinoTest

@main struct ModelCheck {
  @MainActor static func main() async throws {
    if CommandLine.arguments[1] == "--known-end" {
      try await checkRecordingEnd(URL(fileURLWithPath: CommandLine.arguments[2]))
      return
    }
    let model = PlayerModel()
    let session = await PlaybackSession()
    model.session = session
    await session.setMuted(true)
    let url = URL(fileURLWithPath: CommandLine.arguments[1])
    model.input.select(url)
    await model.prepare()
    precondition(model.status.isEmpty, model.status)
    precondition(model.activeFile === model.input.selectedFile)
    await session.pause()
    precondition(model.activeFile != nil)
    model.input.select(url)
    precondition(model.activeFile !== model.input.selectedFile)
    await model.stopPlayback()
    precondition(model.activeFile == nil && model.input.selectedFile != nil)
    await model.prepare()
    precondition(model.status.isEmpty, model.status)
    model.input.text = "/missing-kirino-test.ts"
    precondition(model.activeFile != nil && model.input.selectedFile == nil)
    await model.prepare()
    precondition(!model.status.isEmpty && model.activeFile == nil)
    model.input.select(url)
    let opening = Task { await model.prepare() }
    for _ in 0..<10000 {
      if model.isOpeningInput { break }
      await Task.yield()
    }
    precondition(model.isOpeningInput)
    await model.stopPlayback()
    await opening.value
    let state = await session.state
    precondition(state == .idle && model.activeFile == nil)

    model.input.text = CommandLine.arguments[2]
    let pendingPrepare = Task { await model.prepare() }
    let deadline = ContinuousClock.now + .seconds(5)
    while await session.state != .preparing, ContinuousClock.now < deadline {
      try await Task.sleep(for: .milliseconds(10))
    }
    let preparingState = await session.state
    precondition(preparingState == .preparing)
    await model.stopPlayback()
    await pendingPrepare.value
    let stoppedState = await session.state
    precondition(stoppedState == .idle && !model.isOpeningInput && model.activeFile == nil)
    let captionModel = PlayerModel()
    let observing = Task { await captionModel.start() }
    let readyDeadline = ContinuousClock.now + .seconds(3)
    while captionModel.session == nil, ContinuousClock.now < readyDeadline {
      try await Task.sleep(for: .milliseconds(10))
    }
    let captionSession = try requireSession(captionModel.session)
    await captionSession.setMuted(true)
    await captionModel.setVisible(false, plane: .caption)
    captionModel.input.text = CommandLine.arguments[3]
    await captionModel.prepare()
    let captionDeadline = ContinuousClock.now + .seconds(3)
    while !captionModel.captionSummary.contains("Caption: Ａ")
      && !captionModel.captionSummary.contains("Caption: Ｂ"),
      ContinuousClock.now < captionDeadline
    {
      try await Task.sleep(for: .milliseconds(10))
    }
    let captionWasReceived =
      captionModel.captionSummary.contains("Caption: Ａ")
      || captionModel.captionSummary.contains("Caption: Ｂ")
    await captionModel.stopPlayback()
    observing.cancel()
    await observing.value
    precondition(captionWasReceived, "Sample caption text must update with caption display OFF")
    print(
      "PASS actual sample prepare, pause, selection, stop, reopen, failure and cancelled prepare")
  }

  @MainActor static func checkRecordingEnd(_ url: URL) async throws {
    let model = PlayerModel()
    let session = await PlaybackSession()
    model.session = session
    await session.setMuted(true)

    let modes: [(RecordingSeekTimeline.Mode, RecordingSeekMode)] = [
      (.time, .exact), (.time, .approximate), (.bytes, .approximate),
    ]
    for (display, seekMode) in modes {
      _ = try await session.prepare(PlaybackSourceContext(.file(url)))
      let nearEnd = try await session.seek(toElapsed: .init(value: 15, timescale: 1), mode: .exact)
        .actual
      model.recordingSeek.receive(nearEnd)
      model.recordingSeek.selectMode(display)
      model.recordingSeek.seekMode = seekMode
      let before = try requireElapsed(model)
      let duration = model.recordingSeek.duration
      precondition(
        before < duration && before + 10 >= duration
          && model.recordingSeek.timeCapability == .available,
        "The fixture must support \(seekMode) and exercise its recording endpoint")

      await model.skipRecording(seconds: 10)
      let end = await session.position()
      precondition(
        end.state == .ended, "\(display) \(seekMode) reached \(end.state): \(model.status)")
      precondition(end.bytePosition?.fraction == 1 && end.bytePosition?.basis == .endOfInput)
      let shownEnd = try requireElapsed(model)
      precondition(
        (19..<21).contains(shownEnd) && model.recordingSeek.elapsedLabel == "0:\(Int(shownEnd))")
      precondition(model.recordingSeek.snapshot?.elapsed == end.elapsed)
      if display == .bytes { precondition(model.recordingSeek.selectedSeconds == 1) }
      model.recordingSeek.receive(nearEnd)
      precondition(
        model.recordingSeek.state == .ended, "Older progress must not overwrite a completed seek")

      await model.skipRecording(seconds: 10)
      let repeated = await session.position()
      precondition(repeated == end, "+10 s at end must leave the session untouched")

      await model.skipRecording(seconds: -10)
      let earlier = await session.position()
      let shownEarlier = try requireElapsed(model)
      precondition(
        earlier.state == .paused && shownEarlier < shownEnd && model.status.isEmpty,
        "−10 s must seek back from end: \(earlier.state), \(shownEarlier), \(model.status)")
      precondition(model.recordingSeek.seekMode == seekMode)
      if seekMode == .exact || end.seekCapabilities.elapsed != .available {
        precondition(abs(shownEarlier - (shownEnd - 10)) < 1)
      }
      if seekMode == .exact {
        model.recordingSeek.receive(
          try await session.seek(toElapsed: .init(value: 5, timescale: 1), mode: .exact).actual)
        await model.skipRecording(seconds: -10)
        let nearStart = try requireElapsed(model)
        precondition(nearStart < 1, "−10 s near the start must land near zero")
        await model.skipRecording(seconds: 10)
        let withinRange = await session.position()
        let shownWithinRange = try requireElapsed(model)
        precondition(withinRange.state == .paused && withinRange.bytePosition?.basis != .endOfInput)
        precondition(abs(shownWithinRange - (nearStart + 10)) < 1)
      }
      await model.stopPlayback()
    }
    print("PASS actual sample recording endpoint for Exact, Approximate and Bytes")
  }

  @MainActor static func requireElapsed(_ model: PlayerModel) throws -> Double {
    guard let elapsed = model.recordingSeek.elapsed else { throw CocoaError(.coderValueNotFound) }
    return elapsed
  }

  static func requireSession(_ session: PlaybackSession?) throws -> PlaybackSession {
    guard let session else { throw CocoaError(.coderInvalidValue) }
    return session
  }
}
