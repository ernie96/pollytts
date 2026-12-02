import CoreAudioKit

/// The extension's principal class (NSExtensionPrincipalClass in project.yml). The system asks it
/// for the audio unit; the extension has no visible interface.
public final class AudioUnitViewController: AUViewController, AUAudioUnitFactory {
    private var audioUnit: PollySynthesisAudioUnit?

    public func createAudioUnit(with componentDescription: AudioComponentDescription) throws -> AUAudioUnit {
        let unit = try PollySynthesisAudioUnit(componentDescription: componentDescription, options: [])
        audioUnit = unit
        return unit
    }
}
