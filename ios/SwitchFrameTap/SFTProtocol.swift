// SPDX-License-Identifier: GPL-2.0-only
import Foundation

struct SFTPacket {
    static let video = 2
    static let key = 4
    static let audio = 8
    static let status = 16

    let flags: Int
    let width: Int
    let height: Int
    let sequence: UInt32
    let consoleAgeUs: UInt32
    let receivedAt: UInt64
    let data: Data

    var isKeyframe: Bool { flags & Self.key != 0 }
    var isAudio: Bool { flags & Self.audio != 0 && flags & Self.status == 0 }
    var isStatus: Bool { flags & Self.status != 0 }

    var statusReason: UInt32 {
        guard data.count >= 8 else { return 0 }
        return Self.u32(data, at: 4)
    }

    var statusHead: String { Self.cString(data, at: 8, maxLength: 64) }
    var statusDetail: String { Self.cString(data, at: 72, maxLength: 120) }

    private static func cString(_ data: Data, at offset: Int, maxLength: Int) -> String {
        guard offset < data.count else { return "" }
        let end = min(data.count, offset + maxLength)
        let bytes = data[offset..<end]
        let nul = bytes.firstIndex(of: 0) ?? end
        return String(decoding: data[offset..<nul], as: UTF8.self)
    }

    fileprivate static func u32(_ data: Data, at offset: Int) -> UInt32 {
        UInt32(data[offset])
            | (UInt32(data[offset + 1]) << 8)
            | (UInt32(data[offset + 2]) << 16)
            | (UInt32(data[offset + 3]) << 24)
    }

    fileprivate static func u16(_ data: Data, at offset: Int) -> UInt16 {
        UInt16(data[offset]) | (UInt16(data[offset + 1]) << 8)
    }
}

enum SFTProtocolError: LocalizedError {
    case invalidHeader
    case unsupportedVersion
    case invalidFlags
    case invalidStatus
    case invalidAudio
    case invalidVideo

    var errorDescription: String? {
        switch self {
        case .invalidHeader: return "The Switch sent an invalid stream header."
        case .unsupportedVersion: return "This viewer requires SFTR protocol v2. Update Switch Frame Tap on the console."
        case .invalidFlags: return "The Switch sent an unsupported stream format."
        case .invalidStatus: return "The Switch sent an invalid status packet."
        case .invalidAudio: return "The Switch sent unsupported audio (expected 48 kHz stereo PCM)."
        case .invalidVideo: return "The Switch sent an invalid or oversized H.264 frame."
        }
    }
}

/// Incremental SFTR v2 parser. TCP reads may split a header/payload or combine
/// several packets; this keeps those boundaries independent of read boundaries.
final class SFTProtocolReader {
    private static let headerLength = 32
    private static let maxVideo = 8 * 1024 * 1024
    private static let maxAudio = 65_536
    private static let maxStatus = 4_096
    private static let allowedFlags = SFTPacket.video | SFTPacket.key | SFTPacket.audio
        | SFTPacket.status | 32 | 64

    private var buffer = Data()
    private var readOffset = 0
    private var lastPacketReceivedAt: UInt64 = 0

    func reset() {
        buffer.removeAll(keepingCapacity: true)
        readOffset = 0
        lastPacketReceivedAt = 0
    }

    func append(_ data: Data, receivedAt: UInt64 = DispatchTime.now().uptimeNanoseconds) throws -> [SFTPacket] {
        buffer.append(data)
        var result: [SFTPacket] = []

        while buffer.count - readOffset >= Self.headerLength {
            let header = readOffset
            guard SFTPacket.u32(buffer, at: header) == 0x5254_4653 else {
                throw SFTProtocolError.invalidHeader
            }
            guard SFTPacket.u16(buffer, at: header + 4) == 2 else {
                throw SFTProtocolError.unsupportedVersion
            }

            let rawFlags = Int(SFTPacket.u16(buffer, at: header + 6))
            let flags = rawFlags & ~128
            let width = Int(SFTPacket.u32(buffer, at: header + 8))
            let height = Int(SFTPacket.u32(buffer, at: header + 12))
            let age = SFTPacket.u32(buffer, at: header + 16)
            let payloadLengthValue = SFTPacket.u32(buffer, at: header + 20)
            let sequence = SFTPacket.u32(buffer, at: header + 28)

            // The console's empty USB keepalive may carry the input flag.
            if flags == 0 && payloadLengthValue == 0 {
                readOffset += Self.headerLength
                continue
            }
            guard flags & ~Self.allowedFlags == 0 else { throw SFTProtocolError.invalidFlags }

            let payloadLength: Int
            if flags & SFTPacket.status != 0 {
                guard flags == (SFTPacket.audio | SFTPacket.status),
                      payloadLengthValue >= 8,
                      payloadLengthValue <= Self.maxStatus else {
                    throw SFTProtocolError.invalidStatus
                }
                payloadLength = Int(payloadLengthValue)
            } else if flags & SFTPacket.audio != 0 {
                guard flags == SFTPacket.audio,
                      width == 48_000,
                      height == 2,
                      payloadLengthValue > 0,
                      payloadLengthValue <= Self.maxAudio,
                      payloadLengthValue % 4 == 0 else {
                    throw SFTProtocolError.invalidAudio
                }
                payloadLength = Int(payloadLengthValue)
            } else {
                guard flags & SFTPacket.video != 0,
                      width >= 16, width <= 1_920, width.isMultiple(of: 2),
                      height >= 16, height <= 1_088, height.isMultiple(of: 2),
                      payloadLengthValue > 0,
                      payloadLengthValue <= Self.maxVideo else {
                    throw SFTProtocolError.invalidVideo
                }
                payloadLength = Int(payloadLengthValue)
            }

            let packetEnd = header + Self.headerLength + payloadLength
            guard packetEnd <= buffer.count else { break }
            let payloadStart = header + Self.headerLength
            let payload = buffer.subdata(in: payloadStart..<packetEnd)
            let packetReceivedAt = max(receivedAt, lastPacketReceivedAt &+ 1)
            result.append(SFTPacket(flags: flags, width: width, height: height,
                                    sequence: sequence, consoleAgeUs: age,
                                    receivedAt: packetReceivedAt, data: payload))
            lastPacketReceivedAt = packetReceivedAt
            readOffset = packetEnd
        }

        compactBufferIfNeeded()
        return result
    }

    private func compactBufferIfNeeded() {
        guard readOffset > 0 else { return }
        if readOffset == buffer.count {
            buffer.removeAll(keepingCapacity: true)
            readOffset = 0
        } else if readOffset >= 64 * 1024 {
            buffer.removeSubrange(0..<readOffset)
            readOffset = 0
        }
    }
}

enum SFTBeacon {
    static let port: UInt16 = 9_950
    static let beaconPort: UInt16 = 9_951

    static func ipv4(in message: String) -> String? {
        let fields = message.split(whereSeparator: { $0.isWhitespace })
        guard fields.count >= 3, fields[0] == "SFTAP1", fields[2] == "9950" else { return nil }
        let parts = fields[1].split(separator: ".", omittingEmptySubsequences: false)
        guard parts.count == 4,
              parts.allSatisfy({ !$0.isEmpty && $0.count <= 3 && $0.allSatisfy(\.isNumber) }),
              parts.allSatisfy({ Int($0).map { (0...255).contains($0) } ?? false }) else { return nil }
        return String(fields[1])
    }
}
