// SPDX-License-Identifier: GPL-2.0-only
import AVFAudio
import Foundation

/// The console sends interleaved signed 16-bit stereo PCM at 48 kHz.
final class SFTAudioPlayer {
    private let engine = AVAudioEngine()
    private let player = AVAudioPlayerNode()
    private let format: AVAudioFormat
    private let queue = DispatchQueue(label: "io.github.tomasuribe.switchframetap.audio", qos: .userInteractive)
    private var pendingFrames = 0
    private var muted = false

    init() {
        format = AVAudioFormat(commonFormat: .pcmFormatFloat32, sampleRate: 48_000,
                               channels: 2, interleaved: false)!
        let session = AVAudioSession.sharedInstance()
        try? session.setCategory(.playback, mode: .moviePlayback, options: [])
        try? session.setPreferredSampleRate(48_000)
        try? session.setActive(true)
        engine.attach(player)
        engine.connect(player, to: engine.mainMixerNode, format: format)
        try? engine.start()
        player.play()
    }

    func setMuted(_ value: Bool) {
        queue.async { [weak self] in
            guard let self, self.muted != value else { return }
            self.muted = value
            if value {
                self.player.stop()
                self.player.reset()
                self.pendingFrames = 0
            } else {
                self.player.play()
            }
        }
    }

    func enqueue(_ pcm: Data) {
        queue.async { [weak self] in self?.schedule(pcm) }
    }

    func reset() {
        queue.async { [weak self] in
            guard let self else { return }
            self.player.stop()
            self.player.reset()
            self.pendingFrames = 0
            if !self.muted { self.player.play() }
        }
    }

    private func schedule(_ pcm: Data) {
        guard !muted, pcm.count >= 4 else { return }
        let boundedPCM = pcm.count > 3_840 * 4 ? Data(pcm.suffix(3_840 * 4)) : pcm
        let frames = boundedPCM.count / 4
        // Keep audio latency bounded if the device cannot consume packets quickly enough.
        if pendingFrames + frames > 9_600 {
            player.stop()
            player.reset()
            pendingFrames = 0
            player.play()
        }
        guard let buffer = AVAudioPCMBuffer(pcmFormat: format, frameCapacity: AVAudioFrameCount(frames)),
              let channels = buffer.floatChannelData else { return }
        buffer.frameLength = AVAudioFrameCount(frames)
        boundedPCM.withUnsafeBytes { raw in
            guard let bytes = raw.bindMemory(to: UInt8.self).baseAddress else { return }
            for frame in 0..<frames {
                let offset = frame * 4
                let left = Int16(bitPattern: UInt16(bytes[offset]) | (UInt16(bytes[offset + 1]) << 8))
                let right = Int16(bitPattern: UInt16(bytes[offset + 2]) | (UInt16(bytes[offset + 3]) << 8))
                channels[0][frame] = Float(left) / 32_768.0
                channels[1][frame] = Float(right) / 32_768.0
            }
        }
        pendingFrames += frames
        player.scheduleBuffer(buffer, completionCallbackType: .dataPlayedBack) { [weak self] _ in
            guard let self else { return }
            self.queue.async { self.pendingFrames = max(0, self.pendingFrames - frames) }
        }
        if !player.isPlaying { player.play() }
    }
}
