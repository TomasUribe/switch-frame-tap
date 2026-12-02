// SPDX-License-Identifier: GPL-2.0-only
import XCTest
@testable import SwitchFrameTap

final class SFTProtocolTests: XCTestCase {
    func testInterleavedAudioAndVideoAcrossFragmentedReads() throws {
        let audio = Data([1, 2, 3, 4, 5, 6, 7, 8])
        let video = Data([0, 0, 0, 1, 0x67, 0x64, 0, 0, 1, 0x68, 0x12, 0, 0, 1, 0x65, 9])
        var bytes = packet(flags: 8, width: 48_000, height: 2, sequence: 1, payload: audio)
        bytes.append(packet(flags: 6, width: 1_280, height: 720, sequence: 2, payload: video))
        let reader = SFTProtocolReader()

        XCTAssertTrue(try reader.append(bytes.subdata(in: 0..<17)).isEmpty)
        let first = try reader.append(bytes.subdata(in: 17..<40))
        XCTAssertEqual(first.count, 1)
        XCTAssertTrue(first[0].isAudio)
        XCTAssertTrue(try reader.append(bytes.subdata(in: 40..<55)).isEmpty)
        let parsed = try reader.append(bytes.subdata(in: 55..<bytes.count))

        XCTAssertEqual(parsed.count, 1)
        XCTAssertTrue(parsed[0].isKeyframe)
        XCTAssertEqual(parsed[0].sequence, 2)
        XCTAssertEqual(parsed[0].data, video)
    }

    func testKeepaliveAndStatusAreAccepted() throws {
        var status = Data(repeating: 0, count: 192)
        status.replaceSubrange(0..<4, with: [1, 0, 0, 0])
        status.replaceSubrange(4..<8, with: [1, 0, 0, 0])
        let head = Data("No game is running".utf8)
        status.replaceSubrange(8..<(8 + head.count), with: head)
        let reader = SFTProtocolReader()
        var bytes = packet(flags: 128, width: 0, height: 0, sequence: 0, payload: Data())
        bytes.append(packet(flags: 24 | 128, width: 0, height: 0, sequence: 4, payload: status))
        let packets = try reader.append(bytes)
        XCTAssertEqual(packets.count, 1)
        XCTAssertTrue(packets[0].isStatus)
        XCTAssertEqual(packets[0].statusReason, 1)
        XCTAssertEqual(packets[0].statusHead, "No game is running")
    }

    func testRejectsUnsupportedAudioAndOversizedVideo() throws {
        let reader = SFTProtocolReader()
        XCTAssertThrowsError(try reader.append(packet(flags: 8, width: 44_100, height: 2,
                                                        sequence: 0, payload: Data([1, 2, 3, 4]))))
        reader.reset()
        let oversized = header(flags: 6, width: 1_280, height: 720, sequence: 0, length: 8 * 1024 * 1024 + 1)
        XCTAssertThrowsError(try reader.append(oversized))
    }

    func testBeaconValidation() {
        XCTAssertEqual(SFTBeacon.ipv4(in: "SFTAP1 192.168.1.3 9950 Switch Frame Tap"), "192.168.1.3")
        XCTAssertNil(SFTBeacon.ipv4(in: "OTHER 192.168.1.3 9950"))
        XCTAssertNil(SFTBeacon.ipv4(in: "SFTAP1 300.1.1.1 9950"))
    }

    private func packet(flags: UInt16, width: UInt32, height: UInt32,
                        sequence: UInt32, payload: Data) -> Data {
        var bytes = header(flags: flags, width: width, height: height, sequence: sequence,
                           length: UInt32(payload.count))
        bytes.append(payload)
        return bytes
    }

    private func header(flags: UInt16, width: UInt32, height: UInt32,
                       sequence: UInt32, length: UInt32) -> Data {
        var bytes = Data(repeating: 0, count: 32)
        put32(0x5254_4653, into: &bytes, at: 0)
        put16(2, into: &bytes, at: 4)
        put16(flags, into: &bytes, at: 6)
        put32(width, into: &bytes, at: 8)
        put32(height, into: &bytes, at: 12)
        put32(25_000, into: &bytes, at: 16)
        put32(length, into: &bytes, at: 20)
        put32(sequence, into: &bytes, at: 28)
        return bytes
    }

    private func put16(_ value: UInt16, into data: inout Data, at offset: Int) {
        data[offset] = UInt8(truncatingIfNeeded: value)
        data[offset + 1] = UInt8(truncatingIfNeeded: value >> 8)
    }

    private func put32(_ value: UInt32, into data: inout Data, at offset: Int) {
        for index in 0..<4 { data[offset + index] = UInt8(truncatingIfNeeded: value >> (index * 8)) }
    }
}
