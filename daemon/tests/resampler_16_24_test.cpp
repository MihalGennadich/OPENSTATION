// The host test build (zig c++ -O1) defines NDEBUG, which would turn every check
// below into a no-op; keep the asserts on regardless of the command line.
#undef NDEBUG
#include "assistant/resampler_16_24.hpp"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <vector>

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr size_t kInRate = 16000;
constexpr size_t kOutRate = 24000;
// Group delay of the 144-tap prototype: 71.5 / 3 input samples = 35.75 output samples.
constexpr double kDelayOut = 35.75;
// The impulse response is 3 ms long; measurements start after 10 ms.
constexpr size_t kSkip = 240;

std::vector<int16_t> sine(double freq, size_t rate, size_t count, double amplitude) {
    std::vector<int16_t> s(count);
    for (size_t n = 0; n < count; ++n) {
        const double t = static_cast<double>(n) / static_cast<double>(rate);
        s[n] = static_cast<int16_t>(std::lround(amplitude * std::sin(2.0 * kPi * freq * t)));
    }
    return s;
}

std::vector<int16_t> noise(size_t count, uint32_t& state) {
    std::vector<int16_t> s(count);
    for (size_t n = 0; n < count; ++n) {
        state = state * 1664525U + 1013904223U;
        s[n] = static_cast<int16_t>((static_cast<int32_t>(state >> 16) & 0x7FFF) - 16384);
    }
    return s;
}

std::vector<int16_t> run(const std::vector<int16_t>& in, size_t chunk) {
    openstation::Resampler16kTo24k rs;
    std::vector<int16_t> out;
    for (size_t off = 0; off < in.size(); off += chunk) {
        rs.process(in.data() + off, std::min(chunk, in.size() - off), out);
    }
    return out;
}

// Hann-windowed Goertzel: amplitude of the tone at `freq` in s[begin, end).
double tone_amplitude(const std::vector<int16_t>& s, size_t begin, size_t end, size_t rate, double freq) {
    const double w = 2.0 * kPi * freq / static_cast<double>(rate);
    const double coeff = 2.0 * std::cos(w);
    const size_t n = end - begin;
    double s1 = 0.0, s2 = 0.0, window_sum = 0.0;
    for (size_t i = 0; i < n; ++i) {
        const double window = 0.5 - 0.5 * std::cos(2.0 * kPi * static_cast<double>(i) / static_cast<double>(n - 1));
        const double x = static_cast<double>(s[begin + i]) * window;
        const double s0 = x + coeff * s1 - s2;
        s2 = s1;
        s1 = s0;
        window_sum += window;
    }
    const double power = s1 * s1 + s2 * s2 - coeff * s1 * s2;
    return 2.0 * std::sqrt(std::max(0.0, power)) / window_sum;
}

double db(double ratio) {
    return 20.0 * std::log10(std::max(ratio, 1e-12));
}

// Direct definition of the polyphase filter, independent of the class's ring
// buffer and phase bookkeeping: y[k] = sum_j taps[p][j] * x[q - j] with
// p = 2k mod 3, q = floor(2k/3); history before the stream start is zero.
int16_t reference_sample(const std::vector<int16_t>& x, size_t k) {
    const size_t p = (2 * k) % 3;
    const size_t q = (2 * k) / 3;
    int64_t acc = 0;
    for (size_t j = 0; j < openstation::Resampler16kTo24k::kTapsPerPhase; ++j) {
        const int64_t sample = (q >= j) ? x[q - j] : 0;
        acc += sample * openstation::kResampler16kTo24kTaps[p][j];
    }
    acc = (acc + (int64_t{1} << 14)) >> 15;
    return static_cast<int16_t>(std::clamp<int64_t>(acc, -32768, 32767));
}

void assert_same(const std::vector<int16_t>& a, const std::vector<int16_t>& b, const char* what) {
    assert(a.size() == b.size());
    for (size_t k = 0; k < a.size(); ++k) {
        if (a[k] != b[k]) {
            std::cerr << what << ": sample " << k << " differs (" << a[k] << " vs " << b[k] << ")\n";
            assert(false);
        }
    }
}

