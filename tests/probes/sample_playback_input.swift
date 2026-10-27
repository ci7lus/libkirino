// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoPlayer

@testable import KirinoTest

@main struct ModelCheck {
  @MainActor static func main() async throws {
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

  static func requireSession(_ session: PlaybackSession?) throws -> PlaybackSession {
    guard let session else { throw CocoaError(.coderInvalidValue) }
    return session
  }
}
