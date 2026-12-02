// SPDX-License-Identifier: GPL-2.0-only
import Foundation
import Network
import Combine

final class ViewerModel: ObservableObject {
    @Published var host: String
    @Published private(set) var status = "Searching for Switch Frame Tap on your network…"
    @Published private(set) var consoleStatus = ""
    @Published private(set) var isConnected = false
    @Published private(set) var hasVideo = false
    @Published var isMuted = false {
        didSet { audio.setMuted(isMuted) }
    }

    let video = SFTVideoRenderer()
    private let audio = SFTAudioPlayer()
    private let networkQueue = DispatchQueue(label: "io.github.tomasuribe.switchframetap.network", qos: .userInteractive)
    private var connection: NWConnection?
    private var discovery: NWListener?
    private var shouldReconnect = false
    private var discoveryConnected = false
    private var didRequestConnection = false
    private var hasSentVideo = false
    private var lastVideoSize = ""

    init() {
        host = UserDefaults.standard.string(forKey: "lastSwitchAddress") ?? ""
        startDiscovery()
    }

    func connect() {
        let target = host.trimmingCharacters(in: .whitespacesAndNewlines)
        guard Self.isIPv4(target) else {
            status = "Enter the Switch’s IPv4 address, shown in the Switch Frame Tap app."
            return
        }
        didRequestConnection = true
        UserDefaults.standard.set(target, forKey: "lastSwitchAddress")
        networkQueue.async { [weak self] in
            guard let self else { return }
            self.shouldReconnect = true
            self.openConnection(to: target)
        }
    }

    func disconnect() {
        networkQueue.async { [weak self] in
            guard let self else { return }
            self.shouldReconnect = false
            self.connection?.stateUpdateHandler = nil
            self.connection?.cancel()
            self.connection = nil
            self.video.reset()
            self.audio.reset()
            self.hasSentVideo = false
            self.lastVideoSize = ""
            Task { @MainActor in
                self.isConnected = false
                self.hasVideo = false
                self.consoleStatus = ""
                self.status = "Disconnected"
            }
        }
    }

    private func startDiscovery() {
        do {
            let listener = try NWListener(using: .udp, on: NWEndpoint.Port(rawValue: SFTBeacon.beaconPort)!)
            listener.newConnectionHandler = { [weak self] connection in
                guard let self else { connection.cancel(); return }
                connection.start(queue: self.networkQueue)
                self.receiveBeacon(on: connection)
            }
            listener.stateUpdateHandler = { [weak self] state in
                if case .failed(let error) = state {
                    Task { @MainActor in
                        if self?.host.isEmpty == true {
                            self?.status = "Auto-discovery unavailable; enter the Switch IP address. (\(error.localizedDescription))"
                        }
                    }
                }
            }
            discovery = listener
            listener.start(queue: networkQueue)
        } catch {
            status = "Auto-discovery unavailable; enter the Switch IP address."
        }
    }

    private func receiveBeacon(on connection: NWConnection) {
        connection.receiveMessage { [weak self, weak connection] content, _, _, error in
            guard let self, let connection else { return }
            if let content, let message = String(data: content, encoding: .ascii),
               let address = SFTBeacon.ipv4(in: message) {
                Task { @MainActor in
                    if self.host.isEmpty { self.host = address }
                    guard !self.discoveryConnected, !self.didRequestConnection else { return }
                    self.discoveryConnected = true
                    self.didRequestConnection = true
                    if self.host.isEmpty { self.host = address }
                    self.connectDiscovered(address)
                }
            }
            if error == nil {
                self.receiveBeacon(on: connection)
            } else {
                connection.cancel()
            }
        }
    }

    private func connectDiscovered(_ address: String) {
        host = address
        didRequestConnection = true
        UserDefaults.standard.set(address, forKey: "lastSwitchAddress")
        networkQueue.async { [weak self] in
            guard let self, !self.shouldReconnect else { return }
            self.shouldReconnect = true
            self.openConnection(to: address)
        }
    }

