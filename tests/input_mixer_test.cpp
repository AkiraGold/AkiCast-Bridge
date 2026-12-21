#include "input_mixer.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::fprintf(stderr, "line %d failed: %s\n", __LINE__, #cond); \
            std::exit(1);                                                 \
        }                                                                 \
    } while (0)

namespace {

using Clock = InputMixer::Clock;

/* An input with its own clock, playing a steady tone. */
struct Device {
    std::string id;
    double rate_error;
    uint32_t rate;
    size_t block;
    float level;
    double next = 0; // seconds
    double phase = 0;

    std::vector<float> read()
    {
        std::vector<float> out(block * 2);
        for (size_t i = 0; i < block; ++i) {
            out[i * 2] = out[i * 2 + 1] = level * static_cast<float>(std::sin(phase));
            phase += 2 * M_PI * 200.0 / rate;
        }
        next += static_cast<double>(block) / (rate * rate_error);
        return out;
    }
};

struct Result {
    size_t frames = 0;
    float biggest_jump = 0;
};

Result run(Device a, Device b, double seconds, double settle)
{
    Result r;
    double time = 0;
    float last = 0;
    InputMixer mixer([&](const std::vector<float> &out, uint32_t) {
        for (size_t i = 0; i < out.size(); i += 2) {
            ++r.frames;
            if (time > settle)
                r.biggest_jump = std::max(r.biggest_jump, std::abs(out[i] - last));
            last = out[i];
        }
    });
    mixer.add(a.id, 100);
    mixer.add(b.id, 100);
    const Clock::time_point start{};
    while (time < seconds) {
        Device &d = a.next <= b.next ? a : b;
        auto samples = d.read();
        time = d.next;
        mixer.deliver(d.id, samples, d.rate, start + std::chrono::microseconds(static_cast<long long>(time * 1e6)));
    }
    return r;
}

}

int main()
{
    // One input passes through untouched, over-loud samples included.
    {
        std::vector<float> got;
        InputMixer m([&](const std::vector<float> &out, uint32_t rate) { got = out; CHECK(rate == 44100); });
        m.add("a", 100);
        std::vector<float> in{0.1f, -0.2f, 1.5f, 0.3f};
        const auto original = in;
        CHECK(m.deliver("a", in, 44100));
        CHECK(got == original);
        m.set_gain("a", 50);
        in = original;
        m.deliver("a", in, 44100);
        CHECK(got[1] == -0.1f);
        CHECK(!m.deliver("unknown", in, 44100));
    }

    // Ten minutes with clocks 300 ppm apart, both ways. The leader is silent, so the output is the second input alone:
    // any dropout or click shows as a jump. 200 Hz at 0.5 moves at most 0.0131 per 48 kHz frame.
    for (const double error : {1.0003, 0.9997, 1.0}) {
        const Result r = run({"a", 1.0, 48000, 352, 0.0f}, {"b", error, 48000, 352, 0.5f}, 600, 1);
        CHECK(r.frames > 599u * 48000u);
        CHECK(r.biggest_jump < 0.0135f);
    }
    CHECK(run({"a", 1.0, 48000, 352, 0.0f}, {"b", 1.0001, 48000, 1024, 0.5f}, 120, 1).biggest_jump < 0.0135f);
    CHECK(run({"a", 1.0, 48000, 1024, 0.0f}, {"b", 1.0001, 48000, 352, 0.5f}, 120, 1).biggest_jump < 0.0135f);
    CHECK(run({"a", 1.0, 48000, 352, 0.0f}, {"b", 1.0001, 44100, 352, 0.5f}, 120, 1).biggest_jump < 0.0135f);

    // Both are heard, and the sum cannot exceed full scale.
    {
        float peak = 0;
        InputMixer m([&](const std::vector<float> &out, uint32_t) { for (float s : out) peak = std::max(peak, s); });
        m.add("a", 100);
        m.add("b", 100);
        for (int i = 0; i < 12; ++i) {
            std::vector<float> a(704, 0.3f), b(704, i < 6 ? 0.4f : 0.9f);
            m.deliver("a", a, 48000);
            m.deliver("b", b, 48000);
            if (i == 5)
                CHECK(std::abs(peak - 0.7f) < 1e-5f);
        }
        CHECK(peak == 1.0f);
    }

    // The leader stops: the other input takes over, and keeps the lead when the first one returns.
    {
        int blocks = 0;
        InputMixer m([&](const std::vector<float> &, uint32_t) { ++blocks; });
        m.add("a", 100);
        m.add("b", 100);
        const Clock::time_point t{};
        std::vector<float> s(704, 0.1f);
        using std::chrono::milliseconds;
        CHECK(m.deliver("a", s, 48000, t));
        CHECK(!m.deliver("b", s, 48000, t + milliseconds(7)));
        CHECK(m.deliver("b", s, 48000, t + milliseconds(200)));
        CHECK(!m.deliver("a", s, 48000, t + milliseconds(201)));
        m.remove("b");
        CHECK(m.deliver("a", s, 48000, t + milliseconds(202)));
        CHECK(blocks == 3);
    }
    std::puts("input mixer ok");
}
