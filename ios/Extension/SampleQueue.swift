import Foundation

/// Audio waiting to be rendered. The engine thread appends; the render block takes.
/// Each utterance has a generation number so audio from a cancelled utterance is dropped.
final class SampleQueue {
    /// Played audio is removed from the front once this many samples have been read.
    private static let compactThreshold = 1 << 16
    private let lock = NSLock()
    private var samples: [Float] = []
    private var readIndex = 0
    private var generation = 0
    private var finished = true

    /// Starts a new utterance and returns its generation.
    func begin() -> Int {
        lock.lock()
        defer { lock.unlock() }
        generation += 1
        samples.removeAll(keepingCapacity: true)
        readIndex = 0
        finished = false
        return generation
    }

    /// Drops all pending audio and marks the utterance as finished.
    func cancel() {
        lock.lock()
        defer { lock.unlock() }
        generation += 1
        samples.removeAll(keepingCapacity: true)
        readIndex = 0
        finished = true
    }

    /// Adds audio for an utterance. Returns false when that utterance was cancelled.
    func append(_ new: [Float], generation gen: Int) -> Bool {
        lock.lock()
        defer { lock.unlock() }
        guard gen == generation else { return false }
        if readIndex > 0 && readIndex == samples.count {
            samples.removeAll(keepingCapacity: true)
            readIndex = 0
        } else if readIndex >= Self.compactThreshold {
            samples.removeFirst(readIndex)
            readIndex = 0
        }
        samples.append(contentsOf: new)
        return true
    }

    func finish(generation gen: Int) {
        lock.lock()
        defer { lock.unlock() }
        if gen == generation { finished = true }
    }

    /// Copies up to `count` samples into `out` and zero-fills the rest.
    /// Returns how many were copied and whether the utterance has no more audio coming.
    func take(into out: UnsafeMutablePointer<Float>, count: Int) -> (copied: Int, done: Bool) {
        lock.lock()
        defer { lock.unlock() }
        let available = samples.count - readIndex
        let n = min(available, count)
        if n > 0 {
            samples.withUnsafeBufferPointer { buf in
                out.update(from: buf.baseAddress! + readIndex, count: n)
            }
            readIndex += n
        }
        if n < count {
            (out + n).update(repeating: 0, count: count - n)
        }
        return (n, finished && readIndex == samples.count)
    }
}
