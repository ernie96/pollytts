import Foundation

/// One voice as listed in VoiceData/voices.json, which ios/add_voice.py writes into the extension.
/// The host app compiles this file too, so both read the list the same way.
struct ManifestVoice: Codable, Identifiable, Hashable {
    let id: String
    let name: String
    let language: String
    let engine: String
    let gender: String
    let sampleRate: Int

    enum CodingKeys: String, CodingKey {
        case id, name, language, engine, gender
        case sampleRate = "sample_rate"
    }

    /// The identifier the system uses for this voice (AVSpeechSynthesisVoice.identifier).
    var systemIdentifier: String { VoiceManifest.identifierPrefix + id }
}

private struct ManifestFile: Codable {
    let voices: [ManifestVoice]
}

enum VoiceManifest {
    static let identifierPrefix = "land.melendez.pollytts.voice."
    static let dataFolderName = "VoiceData"
    static let extensionName = "PollyVoice.appex"

    /// VoiceData inside the extension bundle. From the host app the extension is in PlugIns.
    static func dataFolder(in extensionBundle: Bundle) -> URL {
        extensionBundle.bundleURL.appendingPathComponent(dataFolderName, isDirectory: true)
    }

    static func dataFolderFromHostApp() -> URL? {
        guard let plugIns = Bundle.main.builtInPlugInsURL else { return nil }
        return plugIns.appendingPathComponent(extensionName, isDirectory: true)
            .appendingPathComponent(dataFolderName, isDirectory: true)
    }

    /// The voices in a VoiceData folder; empty when no voice has been added.
    static func load(from dataFolder: URL) -> [ManifestVoice] {
        let url = dataFolder.appendingPathComponent("voices.json")
        guard let data = try? Data(contentsOf: url),
              let file = try? JSONDecoder().decode(ManifestFile.self, from: data)
        else { return [] }
        return file.voices
    }
}
