#pragma once

#include "akicast.h"
#include "version.hpp"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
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

struct BridgeStatus {
    std::string phase; // idle | connecting | streaming | error
    std::string bridge_name;
    std::string lib_version;
    bool paired = false;
    std::string selected_source;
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

    bool paired() const;
    bool pair(std::string &out_token, std::string &err);
    bool check_token(const std::string &token) const;
    void unpair();

    BridgeStatus status() const;
    std::vector<BridgeSource> sources() const;
    bool select_source(const std::string &id, std::string &err);
    bool set_source_gain(const std::string &id, int value, std::string &err);

    std::vector<BridgeReceiver> receivers() const;
    int discover_receivers(uint32_t timeout_ms, std::string &err);

    bool connect(const std::string &host, uint16_t port, std::string &err);
    void disconnect();

    void set_volume(int value);
    void set_latency(bool auto_mode, uint32_t ms);

    /* Reconnects to the current receiver when streaming: the format is fixed for a session. */
    bool set_format(uint32_t sample_rate, uint32_t bits, std::string &err);

    /* Applies the source gain in place. */
    void push_audio(std::vector<float> &interleaved, uint32_t sample_rate);
    void set_capture_delay(uint32_t frames, uint32_t rate);

private:
    void load_or_init_state();
    void save_token() const;
    void start_capture();
    void stop_capture();
    static void on_event(akicast_ctx *ctx, akicast_event event, int code, const char *message, void *user);

    mutable std::mutex mu_;
    std::string data_dir_;
    std::string bridge_name_;
    std::string token_;
    uint16_t http_port_ = 7411;

    akicast_ctx *ctx_ = nullptr;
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
    std::string selected_source_;
    std::unordered_map<std::string, int> source_gains_;
    std::atomic<int> active_source_gain_{100};

    std::vector<BridgeReceiver> receivers_;
    std::atomic<uint32_t> capture_delay_frames_{0};
    std::atomic<uint32_t> capture_rate_{0};
    std::atomic<bool> capture_run_{false};
    std::mutex capture_mutex_;
    std::thread capture_thread_;
};

std::vector<BridgeSource> bridge_capture_sources();
void bridge_capture_loop(Bridge &bridge, std::atomic<bool> &run, const std::string &device,
                         uint32_t stream_rate, uint16_t stream_bits);