void test_table() {
    using openstation::Resampler16kTo24k;
    using openstation::kResampler16kTo24kTaps;
    int64_t sum[Resampler16kTo24k::kPhases] = {};
    for (size_t p = 0; p < Resampler16kTo24k::kPhases; ++p) {
        for (size_t j = 0; j < Resampler16kTo24k::kTapsPerPhase; ++j) sum[p] += kResampler16kTo24kTaps[p][j];
        std::cout << "phase " << p << " DC gain " << sum[p] << "/32768\n";
        assert(sum[p] == 32768);
    }
}

void test_lengths_and_chunking() {
    uint32_t rng = 0x12345678U;

    // n = 1600 -> exactly 2400 samples, nothing pending.
    const std::vector<int16_t> in = noise(1600, rng);
    openstation::Resampler16kTo24k rs;
    std::vector<int16_t> out;
    rs.process(in.data(), in.size(), out);
    assert(out.size() == 2400);
    assert(rs.pending() == 0);

    // Matches the direct definition of the filter.
    for (size_t k = 0; k < out.size(); ++k) assert(out[k] == reference_sample(in, k));

    // 10 chunks of 320 vs one call of 3200: bit-exact.
    const std::vector<int16_t> in2 = noise(3200, rng);
    const std::vector<int16_t> single = run(in2, in2.size());
    const std::vector<int16_t> chunked = run(in2, 320);
    assert(single.size() == 4800);
    assert_same(chunked, single, "10 x 320");

    // Random chunk sizes (even total), one sample at a time, odd chunk sizes.
    std::vector<int16_t> random_chunks;
    rs.reset();
    for (size_t off = 0; off < in2.size();) {
        rng = rng * 1664525U + 1013904223U;
        const size_t n = std::min<size_t>(1 + (rng >> 16) % 700, in2.size() - off);
        rs.process(in2.data() + off, n, random_chunks);
        off += n;
    }
    assert(rs.pending() == 0);
    assert_same(random_chunks, single, "random chunks");
    assert_same(run(in2, 1), single, "1 x 3200");
    assert_same(run(in2, 321), single, "321-sample chunks");
    std::cout << "lengths/chunking: 1600 -> 2400, 3200 -> 4800, all chunkings identical\n";
}

void test_odd_boundary() {
    uint32_t rng = 7U;
    const std::vector<int16_t> in = noise(16, rng);
    const std::vector<int16_t> single = run(in, in.size());
    assert(single.size() == 24);

    // 7 + 9 == 16: the unpaired 7th sample is held back, not dropped.
    openstation::Resampler16kTo24k rs;
    std::vector<int16_t> out;
    rs.process(in.data(), 7, out);
    assert(out.size() == 9);
    assert(rs.pending() == 1);
    rs.process(in.data() + 7, 9, out);
    assert(out.size() == 24);
    assert(rs.pending() == 0);
    assert_same(out, single, "7 + 9");

    // One sample per call, ending on an odd count: one sample stays pending
    // and the pending one joins the next call.
    out.clear();
    rs.reset();
    for (size_t i = 0; i < 15; ++i) rs.process(in.data() + i, 1, out);
    assert(out.size() == 21);
    assert(rs.pending() == 1);
    rs.process(in.data() + 15, 1, out);
    assert(out.size() == 24);
    assert(rs.pending() == 0);
    assert_same(out, single, "16 x 1");

    // reset() drops the pending sample: the stream then starts over.
    out.clear();
    rs.reset();
    rs.process(in.data(), 7, out);
    assert(out.size() == 9);
    assert(rs.pending() == 1);
    rs.reset();
    assert(rs.pending() == 0);
    out.clear();
    rs.process(in.data() + 7, 9, out);
    assert(out.size() == 12);
    const std::vector<int16_t> tail(in.begin() + 7, in.end());
    assert_same(out, run(tail, tail.size()), "reset between 7 and 9");

    // Empty and null input is a no-op.
    rs.process(nullptr, 0, out);
    rs.process(in.data(), 0, out);
    assert(out.size() == 12);
    std::cout << "odd boundary: 7+9 == 16, 16x1 == 16, reset drops the pending sample\n";
}

