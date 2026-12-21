#include "bridge.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>

namespace {

std::string default_bridge_name()
{
    char host[256] = {};
    if (gethostname(host, sizeof(host) - 1) == 0 && host[0])
        return host;
    return "AkiCast-Bridge";
}

bool open_pairing()
{
    const char *v = std::getenv("AKICAST_BRIDGE_OPEN_PAIRING");
    return v && v[0] == '1';
}

}

Bridge::Bridge(std::string data_dir) : data_dir_(std::move(data_dir)),
      pairing_(data_dir_ + "/devices", open_pairing() ? std::chrono::minutes(5) : std::chrono::minutes(0))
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
            inputs_ = {{configured->id}};
        else
            std::fprintf(stderr, "configured ALSA input %s is unavailable\n", device);
    }
    if (inputs_.empty() && !available_sources.empty())
        inputs_ = {{available_sources.front().id}};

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
    stop_captures();
}

std::string Bridge::bridge_name() const
{
    std::lock_guard lock(mu_);
    return bridge_name_;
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
    st.inputs = inputs_;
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

bool Bridge::set_input(const std::string &id, const BridgeInputChange &change, std::string &err)
{
    if (change.gain && (*change.gain < 0 || *change.gain > 100)) {
        err = "gain must be between 0 and 100";
        return false;
    }
    const auto available_sources = sources();
    const bool available = std::any_of(available_sources.begin(), available_sources.end(),
                                       [&id](const BridgeSource &source) { return source.id == id; });
    {
        std::lock_guard lock(mu_);
        const auto find = [this](const std::string &wanted) {
            return std::find_if(inputs_.begin(), inputs_.end(),
                                [&wanted](const BridgeInput &input) { return input.id == wanted; });
        };
        auto input = find(id);
        if (input == inputs_.end()) {
            if (!available) {
                err = "this input is not connected";
                return false;
            }
            input = find(change.replaces);
            if (input == inputs_.end())
                input = inputs_.insert(inputs_.end(), {id});
            input->id = id;
        } else if (!change.replaces.empty() && change.replaces != id) {
            err = "this input is already in the list";
            return false;
        }
        input->temporary = false;
        input->gain = change.gain.value_or(input->gain);
        input->enabled = change.enabled.value_or(input->enabled);
        mixer_.set_gain(id, input->gain);
        save_inputs();
    }
    update_captures();
    err.clear();
    return true;
}

void Bridge::remove_input(const std::string &id)
{
    {
        std::lock_guard lock(mu_);
        std::erase_if(inputs_, [&id](const BridgeInput &input) { return input.id == id; });
        save_inputs();
    }
    update_captures();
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
    const auto available_sources = sources();
    if (available_sources.empty()) {
        err = "no capture inputs are available";
        return false;
    }
    uint64_t session = 0;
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
        const bool usable = std::any_of(inputs_.begin(), inputs_.end(), [&](const BridgeInput &input) {
            return input.enabled && std::any_of(available_sources.begin(), available_sources.end(),
                                                [&input](const BridgeSource &s) { return s.id == input.id; });
        });
        const bool wanted = inputs_.empty() || std::any_of(inputs_.begin(), inputs_.end(),
                                                           [](const BridgeInput &input) { return input.enabled; });
        const std::string &fallback = available_sources.front().id;
        if (!usable && wanted && std::none_of(inputs_.begin(), inputs_.end(), [&](const BridgeInput &input) {
                return input.id == fallback;
            })) {
            std::fprintf(stderr, "no chosen input is connected, using %s for now\n", fallback.c_str());
            inputs_.push_back({fallback, 100, true, true});
        }
        session = ++session_;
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

    std::thread([this, host, port, session]() {
        std::lock_guard session_lock(session_mutex_);
        const auto superseded = [&] {
            std::lock_guard lock(mu_);
            return session != session_;
        };
        if (superseded())
            return;
        const int rc = akicast_connect(ctx_, host.c_str(), port);
        if (superseded())
            return; // disconnect() is waiting for this thread and cleans up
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
        stop_captures(); // any left from a session the receiver ended
        update_captures();
    }).detach();

    err.clear();
    return true;
}

void Bridge::disconnect()
{
    std::lock_guard disconnect_lock(disconnect_mutex_);
    bool connecting = false;
    {
        std::lock_guard lock(mu_);
        ++session_;
        connecting = phase_ == "connecting";
    }
    if (connecting && ctx_)
        akicast_disconnect(ctx_); // aborts the attempt, whose thread then releases session_mutex_
    std::lock_guard session_lock(session_mutex_);
    connected_ = false;
    stop_captures();
    if (ctx_)
        akicast_disconnect(ctx_);
    std::lock_guard lock(mu_);
    connected_ = false;
    phase_ = "idle";
    error_.clear();
    std::erase_if(inputs_, [](const BridgeInput &input) { return input.temporary; });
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

bool Bridge::push_input(const std::string &id, std::vector<float> &interleaved, uint32_t sample_rate)
{
    return connected_ && mixer_.deliver(id, interleaved, sample_rate);
}

void Bridge::push_audio(const std::vector<float> &interleaved, uint32_t sample_rate)
{
    const int result = akicast_push_f32_rate(ctx_, interleaved.data(), interleaved.size() / 2, sample_rate);
    if (result < 0)
        std::fprintf(stderr, "akicast_push_f32_rate failed for %u Hz input: %d\n", sample_rate, result);
}

void Bridge::load_or_init_state()
{
    ::mkdir(data_dir_.c_str(), 0700);
    std::remove((data_dir_ + "/token").c_str()); // single shared token used before 0.2.0

    uint32_t rate = 0;
    uint16_t bits = 0;
    if (std::ifstream(data_dir_ + "/format") >> rate >> bits && (rate == 44100 || rate == 48000) &&
        (bits == 16 || bits == 24)) {
        sample_rate_ = rate;
        bits_ = bits;
    }

    std::ifstream in(data_dir_ + "/inputs");
    BridgeInput input;
    while (in >> input.id >> input.gain >> input.enabled)
        inputs_.push_back(input);
}

/* One "<input> <gain> <enabled>" per line. */
void Bridge::save_inputs() const
{
    std::ofstream out(data_dir_ + "/inputs", std::ios::trunc);
    for (const auto &input : inputs_) {
        if (!input.temporary)
            out << input.id << ' ' << input.gain << ' ' << input.enabled << '\n';
    }
}

void Bridge::update_captures()
{
    const auto available_sources = sources();
    std::lock_guard capture_lock(capture_mutex_);
    std::vector<BridgeInput> inputs;
    uint32_t rate = 0;
    uint16_t bits = 0;
    {
        std::lock_guard lock(mu_);
        if (connected_)
            inputs = inputs_;
        rate = sample_rate_;
        bits = bits_;
    }
    std::erase_if(inputs, [](const BridgeInput &input) { return !input.enabled; });

    std::erase_if(captures_, [&](const auto &entry) {
        const bool keep = !entry.second->done && std::any_of(inputs.begin(), inputs.end(), [&](const BridgeInput &input) {
            return input.id == entry.first;
        });
        if (keep)
            return false;
        entry.second->run = false;
        entry.second->thread.join();
        mixer_.remove(entry.first);
        return true;
    });
    for (const auto &input : inputs) {
        const auto source = std::find_if(available_sources.begin(), available_sources.end(),
                                         [&input](const BridgeSource &s) { return s.id == input.id; });
        if (source == available_sources.end() || captures_.contains(input.id))
            continue;
        mixer_.add(input.id, input.gain);
        auto &capture = captures_[input.id] = std::make_unique<Capture>();
        capture->thread = std::thread([this, c = capture.get(), source = *source, rate, bits] {
            bridge_capture_loop(*this, c->run, source, rate, bits);
            c->done = true;
        });
    }
}

void Bridge::stop_captures()
{
    std::lock_guard capture_lock(capture_mutex_);
    for (auto &[id, capture] : captures_)
        capture->run = false;
    for (auto &[id, capture] : captures_) {
        capture->thread.join();
        mixer_.remove(id);
    }
    captures_.clear();
    set_capture_delay(0, 0);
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
        break;
    case AKICAST_EVENT_ERROR:
        self->phase_ = "error";
        self->error_ = message ? message : ("error " + std::to_string(code));
        self->connected_ = false;
        break;
    case AKICAST_EVENT_PAIRING_REQUIRED:
        self->error_ = message ? message : "AirPlay pairing required";
        break;
    }
}