    private func openConnection(to address: String) {
        connection?.stateUpdateHandler = nil
        connection?.cancel()
        video.reset()
        audio.reset()
        hasSentVideo = false
        lastVideoSize = ""
        let parser = SFTProtocolReader()
        let tcp = NWProtocolTCP.Options()
        tcp.noDelay = true
        let parameters = NWParameters(tls: nil, tcp: tcp)
        let next = NWConnection(host: NWEndpoint.Host(address),
                                port: NWEndpoint.Port(rawValue: SFTBeacon.port)!, using: parameters)
        connection = next
        Task { @MainActor in
            self.isConnected = false
            self.hasVideo = false
            self.consoleStatus = ""
            self.status = "Connecting to \(address):9950…"
        }
        next.stateUpdateHandler = { [weak self, weak next] state in
            guard let self, let next else { return }
            switch state {
            case .ready:
                self.send(Data("SFTK".utf8), on: next, address: address)
                Task { @MainActor in
                    self.isConnected = true
                    self.status = "Connected. Start a game or open the HOME menu on the Switch."
                }
                self.receive(on: next, parser: parser, address: address)
            case .failed(let error):
                self.connectionFailed(error.localizedDescription, connection: next, address: address)
            case .cancelled:
                break
            case .setup, .preparing, .waiting(_):
                break
            @unknown default:
                break
            }
        }
        next.start(queue: networkQueue)
    }

    private func receive(on connection: NWConnection, parser: SFTProtocolReader, address: String) {
        connection.receive(minimumIncompleteLength: 1, maximumLength: 65_536) { [weak self, weak connection] data, _, complete, error in
            guard let self, let connection else { return }
            if let data, !data.isEmpty {
                do {
                    let packets = try parser.append(data)
                    for packet in packets { self.consume(packet) }
                } catch {
                    self.connectionFailed(error.localizedDescription, connection: connection,
                                          address: address)
                    return
                }
            }
            if let error {
                self.connectionFailed(error.localizedDescription, connection: connection,
                                      address: address)
            } else if complete {
                self.connectionFailed("The Switch closed the stream.", connection: connection,
                                      address: address)
            } else {
                self.receive(on: connection, parser: parser, address: address)
            }
        }
    }

    private func consume(_ packet: SFTPacket) {
        if packet.isStatus {
            let message = packet.statusReason == 0 ? "" : [packet.statusHead, packet.statusDetail]
                .filter { !$0.isEmpty }.joined(separator: "\n")
            Task { @MainActor in self.consoleStatus = message }
        } else if packet.isAudio {
            audio.enqueue(packet.data)
        } else if video.display(packet) {
            let size = "\(packet.width) × \(packet.height)"
            if !hasSentVideo || lastVideoSize != size {
                hasSentVideo = true
                lastVideoSize = size
                Task { @MainActor in
                    self.hasVideo = true
                    self.consoleStatus = ""
                    self.status = "Receiving \(size)"
                }
            }
        }
    }

    private func send(_ data: Data, on connection: NWConnection, address: String) {
        connection.send(content: data, completion: .contentProcessed { [weak self, weak connection] error in
            guard let self, let connection, let error else { return }
            self.connectionFailed(error.localizedDescription, connection: connection, address: address)
        })
    }

    private func connectionFailed(_ message: String, connection failed: NWConnection, address: String) {
        guard self.connection === failed else { return }
        failed.stateUpdateHandler = nil
        failed.cancel()
        self.connection = nil
        video.reset()
        audio.reset()
        hasSentVideo = false
        lastVideoSize = ""
        Task { @MainActor in
            self.isConnected = false
            self.hasVideo = false
            self.consoleStatus = ""
            self.status = "\(message) Reconnecting…"
        }
        guard shouldReconnect else { return }
        networkQueue.asyncAfter(deadline: .now() + 1.0) { [weak self] in
            guard let self, self.shouldReconnect, !address.isEmpty else { return }
            self.openConnection(to: address)
        }
    }

    private static func isIPv4(_ value: String) -> Bool {
        let parts = value.split(separator: ".", omittingEmptySubsequences: false)
        return parts.count == 4 && parts.allSatisfy {
            !$0.isEmpty && $0.count <= 3 && $0.allSatisfy(\.isNumber)
                && (Int($0).map { (0...255).contains($0) } ?? false)
        }
    }

    deinit {
        discovery?.cancel()
        connection?.cancel()
    }
}
