import AVFoundation
import SwiftUI

@main
struct PollyTTSApp: App {
    init() {
        // Tells the system to read the extension's voice list again (after install or update).
        AVSpeechSynthesisProviderVoice.updateSpeechVoices()
    }

    var body: some Scene {
        WindowGroup {
            ContentView()
        }
    }
}
