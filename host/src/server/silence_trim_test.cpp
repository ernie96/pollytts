// Checks SilenceTrimmer. Prints "silence_trim_test: ALL PASS" and returns 0 on success.
#include <cstdio>
#include <vector>

#include "silence_trim.h"

using pollyhost::SilenceTrimmer;

namespace {

constexpr int kRate = 1000;  // 1 sample per ms keeps the arithmetic readable
int failures = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL %s\n", what);
        ++failures;
    }
}

std::vector<int16_t> run(const std::vector<std::vector<int16_t>>& chunks) {
    SilenceTrimmer t(kRate);
    std::vector<int16_t> out;
    for (const auto& c : chunks) t.push(c.data(), c.size(), out);
    t.finish(out);
    return out;
}

std::vector<int16_t> quiet(size_t n) { return std::vector<int16_t>(n, 10); }
std::vector<int16_t> loud(size_t n) { return std::vector<int16_t>(n, 5000); }

std::vector<int16_t> cat(std::initializer_list<std::vector<int16_t>> parts) {
    std::vector<int16_t> v;
    for (const auto& p : parts) v.insert(v.end(), p.begin(), p.end());
    return v;
}

}  // namespace

int main() {
    // 50 ms lead, 100 ms speech, 170 ms tail -> 5 + 100 + 20.
    auto out = run({cat({quiet(50), loud(100), quiet(170)})});
    check(out.size() == 125, "lead trimmed to 5 ms and tail to 20 ms");
    check(out[5] == 5000 && out[104] == 5000, "speech kept in place");

    // A 300 ms pause between two words is kept whole.
    out = run({cat({loud(50), quiet(300), loud(50)})});
    check(out.size() == 400, "inner pause kept");

    // The same input split into many small pieces gives the same result.
    auto whole = cat({quiet(50), loud(30), quiet(80), loud(30), quiet(170)});
    std::vector<std::vector<int16_t>> pieces;
    for (size_t i = 0; i < whole.size(); i += 7) {
        pieces.emplace_back(whole.begin() + static_cast<std::ptrdiff_t>(i),
                            whole.begin() + static_cast<std::ptrdiff_t>(std::min(i + 7, whole.size())));
    }
    check(run(pieces) == run({whole}), "chunking does not change the output");

    // Only silence: nothing is sent.
    check(run({quiet(200)}).empty(), "all silence gives no audio");

    // Short lead and tail are kept as they are.
    out = run({cat({quiet(2), loud(10), quiet(8)})});
    check(out.size() == 20, "lead and tail shorter than the limits are kept");

    // Negative samples count as speech.
    std::vector<int16_t> neg(20, -4000);
    check(run({cat({quiet(40), neg, quiet(40)})}).size() == 45, "negative samples are speech");

    if (failures) return 1;
    std::printf("silence_trim_test: ALL PASS\n");
    return 0;
}
