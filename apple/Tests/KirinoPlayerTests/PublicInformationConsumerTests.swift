// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoPlayer
import XCTest

final class PublicInformationConsumerTests: XCTestCase, @unchecked Sendable {
  func testResetReplacesAllRequestedDomains() async throws {
    let session = await PlaybackSession()
    let interests: Set<InformationInterest> = [
      .input, .tracks, .services, .presentedProgram, .caption(.normal), .progress,
    ]
    let observation = try await session.observeInformation(interests)
    var iterator = observation.makeAsyncIterator()
    let first = try await iterator.next()
    XCTAssertEqual(Set(first?.values.map(\.interest) ?? []), interests)
    await session.stop()
    let reset = try await iterator.next()
    guard case .baseline = reset else { return XCTFail("reset must be a complete baseline") }
    XCTAssertNotEqual(first?.scope, reset?.scope)
    XCTAssertEqual(Set(reset?.values.map(\.interest) ?? []), interests)
    XCTAssertNil(reset?.scope.sourceID)
    await observation.cancel()
  }
  func testPublicConsumerAppliesOnlyChangedValues() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let session = await PlaybackSession()
    _ = try await session.prepare(
      PlaybackSourceContext(.file(root.appendingPathComponent(".local/fixtures/p5-captions.ts"))))
    let observation = try await session.observeInformation([.tracks, .input])
    var iterator = observation.makeAsyncIterator()
    _ = try await iterator.next()
    try await session.selectAudio(.disabled)
    let changed = try await iterator.next()
    XCTAssertEqual(changed?.values.map(\.interest), [.tracks])
    let work = await session.informationWorkStatistics
    XCTAssertEqual(work.programProjections, 0)
    XCTAssertEqual(work.serviceMaterializations, 0)
    await observation.cancel()
    await session.stop()
  }
  func testCaptionTrackReportsPlaneAndComponentIdentity() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let session = await PlaybackSession()
    let catalog = try await session.prepare(
      PlaybackSourceContext(.file(root.appendingPathComponent(".local/fixtures/p5-captions.ts"))))
    let caption = try XCTUnwrap(catalog.tracks.first { $0.kind == .caption })
    XCTAssertEqual(caption.captionPlane, .caption)
    XCTAssertEqual(caption.dataComponentID, 8)
    XCTAssertEqual(caption.componentTag, 0x30)
    XCTAssertEqual(caption.id.sourceID, catalog.sourceID)
    XCTAssertEqual(caption.captionTiming, 1)
    let observation = try await session.observeInformation([.tracks])
    var iterator = observation.makeAsyncIterator()
    let baseline = try await iterator.next()
    guard case .tracks(let tracks) = baseline?.values.first else {
      return XCTFail("missing track information")
    }
    let content = try XCTUnwrap(tracks.tracks.first { $0.id == caption.id })
    XCTAssertNil(content.captionSubtitleTag)
    await observation.cancel()
    await session.stop()
    XCTAssertEqual(caption.captionPlane, .caption)
  }
  func testPublicCaptionControlsAndOwnedCurrentValues() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let session = await PlaybackSession()
    let subscription = try await session.observeInformation([.caption(.normal)])
    var notifications = subscription.makeAsyncIterator()
    _ = try await session.prepare(
      PlaybackSourceContext(
        .file(root.appendingPathComponent(".local/fixtures/group2-captions.ts"))))
    try await session.setVolume(2)
    try await session.setCaptionSettings(CaptionSettings(language: .tag(0)), for: .caption)
    try await session.setCaptionSettings(
      CaptionSettings(
        language: .tag(1),
        fonts: .init(families: ["Kirino-Deliberately-Missing-Family", "Hiragino Maru Gothic ProN"])),
      for: .superimpose)
    try await session.setCaptionResolution(
      .fixed(CaptionTarget(pixelWidth: 3840, pixelHeight: 2160)))
    try await session.play()
    var receipt = await session.captionInformation()
    let deadline = ContinuousClock.now + .seconds(6)
    while (receipt.caption.state != .available || receipt.superimpose.state != .available)
      && ContinuousClock.now < deadline
    {
      try await Task.sleep(for: .milliseconds(10))
      receipt = await session.captionInformation()
    }
    XCTAssertEqual(receipt.caption.state, .available)
    XCTAssertEqual(
      receipt.superimpose.state, .available, "\(String(describing: receipt.superimpose.failure))")
    let image = try XCTUnwrap(receipt.image)
    XCTAssertEqual(image.size, CGSize(width: 3840, height: 2160))
    let caption = try XCTUnwrap(receipt.caption.image)
    let superimpose = try XCTUnwrap(receipt.superimpose.image)
    let counts: CaptionImage.FontFallbackDiagnostics = image.fontFallbackDiagnostics
    let superimposeCounts = superimpose.fontFallbackDiagnostics
    XCTAssertGreaterThan(superimposeCounts.missingFontFamilies, 0)
    XCTAssertEqual(
      counts.missingFontFamilies,
      caption.fontFallbackDiagnostics.missingFontFamilies + superimposeCounts.missingFontFamilies)
    XCTAssertEqual(
      counts.missingFontGlyphs,
      caption.fontFallbackDiagnostics.missingFontGlyphs + superimposeCounts.missingFontGlyphs)
    let notice = try await notifications.next()
    XCTAssertNotNil(notice)
    await session.stop()
    XCTAssertEqual(receipt.caption.languageTag, 0)
    XCTAssertEqual(receipt.superimpose.languageTag, 1)
    XCTAssertEqual(image.fontFallbackDiagnostics, counts)
    XCTAssertEqual(superimpose.fontFallbackDiagnostics, superimposeCounts)
    let pip = await session.captionInformation(output: .pictureInPicture)
    XCTAssertEqual(pip.output, .pictureInPicture)
    XCTAssertEqual(pip.sequence, 0)
  }
  func testEmptyPublicSessionHasReasonedOwnedInformation() async {
    let session = await PlaybackSession()
    let normalCaption = await session.captionInformation()
    let pipCaption = await session.captionInformation(output: .pictureInPicture)
    XCTAssertEqual(normalCaption.output, .normal)
    XCTAssertEqual(normalCaption.caption.state, .unobserved)
    XCTAssertEqual(normalCaption.superimpose.state, .unobserved)
    XCTAssertEqual(pipCaption.output, .pictureInPicture)
    XCTAssertEqual(pipCaption.sequence, 0)
    let input = await session.inputInformation()
    let tracks = await session.trackInformation()
    let services = await session.serviceInformation()
    let shown = await session.presentedProgramInformation()
    let presentation = await session.presentationInformation()
    XCTAssertEqual(input.state, .unobserved)
    XCTAssertTrue(tracks.tracks.isEmpty)
    XCTAssertEqual(services.state, .unobserved)
    XCTAssertEqual(shown.state, .unknown)
    XCTAssertNil(presentation.identity)
    await session.stop()
    XCTAssertTrue(services.programs.isEmpty)
  }
  func testUnsupportedTLVStillReportsIdentifiedInput() async throws {
    let file = FileManager.default.temporaryDirectory.appendingPathComponent(
      UUID().uuidString + ".tlv")
    let packet: [UInt8] = [0x7f, 0xff, 0, 4, 255, 255, 255, 255]
    try Data(packet + packet + packet).write(to: file)
    defer { try? FileManager.default.removeItem(at: file) }
    let session = await PlaybackSession()
    do {
      _ = try await session.prepare(PlaybackSourceContext(.file(file)))
      XCTFail("TLV started playback")
    } catch { XCTAssertEqual(error as? PlaybackFailure, .unsupported) }
    let input = await session.inputInformation()
    XCTAssertEqual(input.format?.outer, .tlv)
    XCTAssertEqual(input.format?.state, .identified)
    XCTAssertNil(input.stamp.observation)
    XCTAssertEqual(input.capabilities?.timeSeek, .unsupported)
    let services = await session.serviceInformation()
    let tracks = await session.trackInformation()
    XCTAssertEqual(services.state, .unsupported)
    XCTAssertEqual(tracks.state, .unsupported)
    let independent = try await AnalysisRunner.run(
      source: PlaybackSourceContext(.file(file)), request: .init(information: [.services, .tracks]))
    let independentSI = await independent.serviceInformation()
    let independentTracks = await independent.trackInformation()
    XCTAssertEqual(independentSI.state, .unsupported)
    XCTAssertEqual(independentSI.stamp.observation, independent.observation)
    XCTAssertEqual(independentTracks.state, .unsupported)
    await session.stop()
  }

}
