import Foundation
import os

/// Owns the C++ engines (ios/core/polly_ios.h). Speech runs on one serial queue; stop() may be
/// called from any thread.
final class PollyEngine {
    static let log = Logger(subsystem: "land.melendez.pollytts.voice", category: "engine")
    private static let errorSize = 512

    private let dataFolder: URL
    private let queue = DispatchQueue(label: "land.melendez.pollytts.engine", qos: .userInitiated)
    private var engines: OpaquePointer?
    private var loadedVoice: String?
    private var createError: String?

    init(dataFolder: URL) {
        self.dataFolder = dataFolder
    }

    deinit {
        if let e = engines { polly_destroy(e) }
    }

    /// Context handed to the C callbacks.
    private final class Delivery {
        let queue: SampleQueue
        let generation: Int
        let outputRate: Double
        var inputRate: Double = 0
        var resampler = LinearResampler()

        init(queue: SampleQueue, generation: Int, outputRate: Double) {
            self.queue = queue
            self.generation = generation
            self.outputRate = outputRate
        }
    }

    /// Speaks text into `samples` (generation from SampleQueue.begin()). Runs asynchronously;
    /// SampleQueue.finish is called when the utterance ends for any reason.
    func speak(text: String, voiceID: String, rate: Double, pitch: Double,
               into samples: SampleQueue, generation: Int, outputRate: Double) {
        queue.async { [self] in
            defer { samples.finish(generation: generation) }
            guard let engines = startEngines(), ensureLoaded(voiceID, engines: engines) else { return }
            let delivery = Delivery(queue: samples, generation: generation, outputRate: outputRate)
            let context = Unmanaged.passRetained(delivery)
            defer { context.release() }
            var error = [CChar](repeating: 0, count: Self.errorSize)
            let status = polly_speak(engines, voiceID, rate, pitch, text, { ctx, sampleRate in
                guard let ctx else { return 0 }
                let d = Unmanaged<Delivery>.fromOpaque(ctx).takeUnretainedValue()
                d.inputRate = Double(sampleRate)
                return 1
            }, { ctx, pcm, count in
                guard let ctx, let pcm else { return 0 }
                let d = Unmanaged<Delivery>.fromOpaque(ctx).takeUnretainedValue()
                let input = UnsafeBufferPointer(start: pcm, count: count).map { Float($0) / 32768 }
                let output = d.resampler.convert(input, from: d.inputRate, to: d.outputRate)
                return d.queue.append(output, generation: d.generation) ? 1 : 0
            }, context.toOpaque(), &error, Self.errorSize)
            if Int(status) != Int(POLLY_SPEAK_DONE) && Int(status) != Int(POLLY_SPEAK_STOPPED) {
                Self.log.error("speak failed (\(status)): \(String(cString: error), privacy: .public)")
            }
        }
    }

    /// Starts the engine and loads a voice in the background, so the first request does not wait
    /// for it (loading takes seconds).
    func prepare(voiceID: String) {
        queue.async { [self] in
            if let engines = startEngines() { _ = ensureLoaded(voiceID, engines: engines) }
        }
    }

    func stop() {
        // polly_stop is safe while polly_speak runs on the queue; engines is set once and kept.
        if let e = engines { polly_stop(e) }
    }

    private func startEngines() -> OpaquePointer? {
        if let e = engines { return e }
        if createError != nil { return nil }
        let state = FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask)[0]
            .appendingPathComponent("PollyTTS", isDirectory: true)
        try? FileManager.default.createDirectory(at: state, withIntermediateDirectories: true)
        var error = [CChar](repeating: 0, count: Self.errorSize)
        engines = polly_create(dataFolder.path, state.path, &error, Self.errorSize)
        if engines == nil {
            createError = String(cString: error)
            Self.log.error("cannot start: \(self.createError ?? "", privacy: .public)")
        }
        return engines
    }

    private func ensureLoaded(_ voiceID: String, engines: OpaquePointer) -> Bool {
        if loadedVoice == voiceID { return true }
        var error = [CChar](repeating: 0, count: Self.errorSize)
        guard polly_load(engines, voiceID, &error, Self.errorSize) != 0 else {
            Self.log.error("cannot load \(voiceID, privacy: .public): \(String(cString: error), privacy: .public)")
            return false
        }
        loadedVoice = voiceID
        return true
    }
}

/// Converts between sample rates by linear interpolation. Only used when the engine's rate
/// differs from the audio unit's output format.
struct LinearResampler {
    private var last: Float = 0
    private var position: Double = 0  // position of the next output sample, in input samples

    mutating func convert(_ input: [Float], from inRate: Double, to outRate: Double) -> [Float] {
        guard inRate > 0, outRate > 0, inRate != outRate, !input.isEmpty else { return input }
        let step = inRate / outRate
        var out: [Float] = []
        out.reserveCapacity(Int(Double(input.count) / step) + 2)
        // Index -1 is the last sample of the previous chunk.
        while position < Double(input.count - 1) {
            let i = Int(position.rounded(.down))
            let frac = Float(position - Double(i))
            let a = i < 0 ? last : input[i]
            let b = input[i + 1]
            out.append(a + (b - a) * frac)
            position += step
        }
        position -= Double(input.count)
        last = input[input.count - 1]
        return out
    }
}
