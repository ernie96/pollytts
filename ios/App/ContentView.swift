import AVFoundation
import SwiftUI
import UIKit

/// Speaks test text through the system, so it goes through the extension exactly as VoiceOver's
/// speech does.
final class Speaker: ObservableObject {
    private let synthesizer = AVSpeechSynthesizer()

    /// nil when spoken; otherwise why it could not be.
    func speak(_ text: String, voice: ManifestVoice) -> String? {
        guard let systemVoice = AVSpeechSynthesisVoice(identifier: voice.systemIdentifier) else {
            AVSpeechSynthesisProviderVoice.updateSpeechVoices()
            return "The system has not listed this voice yet. Try again in a few seconds, or restart the phone."
        }
        synthesizer.stopSpeaking(at: .immediate)
        let utterance = AVSpeechUtterance(string: text)
        utterance.voice = systemVoice
        synthesizer.speak(utterance)
        return nil
    }

    func stop() {
        synthesizer.stopSpeaking(at: .immediate)
    }
}

struct ContentView: View {
    @StateObject private var speaker = Speaker()
    @State private var voices: [ManifestVoice] = []
    @State private var selectedID = ""
    @State private var text = "This is a test of the Polly TTS voice."
    @State private var problem: String?

    var body: some View {
        NavigationStack {
            Form {
                voiceSection
                if !voices.isEmpty {
                    testSection
                }
                Section("Using the voice") {
                    Text(Self.settingsHelp)
                }
            }
            .navigationTitle("Polly TTS")
        }
        .onAppear(perform: loadVoices)
    }

    private var voiceSection: some View {
        Section("Voices in this app") {
            if voices.isEmpty {
                Text("No voice. Add one with add_voice.py before installing (see the README).")
            } else {
                ForEach(voices) { v in
                    VStack(alignment: .leading) {
                        Text(v.name)
                        Text("\(Self.languageName(v.language)), \(v.engine == "neural" ? "neural" : "Ivona")")
                            .font(.subheadline)
                            .foregroundStyle(.secondary)
                    }
                    .accessibilityElement(children: .combine)
                }
            }
        }
    }

    private var testSection: some View {
        Section("Test") {
            if voices.count > 1 {
                Picker("Voice", selection: $selectedID) {
                    ForEach(voices) { v in
                        Text(v.name).tag(v.id)
                    }
                }
            }
            TextField("Text to speak", text: $text, axis: .vertical)
                .lineLimit(1...6)
            Button("Speak") {
                guard let voice = voices.first(where: { $0.id == selectedID }) ?? voices.first else { return }
                problem = speaker.speak(text, voice: voice)
                if let message = problem {
                    UIAccessibility.post(notification: .announcement, argument: message)
                }
            }
            .disabled(text.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty)
            Button("Stop") { speaker.stop() }
            if let message = problem {
                Text(message)
            }
        }
    }

    private func loadVoices() {
        guard let folder = VoiceManifest.dataFolderFromHostApp() else { return }
        voices = VoiceManifest.load(from: folder)
        if selectedID.isEmpty { selectedID = voices.first?.id ?? "" }
    }

    private static func languageName(_ code: String) -> String {
        Locale.current.localizedString(forIdentifier: code) ?? code
    }

    static let settingsHelp = """
        VoiceOver: open Settings, then Accessibility, VoiceOver, Speech, Voice. Choose the voice's \
        language, then the voice name.

        Speak Selection and Speak Screen: open Settings, then Accessibility, Spoken Content, Voices. \
        Choose the language, then the voice name.

        The first sentence after choosing the voice can take a few seconds while the voice loads.
        """
}
