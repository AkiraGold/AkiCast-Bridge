#include "input_mixer.hpp"

#include <algorithm>

namespace {

constexpr auto kLeaderTimeout = std::chrono::milliseconds(100);
constexpr int kWindowBlocks = 100;

}

void InputMixer::add(const std::string &id, int gain_percent)
{
    std::lock_guard lock(mu_);
    inputs_[id] = Input{};
    inputs_[id].gain = static_cast<float>(gain_percent) / 100.0f;
}

void InputMixer::remove(const std::string &id)
{
    std::lock_guard lock(mu_);
    inputs_.erase(id);
    if (leader_ == id)
        leader_.clear();
}

void InputMixer::set_gain(const std::string &id, int gain_percent)
{
    std::lock_guard lock(mu_);
    if (const auto it = inputs_.find(id); it != inputs_.end())
        it->second.gain = static_cast<float>(gain_percent) / 100.0f;
}

bool InputMixer::deliver(const std::string &id, std::vector<float> &interleaved, uint32_t rate, Clock::time_point now)
{
    std::lock_guard lock(mu_);
    const auto it = inputs_.find(id);
    if (it == inputs_.end() || interleaved.empty())
        return false;
    Input &input = it->second;
    if (input.gain != 1.0f) {
        for (float &s : interleaved)
            s *= input.gain;
    }

    // An input can go quiet without notice, such as a digital one with no signal. Another then takes over.
    if (leader_.empty() || (leader_ != id && now - leader_seen_ > kLeaderTimeout)) {
        leader_ = id;
        for (auto &[other_id, other] : inputs_) {
            other.waiting.clear();
            other.playing = false;
        }
    }
    if (leader_ != id) {
        store(input, interleaved, rate);
        return false;
    }

    leader_seen_ = now;
    leader_rate_ = rate;
    bool mixed = false;
    for (auto &[other_id, other] : inputs_) {
        if (other_id != id && !other.waiting.empty()) {
            mix_into(other, interleaved);
            mixed = true;
        }
    }
    if (mixed) {
        for (float &s : interleaved)
            s = std::clamp(s, -1.0f, 1.0f);
    }
    output_(interleaved, rate);
    return true;
}

void InputMixer::store(Input &input, const std::vector<float> &samples, uint32_t rate)
{
    const float *data = samples.data();
    size_t frames = samples.size() / 2;
    if (rate != leader_rate_) {
        if (!input.resampler || input.resampler_from != rate || input.resampler_to != leader_rate_) {
            input.resampler.reset(akicast_resampler_create_to(rate, leader_rate_));
            input.resampler_from = rate;
            input.resampler_to = leader_rate_;
        }
        if (!input.resampler || akicast_resampler_process_f32(input.resampler.get(), data, frames, &data, &frames) != 0)
            return;
    }
    input.block = frames;
    input.waiting.insert(input.waiting.end(), data, data + frames * 2);
}

void InputMixer::mix_into(Input &input, std::vector<float> &out)
{
    const size_t frames = out.size() / 2;
    const size_t step = std::max(frames, input.block); // blocks of both sizes must fit between two visits
    size_t waiting = input.waiting.size() / 2;
    if (!input.playing) {
        if (waiting < frames + 2 * step)
            return;
        input.playing = true;
        input.least = SIZE_MAX;
        input.window = 0;
        input.correction = 0;
    }
    if (waiting > frames + 8 * step) { // the leader paused: skip ahead instead of staying late
        input.waiting.erase(input.waiting.begin(), input.waiting.end() - static_cast<long>((frames + 2 * step) * 2));
        waiting = frames + 2 * step;
    }

    const size_t take = frames + static_cast<size_t>(input.correction);
    if (waiting < take + 1) {
        input.playing = false; // ran dry: start over once enough has arrived
        return;
    }
    if (take == frames) {
        for (size_t i = 0; i < out.size(); ++i)
            out[i] += input.waiting[i];
    } else {
        // One frame more or less, spread over the block, so nothing jumps.
        for (size_t i = 0; i < frames; ++i) {
            const double at = static_cast<double>(i) * static_cast<double>(take) / static_cast<double>(frames);
            const auto left = static_cast<size_t>(at);
            const auto part = static_cast<float>(at - static_cast<double>(left));
            for (size_t ch = 0; ch < 2; ++ch) {
                const float a = input.waiting[left * 2 + ch];
                const float b = input.waiting[(left + 1) * 2 + ch];
                out[i * 2 + ch] += a + (b - a) * part;
            }
        }
    }
    input.waiting.erase(input.waiting.begin(), input.waiting.begin() + static_cast<long>(take * 2));

    input.least = std::min(input.least, waiting - take);
    if (++input.window == kWindowBlocks) {
        // Keep a little more than one block spare: when the clocks slip past each other, a block arrives one visit late.
        input.correction = input.least > 2 * step + step / 2 ? 1 : input.least < step + step / 4 ? -1 : 0;
        input.least = SIZE_MAX;
        input.window = 0;
    }
}
