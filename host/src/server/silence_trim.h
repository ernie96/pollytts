// Trims the silence engines put before and after speech. Neural voices end each utterance with
// about 170 ms of silence and start with about 50 ms; a screen reader waits for that silence to play
// before it speaks the next item. Pauses inside the speech are kept as they are.
//
// Streaming: push() returns what can be sent now. Quiet samples after the last loud one are held
// back until either more speech arrives (then they are sent, so pauses keep their length) or the
// utterance ends (then only kTailKeepMs of them are sent).
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <vector>

namespace pollyhost {

class SilenceTrimmer {
public:
    static constexpr int kThreshold = 300;    // |sample| above this is speech (about -40 dBFS)
    static constexpr int kLeadKeepMs = 5;     // kept before the first speech sample
    static constexpr int kTailKeepMs = 20;    // kept after the last speech sample

    explicit SilenceTrimmer(int sample_rate)
        : lead_keep_(static_cast<size_t>(sample_rate) * kLeadKeepMs / 1000),
          tail_keep_(static_cast<size_t>(sample_rate) * kTailKeepMs / 1000) {}

    void push(const int16_t* s, size_t n, std::vector<int16_t>& out) {
        for (size_t i = 0; i < n; ++i) {
            const bool loud = std::abs(static_cast<int>(s[i])) > kThreshold;
            if (!started_) {
                if (!loud) {
                    lead_.push_back(s[i]);
                    if (lead_.size() > lead_keep_) lead_.pop_front();
                    continue;
                }
                started_ = true;
                out.insert(out.end(), lead_.begin(), lead_.end());
                lead_.clear();
                out.push_back(s[i]);
            } else if (loud) {
                out.insert(out.end(), held_.begin(), held_.end());
                held_.clear();
                out.push_back(s[i]);
            } else {
                held_.push_back(s[i]);
            }
        }
    }

    // End of the utterance: the start of the held-back silence, up to kTailKeepMs.
    void finish(std::vector<int16_t>& out) {
        size_t keep = held_.size() < tail_keep_ ? held_.size() : tail_keep_;
        out.insert(out.end(), held_.begin(), held_.begin() + static_cast<std::ptrdiff_t>(keep));
        held_.clear();
    }

private:
    size_t lead_keep_;
    size_t tail_keep_;
    bool started_ = false;
    std::deque<int16_t> lead_;
    std::vector<int16_t> held_;
};

}  // namespace pollyhost