void test_dc() {
    const std::vector<int16_t> in(16000, 1000);
    const std::vector<int16_t> out = run(in, 320);
    assert(out.size() == 24000);
    double sum = 0.0;
    for (size_t k = 0; k < out.size(); ++k) sum += out[k];
    const double mean = sum / static_cast<double>(out.size());
    // After the 48-input-sample history has filled, DC gain is exactly 1 per phase.
    const size_t settled = 72;
    for (size_t k = settled; k < out.size(); ++k) assert(out[k] == 1000);
    std::cout << "DC 1000: stream mean " << mean << ", steady state " << out[settled] << "\n";
    assert(std::fabs(mean - 1000.0) < 10.0);
}

void test_sine_rms() {
    const double amplitude = 16384.0;  // -6 dBFS
    const std::vector<int16_t> in = sine(1000.0, kInRate, 16000, amplitude);
    const std::vector<int16_t> out = run(in, 320);
    assert(out.size() == 24000);
    double err = 0.0, ref = 0.0;
    for (size_t k = kSkip; k < out.size(); ++k) {
        const double t = (static_cast<double>(k) - kDelayOut) / static_cast<double>(kOutRate);
        const double ideal = amplitude * std::sin(2.0 * kPi * 1000.0 * t);
        err += (out[k] - ideal) * (out[k] - ideal);
        ref += ideal * ideal;
    }
    const double rel = std::sqrt(err / ref);
    std::cout << "1 kHz @ -6 dBFS: RMS error " << rel * 100.0 << " % of the ideal sine\n";
    assert(rel < 0.01);
}

void test_image_rejection() {
    struct Case {
        double input_hz;
        std::vector<double> image_hz;  // 16k - f (and 16k + f folded to 8k - f)
    };
    const Case cases[] = {
        {5000.0, {11000.0, 3000.0}},
        {7000.0, {9000.0, 1000.0}},
        {7800.0, {8200.0, 200.0}},
    };
    for (const auto& c : cases) {
        const std::vector<int16_t> in = sine(c.input_hz, kInRate, 16000, 16384.0);
        const std::vector<int16_t> out = run(in, 320);
        const double input = tone_amplitude(in, kSkip * 2 / 3, in.size(), kInRate, c.input_hz);
        const double wanted = tone_amplitude(out, kSkip, out.size(), kOutRate, c.input_hz);
        std::cout << c.input_hz << " Hz input: output tone " << db(wanted / input) << " dB";
        for (double image_hz : c.image_hz) {
            const double image = tone_amplitude(out, kSkip, out.size(), kOutRate, image_hz);
            std::cout << ", image at " << image_hz << " Hz " << db(image / wanted) << " dB ("
                      << db(image / input) << " dB vs input)";
            assert(db(image / wanted) <= -40.0);
            assert(db(image / input) <= -40.0);
        }
        std::cout << "\n";
    }
}

void test_full_scale() {
    std::vector<int16_t> alternating(1600), square(1600);
    for (size_t n = 0; n < alternating.size(); ++n) {
        alternating[n] = (n & 1U) ? -32767 : 32767;
        square[n] = ((n / 80) & 1U) ? -32768 : 32767;  // 100 Hz square wave
    }
    for (const std::vector<int16_t>* in : {&alternating, &square}) {
        const std::vector<int16_t> out = run(*in, 320);
        assert(out.size() == 2400);
        int saturated = 0;
        int16_t peak = 0;
        for (size_t k = 0; k < out.size(); ++k) {
            assert(out[k] >= -32768 && out[k] <= 32767);
            assert(out[k] == reference_sample(*in, k));
            if (out[k] == -32768 || out[k] == 32767) ++saturated;
            peak = std::max<int16_t>(peak, static_cast<int16_t>(std::abs(out[k])));
        }
        std::cout << "full-scale " << (in == &alternating ? "alternating" : "square")
                  << ": peak " << peak << ", saturated samples " << saturated << "\n";
        assert(peak > 0);
    }
}

} // namespace

int main() {
    test_table();
    test_lengths_and_chunking();
    test_odd_boundary();
    test_dc();
    test_sine_rms();
    test_image_rejection();
    test_full_scale();
    std::cout << "resampler_16_24_test: all checks passed\n";
    return 0;
}
