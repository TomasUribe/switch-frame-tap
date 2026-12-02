// SPDX-License-Identifier: GPL-2.0-only
import AVFoundation
import CoreMedia
import Foundation

final class SFTVideoRenderer {
    weak var displayLayer: AVSampleBufferDisplayLayer? {
        didSet {
            if oldValue !== displayLayer {
                timeOrigin = nil
                configureTimebase()
            }
        }
    }

    private var sps: Data?
    private var pps: Data?
    private var formatDescription: CMFormatDescription?
    private var displayTimebase: CMTimebase?
    private var width = 0
    private var height = 0
    private var timeOrigin: UInt64?

    func reset() {
        sps = nil
        pps = nil
        formatDescription = nil
        width = 0
        height = 0
        timeOrigin = nil
        if let layer = displayLayer {
            DispatchQueue.main.async { layer.flushAndRemoveImage() }
        }
    }

    @discardableResult
    func display(_ packet: SFTPacket) -> Bool {
        guard !packet.isAudio, !packet.isStatus else { return false }
        let units = Self.nalUnits(in: packet.data)
        guard !units.isEmpty else { return false }

        var picture = Data()
        for unit in units {
            guard let first = unit.first else { continue }
            switch first & 0x1f {
            case 7: sps = unit
            case 8: pps = unit
            case 1...5:
                var length = UInt32(unit.count).bigEndian
                withUnsafeBytes(of: &length) { picture.append(contentsOf: $0) }
                picture.append(unit)
            default:
                // AUD and metadata NALs are not needed for this low-latency display path.
                continue
            }
        }

        if packet.width != width || packet.height != height {
            width = packet.width
            height = packet.height
            formatDescription = nil
        }
        if formatDescription == nil, let sps, let pps {
            formatDescription = Self.makeFormatDescription(sps: sps, pps: pps)
        }
        guard let formatDescription, !picture.isEmpty, let layer = displayLayer else { return false }

        if layer.status == .failed { layer.flush() }
        guard let sample = Self.sampleBuffer(data: picture, format: formatDescription,
                                             presentationTime: presentationTime(packet.receivedAt)) else {
            return false
        }
        layer.enqueue(sample)
        return true
    }

    private func configureTimebase() {
        guard let displayLayer else { return }
        var timebase: CMTimebase?
        guard CMTimebaseCreateWithSourceClock(allocator: kCFAllocatorDefault,
                                              sourceClock: CMClockGetHostTimeClock(),
                                              timebaseOut: &timebase) == noErr,
              let timebase else { return }
        CMTimebaseSetTime(timebase, time: .zero)
        CMTimebaseSetRate(timebase, rate: 1.0)
        displayTimebase = timebase
        displayLayer.controlTimebase = timebase
        displayLayer.videoGravity = .resizeAspect
    }

    private func presentationTime(_ receivedAt: UInt64) -> CMTime {
        if timeOrigin == nil {
            timeOrigin = receivedAt
            if let displayTimebase {
                CMTimebaseSetTime(displayTimebase, time: .zero)
                CMTimebaseSetRate(displayTimebase, rate: 1.0)
            }
        }
        let elapsed = receivedAt >= timeOrigin! ? receivedAt - timeOrigin! : 0
        return CMTime(value: Int64(elapsed), timescale: 1_000_000_000)
    }

    private static func makeFormatDescription(sps: Data, pps: Data) -> CMFormatDescription? {
        var result: CMFormatDescription?
        let status = sps.withUnsafeBytes { spsBytes in
            pps.withUnsafeBytes { ppsBytes in
                guard let spsBase = spsBytes.bindMemory(to: UInt8.self).baseAddress,
                      let ppsBase = ppsBytes.bindMemory(to: UInt8.self).baseAddress else { return kCMFormatDescriptionError_InvalidParameter }
                let pointers: [UnsafePointer<UInt8>] = [spsBase, ppsBase]
                let sizes = [sps.count, pps.count]
                return pointers.withUnsafeBufferPointer { pointerBuffer in
                    sizes.withUnsafeBufferPointer { sizeBuffer in
                        CMVideoFormatDescriptionCreateFromH264ParameterSets(
                            allocator: kCFAllocatorDefault,
                            parameterSetCount: pointers.count,
                            parameterSetPointers: pointerBuffer.baseAddress!,
                            parameterSetSizes: sizeBuffer.baseAddress!,
                            nalUnitHeaderLength: 4,
                            formatDescriptionOut: &result)
                    }
                }
            }
        }
        return status == noErr ? result : nil
    }

    private static func sampleBuffer(data: Data, format: CMFormatDescription,
                                     presentationTime: CMTime) -> CMSampleBuffer? {
        var block: CMBlockBuffer?
        let createBlock = CMBlockBufferCreateWithMemoryBlock(
            allocator: kCFAllocatorDefault,
            memoryBlock: nil,
            blockLength: data.count,
            blockAllocator: kCFAllocatorDefault,
            customBlockSource: nil,
            offsetToData: 0,
            dataLength: data.count,
            flags: 0,
            blockBufferOut: &block)
        guard createBlock == kCMBlockBufferNoErr, let block else { return nil }
        let copyStatus = data.withUnsafeBytes { bytes in
            guard let base = bytes.baseAddress else { return kCMBlockBufferBadPointerParameterErr }
            return CMBlockBufferReplaceDataBytes(with: base, blockBuffer: block,
                                                 offsetIntoDestination: 0, dataLength: data.count)
        }
        guard copyStatus == kCMBlockBufferNoErr else { return nil }

        var timing = CMSampleTimingInfo(duration: CMTime(value: 1, timescale: 60),
                                        presentationTimeStamp: presentationTime,
                                        decodeTimeStamp: .invalid)
        var size = data.count
        var sample: CMSampleBuffer?
        let status = CMSampleBufferCreateReady(allocator: kCFAllocatorDefault,
                                               dataBuffer: block,
                                               formatDescription: format,
                                               sampleCount: 1,
                                               sampleTimingEntryCount: 1,
                                               sampleTimingArray: &timing,
                                               sampleSizeEntryCount: 1,
                                               sampleSizeArray: &size,
                                               sampleBufferOut: &sample)
        return status == noErr ? sample : nil
    }

    private static func nalUnits(in data: Data) -> [Data] {
        let bytes = [UInt8](data)
        func startCode(from index: Int) -> (offset: Int, length: Int)? {
            guard index < bytes.count else { return nil }
            var i = index
            while i + 2 < bytes.count {
                if bytes[i] == 0 && bytes[i + 1] == 0 {
                    if bytes[i + 2] == 1 { return (i, 3) }
                    if i + 3 < bytes.count && bytes[i + 2] == 0 && bytes[i + 3] == 1 { return (i, 4) }
                }
                i += 1
            }
            return nil
        }

        guard let first = startCode(from: 0) else { return [] }
        var units: [Data] = []
        var cursor = first.offset + first.length
        while cursor < bytes.count {
            guard let next = startCode(from: cursor) else {
                if cursor < bytes.count { units.append(Data(bytes[cursor..<bytes.count])) }
                break
            }
            if next.offset > cursor { units.append(Data(bytes[cursor..<next.offset])) }
            cursor = next.offset + next.length
        }
        return units.filter { !$0.isEmpty }
    }
}
