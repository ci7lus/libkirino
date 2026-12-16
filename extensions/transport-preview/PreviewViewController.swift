import AVFoundation
import AVKit
// SPDX-License-Identifier: MPL-2.0
import AppKit
import MediaToolbox
import Quartz

final class PreviewViewController: NSViewController, QLPreviewingController {
  private let playerView = AVPlayerView()
  private var source: TransportPreviewSource?

  override func loadView() {
    playerView.frame = NSRect(x: 0, y: 0, width: 880, height: 495)
    playerView.controlsStyle = .inline
    preferredContentSize = playerView.frame.size
    view = playerView
  }

  func preparePreviewOfFile(at url: URL) async throws {
    stopPreview()
    // MTS and M2TS share a UTI, so also check the app's filename selection.
    guard
      let extensions = Bundle.main.object(forInfoDictionaryKey: "KirinoTransportExtensions")
        as? [String],
      extensions.contains(url.pathExtension.lowercased())
    else { throw CocoaError(.featureUnsupported) }
    MTRegisterProfessionalVideoWorkflowFormatReaders()
    let candidate = try TransportPreviewSource(url)
    source = candidate
    do {
      let asset = candidate.asset
      let (playable, tracks) = try await asset.load(.isPlayable, .tracks)
      try Task.checkCancellation()
      guard source === candidate else { throw CancellationError() }
      guard playable, tracks.contains(where: { $0.mediaType == .video }),
        asset.mediaExtensionProperties?.extensionIdentifier
          == "io.github.ci7lus.libkirino.test.formatreader"
      else { throw CocoaError(.fileReadCorruptFile) }

      _ = view
      let player = AVPlayer(playerItem: AVPlayerItem(asset: asset))
      playerView.player = player
      player.play()
    } catch {
      if source === candidate { stopPreview() }
      throw error
    }
  }

  override func viewWillDisappear() {
    super.viewWillDisappear()
    stopPreview()
  }

  private func stopPreview() {
    playerView.player?.pause()
    playerView.player?.replaceCurrentItem(with: nil)
    playerView.player = nil
    source?.asset.cancelLoading()
    source = nil
  }
}

private final class TransportPreviewSource {
  let asset: AVURLAsset
  private let url: URL
  private let workspace: URL
  private let scoped: Bool

  init(_ url: URL) throws {
    let scoped = url.startAccessingSecurityScopedResource()
    let manager = FileManager.default
    let workspace = manager.temporaryDirectory.appendingPathComponent(
      UUID().uuidString, isDirectory: true)
    do {
      try Self.checkTransportPrefix(url)
      try manager.createDirectory(at: workspace, withIntermediateDirectories: false)
      let link = workspace.appendingPathComponent("recording.kirinoql")
      // The system prefers its built-in reader for .ts. Let the private
      // URL select KirinoFormatReader while reading the original file.
      try manager.createSymbolicLink(at: link, withDestinationURL: url)
      asset = AVURLAsset(url: link)
    } catch {
      try? manager.removeItem(at: workspace)
      if scoped { url.stopAccessingSecurityScopedResource() }
      throw error
    }
    self.url = url
    self.workspace = workspace
    self.scoped = scoped
  }

  deinit {
    try? FileManager.default.removeItem(at: workspace)
    if scoped { url.stopAccessingSecurityScopedResource() }
  }

  private static func checkTransportPrefix(_ url: URL) throws {
    let file = try FileHandle(forReadingFrom: url)
    defer { try? file.close() }
    let prefix = try file.read(upToCount: 5 * 204) ?? Data()
    // Launch Services can assign this UTI to TypeScript as well.
    let layouts = [
      (syncOffset: 0, stride: 188), (syncOffset: 4, stride: 192), (syncOffset: 0, stride: 204),
    ]
    guard
      layouts.contains(where: { layout in
        let lastSyncOffset = layout.syncOffset + 4 * layout.stride
        guard prefix.count > lastSyncOffset else { return false }
        let starts = 0..<min(layout.stride, prefix.count - lastSyncOffset)
        return starts.contains { start in
          (0..<5).allSatisfy { prefix[start + layout.syncOffset + $0 * layout.stride] == 0x47 }
        }
      })
    else {
      throw CocoaError(.fileReadCorruptFile)
    }
  }
}
