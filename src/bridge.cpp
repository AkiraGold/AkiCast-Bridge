#include "bridge.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <random>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>

namespace {

std::string random_token_hex(size_t bytes)
{
    std::random_device rd;
    std::mt19937_64 gen(rd());
    std::uniform_int_distribution<int> dist(0, 255);
    static const char *kHex = "0123456789abcdef";
    std::string out;
    out.resize(bytes * 2);
    for (size_t i = 0; i < bytes; ++i) {
        const int v = dist(gen);
        out[i * 2] = kHex[(v >> 4) & 0xf];
        out[i * 2 + 1] = kHex[v & 0xf];
    }
    return out;
}

std::string default_bridge_name()
{
    char host[256] = {};
    if (gethostname(host, sizeof(host) - 1) == 0 && host[0])
        return host;
    return "AkiCast-Bridge";
}

}

Bridge::Bridge(std::string data_dir) : data_dir_(std::move(data_dir))
{
    if (const char *n = std::getenv("AKICAST_BRIDGE_NAME")) {
        if (n[0])
            bridge_name_ = n;
    }
    if (bridge_name_.empty())
        bridge_name_ = default_bridge_name();

    if (const char *p = std::getenv("AKICAST_BRIDGE_PORT")) {
        const int v = std::atoi(p);
        if (v > 0 && v < 65536)
            http_port_ = static_cast<uint16_t>(v);
    }

    load_or_init_state();

    const auto available_sources = sources();
    if (const char *device = std::getenv("AKICAST_BRIDGE_ALSA_DEVICE")) {
        const auto configured = std::find_if(available_sources.begin(), available_sources.end(),
                                             [device](const BridgeSource &source) {
                                                 return source.device == device;
                                             });
        if (configured != available_sources.end())
            selected_source_ = configured->id;
        else
            std::fprintf(stderr, "configured ALSA input %s is unavailable\n", device);
    }
    if (selected_source_.empty() && !available_sources.empty())
        selected_source_ = available_sources.front().id;
    if (!selected_source_.empty()) {
        const auto gain = source_gains_.find(selected_source_);
        if (gain != source_gains_.end())
            active_source_gain_ = gain->second;
    }

    if (const char *u = std::getenv("AKICAST_BRIDGE_UNPAIR")) {
        if (u[0] == '1')
            unpair();
    }

    akicast_config cfg;
    akicast_config_init(&cfg);
    cfg.user = this;
    cfg.on_event = &Bridge::on_event;
    cfg.sample_rate = sample_rate_;
    cfg.bits_per_sample = bits_;
    ctx_ = akicast_create(&cfg);
    if (!ctx_)
        throw std::runtime_error("akicast_create failed");

    if (latency_auto_)
        akicast_set_latency_auto(ctx_);
    else
        akicast_set_latency_ms(ctx_, latency_ms_);
    akicast_set_volume(ctx_, volume_);
}

Bridge::~Bridge()
{
    shutdown();
    if (ctx_) {
        akicast_destroy(ctx_);
        ctx_ = nullptr;
    }
}

bool Bridge::start_http_ready()
{
    return ctx_ != nullptr;
}

void Bridge::shutdown()
{
    disconnect();
    stop_capture();
}

std::string Bridge::bridge_name() const
{
    std::lock_guard lock(mu_);
    return bridge_name_;
}

bool Bridge::paired() const
{
    std::lock_guard lock(mu_);
    return !token_.empty();
}

bool Bridge::pair(std::string &out_token, std::string &err)
{
    std::lock_guard lock(mu_);
    if (!token_.empty()) {
        err = "already paired";
        return false;
    }
    token_ = random_token_hex(24);
    save_token();
    out_token = token_;
    err.clear();
    return true;
}

bool Bridge::check_token(const std::string &token) const
{
    std::lock_guard lock(mu_);
    return !token_.empty() && !token.empty() && token_ == token;
}

