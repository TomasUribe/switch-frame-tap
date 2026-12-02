// SPDX-License-Identifier: GPL-2.0-only
import SwiftUI

struct ContentView: View {
    @StateObject private var model = ViewerModel()
    @State private var showingSettings = false

    var body: some View {
        ZStack {
            Color.black.ignoresSafeArea()
            VideoSurface(renderer: model.video).ignoresSafeArea()

            VStack(spacing: 0) {
                HStack {
                    if model.hasVideo {
                        Text("Switch Frame Tap · \(model.status)")
                            .font(.caption.weight(.medium))
                            .padding(.horizontal, 12).padding(.vertical, 8)
                            .background(.black.opacity(0.65), in: Capsule())
                        if !model.consoleStatus.isEmpty {
                            Text(model.consoleStatus)
                                .font(.caption)
                                .lineLimit(2)
                                .padding(.horizontal, 12).padding(.vertical, 8)
                                .background(.black.opacity(0.65), in: RoundedRectangle(cornerRadius: 12))
                        }
                        Spacer()
                        Button {
                            model.isMuted.toggle()
                        } label: {
                            Image(systemName: model.isMuted ? "speaker.slash.fill" : "speaker.wave.2.fill")
                                .frame(width: 42, height: 42)
                        }
                        .accessibilityLabel(model.isMuted ? "Unmute game audio" : "Mute game audio")
                        .background(.black.opacity(0.65), in: Circle())
                        Button { showingSettings = true } label: {
                            Image(systemName: "gearshape.fill").frame(width: 42, height: 42)
                        }
                        .accessibilityLabel("Settings")
                        .background(.black.opacity(0.65), in: Circle())
                    }
                }
                .padding()
                Spacer()
                if !model.hasVideo {
                    connectionCard
                        .padding(.horizontal, 24)
                        .padding(.bottom, 32)
                }
            }
        }
        .sheet(isPresented: $showingSettings) {
            settingsSheet
                .presentationDetents([.medium, .large])
                .presentationDragIndicator(.visible)
        }
    }

    private var connectionCard: some View {
        VStack(alignment: .leading, spacing: 16) {
            HStack(spacing: 10) {
                Image(systemName: "dot.radiowaves.left.and.right")
                    .foregroundStyle(Color.green)
                Text("Switch Frame Tap")
                    .font(.title2.bold())
                Spacer()
                Text("v0.7.23")
                    .font(.caption.monospaced())
                    .foregroundStyle(.secondary)
            }
            Text(model.consoleStatus.isEmpty ? model.status : model.consoleStatus)
                .font(.subheadline)
                .foregroundStyle(.white.opacity(0.82))
                .fixedSize(horizontal: false, vertical: true)

            HStack(spacing: 10) {
                TextField("Switch IP address", text: $model.host)
                    .keyboardType(.numbersAndPunctuation)
                    .textInputAutocapitalization(.never)
                    .autocorrectionDisabled()
                    .padding(.horizontal, 14)
                    .frame(height: 48)
                    .background(.white.opacity(0.08), in: RoundedRectangle(cornerRadius: 12))
                Button(model.isConnected ? "Disconnect" : "Connect") {
                    if model.isConnected { model.disconnect() } else { model.connect() }
                }
                .font(.headline)
                .foregroundStyle(.black)
                .padding(.horizontal, 18)
                .frame(height: 48)
                .background(Color.green, in: RoundedRectangle(cornerRadius: 12))
            }
            Text("Use Network connection on the Switch. Both devices must be on the same local network.")
                .font(.caption)
                .foregroundStyle(.secondary)
        }
        .padding(20)
        .frame(maxWidth: 520)
        .background(.ultraThinMaterial, in: RoundedRectangle(cornerRadius: 22))
        .overlay(RoundedRectangle(cornerRadius: 22).stroke(.white.opacity(0.12), lineWidth: 1))
    }

    private var settingsSheet: some View {
        NavigationStack {
            Form {
                Section("Connection") {
                    TextField("Switch IP address", text: $model.host)
                        .keyboardType(.numbersAndPunctuation)
                        .textInputAutocapitalization(.never)
                        .autocorrectionDisabled()
                    HStack {
                        Image(systemName: model.isConnected ? "checkmark.circle.fill" : "circle.dashed")
                            .foregroundStyle(model.isConnected ? .green : .secondary)
                        Text(model.status)
                    }
                    if !model.consoleStatus.isEmpty {
                        Text(model.consoleStatus).foregroundStyle(.secondary)
                    }
                    Button(model.isConnected ? "Disconnect" : "Connect") {
                        if model.isConnected { model.disconnect() } else { model.connect() }
                    }
                }
                Section("Playback") {
                    Toggle("Game audio", isOn: Binding(
                        get: { !model.isMuted },
                        set: { model.isMuted = !$0 }
                    ))
                }
                Section {
                    LabeledContent("Version", value: "0.7.23 · iOS preview")
                    Link("Upstream project", destination: URL(string: "https://github.com/TomasUribe/switch-frame-tap")!)
                }
            }
            .navigationTitle("Settings")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .navigationBarTrailing) {
                    Button("Done") { showingSettings = false }
                }
            }
        }
        .preferredColorScheme(.dark)
    }
}
