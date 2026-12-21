#pragma once

#include "akicast.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

/* Mixes stereo inputs that run on their own clocks. One input leads: its blocks go out as they arrive, and the others
 * are added to them. A single input therefore passes through with nothing but its gain applied. */
class InputMixer {
public:
    using Clock = std::chrono::steady_clock;
    using Output = std::function<void(const std::vector<float> &interleaved, uint32_t rate)>;

    explicit InputMixer(Output output) : output_(std::move(output)) {}

    void add(const std::string &id, int gain_percent);
    void remove(const std::string &id);
    void set_gain(const std::string &id, int gain_percent);

    /* Takes a block from one input, changing it in place. True if this input is the one leading. */
    bool deliver(const std::string &id, std::vector<float> &interleaved, uint32_t rate, Clock::time_point now = Clock::now());

private:
    struct ResamplerDelete {
        void operator()(akicast_resampler *r) const { akicast_resampler_destroy(r); }
    };
    struct Input {
        float gain = 1.0f;
        std::vector<float> waiting; // at the leader's rate
        std::unique_ptr<akicast_resampler, ResamplerDelete> resampler;
        uint32_t resampler_from = 0;
        uint32_t resampler_to = 0;
        size_t block = 0;
        bool playing = false;
        size_t least = SIZE_MAX; // fewest frames left over in the current window
        int window = 0;
        int correction = 0; // frames more or less to take per block, to follow the leader's clock
    };

    void store(Input &input, const std::vector<float> &samples, uint32_t rate);
    void mix_into(Input &input, std::vector<float> &out);

    std::mutex mu_;
    Output output_;
    std::map<std::string, Input> inputs_;
    std::string leader_;
    uint32_t leader_rate_ = 0;
    Clock::time_point leader_seen_{};
};
