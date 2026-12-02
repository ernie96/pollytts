import AVFoundation
import os

/// The speech synthesis audio unit the system loads for VoiceOver, Spoken Content and
/// AVSpeechSynthesizer. Voices come from VoiceData/voices.json; speech is made by the C++ core
/// in this process and handed to the system through the render block.
public final class PollySynthesisAudioUnit: AVSpeechSynthesisProviderAudioUnit {
    private static let log = Logger(subsystem: "land.melendez.pollytts.voice", category: "audiounit")

    private let manifestVoices: [ManifestVoice]
    private let engine: PollyEngine
    private let samples = SampleQueue()
    private let format: AVAudioFormat
    private var outputBus: AUAudioUnitBus!
    private var busArray: AUAudioUnitBusArray!

    public override init(componentDescription: AudioComponentDescription,
                         options: AudioComponentInstantiationOptions = []) throws {
        let bundle = Bundle(for: PollySynthesisAudioUnit.self)
        let dataFolder = VoiceManifest.dataFolder(in: bundle)
        manifestVoices = VoiceManifest.load(from: dataFolder)
        engine = PollyEngine(dataFolder: dataFolder)
        // One engine per app package, so every voice has the same rate (neural 24000, Ivona 22050).
        let rate = Double(manifestVoices.first?.sampleRate ?? 22050)
        guard let format = AVAudioFormat(standardFormatWithSampleRate: rate, channels: 1) else {
            throw NSError(domain: NSOSStatusErrorDomain, code: Int(kAudioUnitErr_FormatNotSupported))
        }
        self.format = format
        try super.init(componentDescription: componentDescription, options: options)
        outputBus = try AUAudioUnitBus(format: format)
        outputBus.maximumChannelCount = 1
        busArray = AUAudioUnitBusArray(audioUnit: self, busType: .output, busses: [outputBus])
        if let first = manifestVoices.first {
            engine.prepare(voiceID: first.id)
        }
    }

    public override var outputBusses: AUAudioUnitBusArray { busArray }

    public override var speechVoices: [AVSpeechSynthesisProviderVoice] {
        get {
            manifestVoices.map { v in
                AVSpeechSynthesisProviderVoice(name: v.name, identifier: v.systemIdentifier,
                                               primaryLanguages: [v.language], supportedLanguages: [v.language])
            }
        }
        set {}
    }

    public override func synthesizeSpeechRequest(_ speechRequest: AVSpeechSynthesisProviderRequest) {
        engine.stop()
        let ssml = speechRequest.ssmlRepresentation
        let text = AVSpeechUtterance(ssmlRepresentation: ssml)?.speechString ?? SSML.plainText(ssml)
        let identifier = speechRequest.voice.identifier
        let voiceID = identifier.hasPrefix(VoiceManifest.identifierPrefix)
            ? String(identifier.dropFirst(VoiceManifest.identifierPrefix.count))
            : (manifestVoices.first?.id ?? "")
        let generation = samples.begin()
        engine.speak(text: text, voiceID: voiceID, rate: SSML.prosody("rate", in: ssml),
                     pitch: SSML.prosody("pitch", in: ssml), into: samples, generation: generation,
                     outputRate: format.sampleRate)
    }

    public override func cancelSpeechRequest() {
        samples.cancel()
        engine.stop()
    }

    public override var internalRenderBlock: AUInternalRenderBlock {
        let samples = self.samples
        return { actionFlags, _, frameCount, _, outputData, _, _ in
            let buffers = UnsafeMutableAudioBufferListPointer(outputData)
            guard let first = buffers.first, let data = first.mData else { return kAudioUnitErr_InvalidParameter }
            let out = data.assumingMemoryBound(to: Float.self)
            let count = Int(frameCount)
            let result = samples.take(into: out, count: count)
            for i in 0..<buffers.count {
                buffers[i].mDataByteSize = UInt32(count * MemoryLayout<Float>.size)
                if i > 0, let other = buffers[i].mData {
                    other.copyMemory(from: data, byteCount: count * MemoryLayout<Float>.size)
                }
            }
            if result.done {
                actionFlags.pointee = .offlineUnitRenderAction_Complete
            }
            return noErr
        }
    }
}

/// Small helpers for the SSML the system sends.
enum SSML {
    /// Text without tags, for when AVSpeechUtterance cannot parse the SSML.
    static func plainText(_ ssml: String) -> String {
        let stripped = ssml.replacingOccurrences(of: "<[^>]+>", with: " ", options: .regularExpression)
        return stripped
            .replacingOccurrences(of: "&lt;", with: "<")
            .replacingOccurrences(of: "&gt;", with: ">")
            .replacingOccurrences(of: "&quot;", with: "\"")
            .replacingOccurrences(of: "&apos;", with: "'")
            .replacingOccurrences(of: "&amp;", with: "&")
    }

    /// A prosody attribute as a factor (1.0 = normal). Accepts "150%", "+20%", "-10%" and plain
    /// numbers; anything else, or no attribute, gives 1.0.
    static func prosody(_ attribute: String, in ssml: String) -> Double {
        let pattern = "<prosody[^>]*\\b\(attribute)\\s*=\\s*\"([^\"]+)\""
        guard let regex = try? NSRegularExpression(pattern: pattern),
              let match = regex.firstMatch(in: ssml, range: NSRange(ssml.startIndex..., in: ssml)),
              let range = Range(match.range(at: 1), in: ssml)
        else { return 1.0 }
        let value = ssml[range].trimmingCharacters(in: .whitespaces)
        if value.hasSuffix("%") {
            let body = value.dropLast()
            guard let n = Double(body) else { return 1.0 }
            if body.hasPrefix("+") || body.hasPrefix("-") { return max(0.1, 1.0 + n / 100) }
            return max(0.1, n / 100)
        }
        if let n = Double(value), n > 0 { return n }
        return 1.0
    }
}