void Bridge::unpair()
{
    std::lock_guard lock(mu_);
    token_.clear();
    const std::string path = data_dir_ + "/token";
    std::remove(path.c_str());
}

void Bridge::set_capture_delay(uint32_t frames, uint32_t rate)
{
    capture_delay_frames_.store(frames, std::memory_order_relaxed);
    capture_rate_.store(rate, std::memory_order_relaxed);
}

BridgeStatus Bridge::status() const
{
    BridgeStatus st;
    std::lock_guard lock(mu_);
    st.bridge_name = bridge_name_;
    st.lib_version = akicast_version();
    st.version = kBridgeVersion;
    st.paired = !token_.empty();
    st.selected_source = selected_source_;
    st.receiver_name = receiver_name_;
    st.receiver_host = receiver_host_;
    st.receiver_port = receiver_port_;
    st.volume = volume_;
    st.latency_auto = latency_auto_;
    st.latency_ms = latency_ms_;
    st.sample_rate = sample_rate_;
    st.bits = bits_;
    st.error = error_;
    st.phase = phase_;
    if (const uint32_t rate = capture_rate_.load(std::memory_order_relaxed); rate > 0)
        st.capture_ms = static_cast<uint32_t>(
            (static_cast<uint64_t>(capture_delay_frames_.load(std::memory_order_relaxed)) * 1000ULL + rate / 2) / rate);

    if (ctx_) {
        st.volume_reported = akicast_get_volume(ctx_);
        st.latency_now_ms = akicast_get_latency_ms(ctx_);
        akicast_stats stats{};
        if (akicast_get_stats(ctx_, &stats) == 0) {
            st.underruns = stats.underruns;
            st.dropped = stats.frames_dropped;
            st.queued = stats.queued_frames;
        }
        if (akicast_is_connected(ctx_))
            st.phase = "streaming";
    }
    return st;
}

std::vector<BridgeSource> Bridge::sources() const
{
    return bridge_capture_sources();
}

bool Bridge::select_source(const std::string &id, std::string &err)
{
    const auto available_sources = sources();
    const auto source = std::find_if(available_sources.begin(), available_sources.end(),
                                     [&id](const BridgeSource &candidate) {
                                         return candidate.id == id;
                                     });
    if (source == available_sources.end()) {
        err = "source is unavailable";
        return false;
    }
    bool restart_capture = false;
    {
        std::lock_guard lock(mu_);
        selected_source_ = id;
        const auto gain = source_gains_.find(id);
        active_source_gain_ = gain == source_gains_.end() ? 100 : gain->second;
        restart_capture = connected_;
    }
    if (restart_capture) {
        stop_capture();
        start_capture();
    }
    err.clear();
    return true;
}

bool Bridge::set_source_gain(const std::string &id, int value, std::string &err)
{
    const auto available_sources = sources();
    if (std::none_of(available_sources.begin(), available_sources.end(),
                     [&id](const BridgeSource &source) { return source.id == id; })) {
        err = "source is unavailable";
        return false;
    }
    if (value < 0 || value > 100) {
        err = "gain must be between 0 and 100";
        return false;
    }
    {
        std::lock_guard lock(mu_);
        source_gains_[id] = value;
        if (selected_source_ == id)
            active_source_gain_ = value;
    }
    err.clear();
    return true;
}

std::vector<BridgeReceiver> Bridge::receivers() const
{
    std::lock_guard lock(mu_);
    return receivers_;
}

int Bridge::discover_receivers(uint32_t timeout_ms, std::string &err)
{
    std::vector<BridgeReceiver> found;
    auto cb = [](const akicast_device *device, void *user) {
        auto *out = static_cast<std::vector<BridgeReceiver> *>(user);
        if (!device)
            return;
        BridgeReceiver r;
        r.id = device->id;
        r.name = device->name;
        r.host = device->host;
        r.port = device->port;
        r.model = device->model;
        out->push_back(std::move(r));
    };
    const int n = akicast_discover(timeout_ms, cb, &found);
    if (n < 0) {
        err = "discover failed";
        return n;
    }
    {
        std::lock_guard lock(mu_);
        receivers_ = std::move(found);
    }
    err.clear();
    return n;
}

