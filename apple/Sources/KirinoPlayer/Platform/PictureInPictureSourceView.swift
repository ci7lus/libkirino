// SPDX-License-Identifier: MPL-2.0
#if os(iOS)
  import AVFoundation
  import UIKit

  /// Place this view at nonzero bounds in the playback window before starting PiP.
  /// It may sit behind the opaque normal video surface, without changing caption order.
  @MainActor public final class PictureInPictureSourceView: UIView {
    private var displayLayer: AVSampleBufferDisplayLayer?
    var geometryChanged: (@MainActor @Sendable () -> Void)?

    public override init(frame: CGRect) {
      super.init(frame: frame)
      isUserInteractionEnabled = false
    }
    public required init?(coder: NSCoder) { super.init(coder: coder) }

    func host(_ display: AVSampleBufferDisplayLayer) -> Bool {
      guard displayLayer == nil else { return false }
      displayLayer = display
      layer.addSublayer(display)
      setNeedsLayout()
      layoutIfNeeded()
      return true
    }
    func unhost(_ display: AVSampleBufferDisplayLayer) {
      guard displayLayer === display else { return }
      display.removeFromSuperlayer()
      displayLayer = nil
      geometryChanged = nil
    }
    func isAttached(for display: AVSampleBufferDisplayLayer) -> Bool {
      displayLayer === display && display.superlayer === layer
        && window?.windowScene != nil
        && bounds.width > 0 && bounds.height > 0
        && display.bounds.width > 0 && display.bounds.height > 0
    }
    func isReady(for display: AVSampleBufferDisplayLayer) -> Bool {
      isAttached(for: display) && window?.windowScene?.activationState == .foregroundActive
    }
    public override func didMoveToWindow() {
      super.didMoveToWindow()
      geometryChanged?()
    }
    public override func layoutSubviews() {
      super.layoutSubviews()
      CATransaction.begin()
      CATransaction.setDisableActions(true)
      displayLayer?.frame = bounds
      CATransaction.commit()
      geometryChanged?()
    }
  }
#endif
