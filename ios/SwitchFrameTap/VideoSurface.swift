// SPDX-License-Identifier: GPL-2.0-only
import AVFoundation
import SwiftUI

struct VideoSurface: UIViewRepresentable {
    let renderer: SFTVideoRenderer

    func makeUIView(context: Context) -> VideoSurfaceView {
        let view = VideoSurfaceView()
        renderer.displayLayer = view.displayLayer
        return view
    }

    func updateUIView(_ uiView: VideoSurfaceView, context: Context) {
        renderer.displayLayer = uiView.displayLayer
    }
}

final class VideoSurfaceView: UIView {
    override class var layerClass: AnyClass { AVSampleBufferDisplayLayer.self }
    var displayLayer: AVSampleBufferDisplayLayer { layer as! AVSampleBufferDisplayLayer }

    override init(frame: CGRect) {
        super.init(frame: frame)
        backgroundColor = .black
        displayLayer.videoGravity = .resizeAspect
    }

    required init?(coder: NSCoder) {
        super.init(coder: coder)
        backgroundColor = .black
        displayLayer.videoGravity = .resizeAspect
    }
}