bool Bridge::connect(const std::string &host, uint16_t port, std::string &err)
{
    if (host.empty()) {
        err = "host required";
        return false;
    }
    if (sources().empty()) {
        err = "no capture inputs are available";
        return false;
    }
    {
        std::lock_guard lock(mu_);
        if (!ctx_) {
            err = "no context";
            return false;
        }
        if (connected_ || phase_ == "connecting") {
            err = "already connecting or connected";
            return false;
        }
        phase_ = "connecting";
        error_.clear();
        receiver_host_ = host;
        receiver_port_ = port;
        receiver_name_ = host;
        for (const auto &r : receivers_) {
            if (r.host == host && r.port == port) {
                receiver_name_ = r.name.empty() ? r.host : r.name;
                break;
            }
        }
        if (latency_auto_)
            akicast_set_latency_auto(ctx_);
        else
            akicast_set_latency_ms(ctx_, latency_ms_);
        akicast_set_volume(ctx_, volume_);
    }

    std::thread([this, host, port]() {
        const int rc = akicast_connect(ctx_, host.c_str(), port);
        if (rc != 0) {
            std::lock_guard lock(mu_);
            phase_ = "error";
            if (error_.empty()) // the lib event usually carries the reason
                error_ = "connect failed";
            connected_ = false;
            return;
        }
        {
            std::lock_guard lock(mu_);
            connected_ = true;
            phase_ = "streaming";
            error_.clear();
        }
        start_capture();
    }).detach();

    err.clear();
    return true;
}

void Bridge::disconnect()
{
    connected_ = false;
    stop_capture();
    if (ctx_)
        akicast_disconnect(ctx_);
    std::lock_guard lock(mu_);
    connected_ = false;
    phase_ = "idle";
    receiver_host_.clear();
    receiver_port_ = 0;
    receiver_name_.clear();
}

void Bridge::set_volume(int value)
{
    if (value < 0)
        value = 0;
    if (value > 100)
        value = 100;
    std::lock_guard lock(mu_);
    volume_ = value;
    if (ctx_)
        akicast_set_volume(ctx_, volume_);
}

void Bridge::set_latency(bool auto_mode, uint32_t ms)
{
    std::lock_guard lock(mu_);
    latency_auto_ = auto_mode;
    if (!auto_mode) {
        if (ms < 32)
            ms = 32;
        if (ms > 2000)
            ms = 2000;
        latency_ms_ = ms;
    }
    if (!ctx_)
        return;
    if (auto_mode)
        akicast_set_latency_auto(ctx_);
    else
        akicast_set_latency_ms(ctx_, latency_ms_);
}

bool Bridge::set_format(uint32_t sample_rate, uint32_t bits, std::string &err)
{
    if ((sample_rate != 44100 && sample_rate != 48000) || (bits != 16 && bits != 24)) {
        err = "rate must be 44100 or 48000 and bits 16 or 24";
        return false;
    }
    std::string host;
    uint16_t port = 0;
    {
        std::lock_guard lock(mu_);
        if (sample_rate == sample_rate_ && bits == bits_) {
            err.clear();
            return true;
        }
        if (phase_ == "connecting") {
            err = "still connecting";
            return false;
        }
        if (connected_) {
            host = receiver_host_;
            port = receiver_port_;
        }
    }
    if (!host.empty())
        disconnect();
    {
        std::lock_guard lock(mu_);
        if (!ctx_ || akicast_set_format(ctx_, sample_rate, static_cast<uint16_t>(bits)) != 0) {
            err = "could not change the stream format";
            return false;
        }
        sample_rate_ = sample_rate;
        bits_ = static_cast<uint16_t>(bits);
        std::ofstream(data_dir_ + "/format", std::ios::trunc) << sample_rate_ << ' ' << bits_ << '\n';
    }
    err.clear();
    return host.empty() || connect(host, port, err);
}

