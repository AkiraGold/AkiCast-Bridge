#pragma once

#include "akicast.h"
#include "input_mixer.hpp"
#include "pairing.hpp"
#include "version.hpp"

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

struct BridgeReceiver {
    std::string id;
    std::string name;
    std::string host;
    uint16_t port = 7000;
    std::string model;
};

struct BridgeSource {
    std::string id;
    std::string label;
    std::string device;
};

struct BridgeInput {
    std::string id; // of a BridgeSource, which may be unplugged
    int gain = 100;
    bool enabled = true;
    bool temporary = false; // stands in while no chosen input is connected
};

struct BridgeInputChange {
    std::optional<int> gain;
    std::optional<bool> enabled;
    std::string replaces;
};

struct BridgeStatus {
    std::string phase; // idle | connecting | streaming | error
    std::string bridge_name;
    std::string lib_version;
    std::vector<BridgeInput> inputs;
    std::string receiver_name;
    std::string receiver_host;
    uint16_t receiver_port = 0;
    int volume = 34;
    int volume_reported = -1;
    bool latency_auto = true;
    uint32_t latency_ms = 100;
    uint32_t latency_now_ms = 0;
    uint32_t sample_rate = 44100;
    uint16_t bits = 16;
    uint64_t underruns = 0;
    uint64_t dropped = 0;
    uint32_t queued = 0;
    uint32_t capture_ms = 0; // measured ALSA capture delay (period + frames still queued)
    std::string version;
    std::string error;
};

class Bridge {
public:
    explicit Bridge(std::string data_dir);
    ~Bridge();

    Bridge(const Bridge &) = delete;
    Bridge &operator=(const Bridge &) = delete;

    bool start_http_ready();
    void shutdown();

    std::string bridge_name() const;
    uint16_t http_port() const { return http_port_; }

    Pairing &pairing() { return pairing_; }

    BridgeStatus status() const;
    std::vector<BridgeSource> sources() const;
    bool set_input(const std::string &id, const BridgeInputChange &change, std::string &err); // adds it if needed
    void remove_input(const std::string &id);

    std::vector<BridgeReceiver> receivers() const;
    int discover_receivers(uint32_t timeout_ms, std::string &err);

    bool connect(const std::string &host, uint16_t port, std::string &err);
    void disconnect();

    void set_volume(int value);
    void set_latency(bool auto_mode, uint32_t ms);

    /* Reconnects to the current receiver when streaming: the format is fixed for a session. */
    bool set_format(uint32_t sample_rate, uint32_t bits, std::string &err);

    bool connected() const { return connected_; }
    /* Audio from a capture, changed in place. True if this input sets the pace of the mix. */
    bool push_input(const std::string &id, std::vector<float> &interleaved, uint32_t sample_rate);
    void set_capture_delay(uint32_t frames, uint32_t rate);

private:
    void load_or_init_state();
    void save_inputs() const;
    void update_captures();
    void stop_captures();
    void push_audio(const std::vector<float> &interleaved, uint32_t sample_rate);
    static void on_event(akicast_ctx *ctx, akicast_event event, int code, const char *message, void *user);

    mutable std::mutex mu_;
    std::string data_dir_;
    Pairing pairing_;
    std::string bridge_name_;
    uint16_t http_port_ = 7411;

    akicast_ctx *ctx_ = nullptr;
    std::mutex session_mutex_; // held while a session is opened or closed
    std::mutex disconnect_mutex_;
    uint64_t session_ = 0; // changes with every connect and disconnect, so a late connect can tell it lost
    std::atomic<bool> connected_{false};
    std::string phase_ = "idle";
    std::string error_;
    std::string receiver_name_;
    std::string receiver_host_;
    uint16_t receiver_port_ = 0;
    int volume_ = 34;
    bool latency_auto_ = true;
    uint32_t latency_ms_ = 100;
    uint32_t sample_rate_ = 44100;
    uint16_t bits_ = 16;
    std::vector<BridgeInput> inputs_;

    std::vector<BridgeReceiver> receivers_;
    std::atomic<uint32_t> capture_delay_frames_{0};
    std::atomic<uint32_t> capture_rate_{0};
    struct Capture {
        std::atomic<bool> run{true};
        std::atomic<bool> done{false};
        std::thread thread;
    };
    InputMixer mixer_{[this](const std::vector<float> &mix, uint32_t rate) { push_audio(mix, rate); }};
    std::mutex capture_mutex_;
    std::map<std::string, std::unique_ptr<Capture>> captures_;
};

std::vector<BridgeSource> bridge_capture_sources();
void bridge_capture_loop(Bridge &bridge, std::atomic<bool> &run, const BridgeSource &source,
                         uint32_t stream_rate, uint16_t stream_bits);