void Bridge::push_audio(std::vector<float> &interleaved, uint32_t sample_rate)
{
    if (!ctx_ || !connected_ || interleaved.empty())
        return;
    const int gain = active_source_gain_.load();
    if (gain != 100) {
        const float scale = static_cast<float>(gain) / 100.0f;
        for (float &sample : interleaved)
            sample *= scale;
    }
    const int result = akicast_push_f32_rate(ctx_, interleaved.data(), interleaved.size() / 2, sample_rate);
    if (result < 0)
        std::fprintf(stderr, "akicast_push_f32_rate failed for %u Hz input: %d\n", sample_rate, result);
}

void Bridge::load_or_init_state()
{
    ::mkdir(data_dir_.c_str(), 0700);
    const std::string path = data_dir_ + "/token";
    std::ifstream in(path);
    if (in) {
        std::getline(in, token_);
        while (!token_.empty() && (token_.back() == '\n' || token_.back() == '\r'))
            token_.pop_back();
    }

    uint32_t rate = 0;
    uint16_t bits = 0;
    if (std::ifstream(data_dir_ + "/format") >> rate >> bits && (rate == 44100 || rate == 48000) &&
        (bits == 16 || bits == 24)) {
        sample_rate_ = rate;
        bits_ = bits;
    }
}

void Bridge::save_token() const
{
    ::mkdir(data_dir_.c_str(), 0700);
    const std::string path = data_dir_ + "/token";
    std::ofstream out(path, std::ios::trunc);
    out << token_ << '\n';
}

void Bridge::start_capture()
{
    std::string source_id;
    uint32_t rate = 0;
    uint16_t bits = 0;
    {
        std::lock_guard lock(mu_);
        if (!connected_)
            return;
        source_id = selected_source_;
        rate = sample_rate_;
        bits = bits_;
    }
    const auto available_sources = sources();
    const auto source = std::find_if(available_sources.begin(), available_sources.end(),
                                     [&source_id](const BridgeSource &candidate) {
                                         return candidate.id == source_id;
                                     });
    if (source == available_sources.end())
        return;

    std::lock_guard capture_lock(capture_mutex_);
    if (!connected_)
        return;
    capture_run_ = false;
    if (capture_thread_.joinable())
        capture_thread_.join();
    capture_run_ = true;
    const std::string device = source->device;
    capture_thread_ = std::thread([this, device, rate, bits]() {
        bridge_capture_loop(*this, capture_run_, device, rate, bits);
    });
}

void Bridge::stop_capture()
{
    std::lock_guard capture_lock(capture_mutex_);
    capture_run_ = false;
    if (capture_thread_.joinable())
        capture_thread_.join();
}

void Bridge::on_event(akicast_ctx *, akicast_event event, int code, const char *message, void *user)
{
    auto *self = static_cast<Bridge *>(user);
    if (!self)
        return;
    std::lock_guard lock(self->mu_);
    switch (event) {
    case AKICAST_EVENT_CONNECTED:
        self->connected_ = true;
        self->phase_ = "streaming";
        self->error_.clear();
        break;
    case AKICAST_EVENT_DISCONNECTED:
        self->connected_ = false;
        self->phase_ = "idle";
        self->capture_run_ = false;
        break;
    case AKICAST_EVENT_ERROR:
        self->phase_ = "error";
        self->error_ = message ? message : ("error " + std::to_string(code));
        self->connected_ = false;
        self->capture_run_ = false;
        break;
    case AKICAST_EVENT_PAIRING_REQUIRED:
        self->error_ = message ? message : "AirPlay pairing required";
        break;
    }
}
