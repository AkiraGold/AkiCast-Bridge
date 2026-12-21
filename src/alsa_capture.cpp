#include "bridge.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#if defined(AKICAST_BRIDGE_HAS_ALSA)
#include <alsa/asoundlib.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <string>

namespace {

std::string source_id(const std::string &card_id, int device)
{
    std::string id = "alsa-";
    bool separator = false;
    for (unsigned char c : card_id) {
        if (std::isalnum(c)) {
            id.push_back(static_cast<char>(std::tolower(c)));
            separator = false;
        } else if (!separator && id.back() != '-') {
            id.push_back('-');
            separator = true;
        }
    }
    while (!id.empty() && id.back() == '-')
        id.pop_back();
    return id + "-" + std::to_string(device);
}

void enable_capture_controls(snd_pcm_t *pcm)
{
    snd_pcm_info_t *pcm_info = nullptr;
    int err = snd_pcm_info_malloc(&pcm_info);
    if (err < 0)
        return;
    err = snd_pcm_info(pcm, pcm_info);
    const int card = err < 0 ? -1 : snd_pcm_info_get_card(pcm_info);
    snd_pcm_info_free(pcm_info);
    if (card < 0)
        return;

    snd_mixer_t *mixer = nullptr;
    err = snd_mixer_open(&mixer, 0);
    if (err < 0)
        return;
    const std::string card_name = "hw:" + std::to_string(card);
    if ((err = snd_mixer_attach(mixer, card_name.c_str())) < 0 ||
        (err = snd_mixer_selem_register(mixer, nullptr, nullptr)) < 0 ||
        (err = snd_mixer_load(mixer)) < 0) {
        std::fprintf(stderr, "alsa mixer setup failed: %s\n", snd_strerror(err));
        snd_mixer_close(mixer);
        return;
    }

    snd_mixer_elem_t *capture = nullptr;
    int capture_score = -1;
    for (snd_mixer_elem_t *elem = snd_mixer_first_elem(mixer); elem; elem = snd_mixer_elem_next(elem)) {
        if (!snd_mixer_selem_is_active(elem))
            continue;
        const bool has_switch = snd_mixer_selem_has_capture_switch(elem);
        const bool has_volume = snd_mixer_selem_has_capture_volume(elem);
        if (!has_switch && !has_volume)
            continue;
        const char *name = snd_mixer_selem_get_name(elem);
        const int score = (has_switch && has_volume ? 4 : 0) +
            (name && std::strcmp(name, "Capture") == 0 ? 2 : 0) +
            (has_switch ? 1 : 0) + (has_volume ? 1 : 0);
        if (score > capture_score) {
            capture = elem;
            capture_score = score;
        }
    }

    if (capture) {
        const char *name = snd_mixer_selem_get_name(capture);
        if (!name)
            name = "unknown";
        if (snd_mixer_selem_has_capture_switch(capture) &&
            snd_mixer_selem_set_capture_switch_all(capture, 1) < 0)
            std::fprintf(stderr, "alsa could not enable capture switch for %s\n", name);

        if (snd_mixer_selem_has_capture_volume(capture)) {
            long min_db = 0;
            long max_db = 0;
            if (snd_mixer_selem_get_capture_dB_range(capture, &min_db, &max_db) == 0) {
                const long target_db = std::clamp(0L, min_db, max_db);
                if (snd_mixer_selem_set_capture_dB_all(capture, target_db, 0) < 0)
                    std::fprintf(stderr, "alsa could not set capture gain for %s\n", name);
            } else {
                std::fprintf(stderr, "alsa capture gain for %s has no dB range\n", name);
            }
        }
    } else {
        std::fprintf(stderr, "alsa found no capture mixer controls\n");
    }
    snd_mixer_close(mixer);
}

}

std::vector<BridgeSource> bridge_capture_sources()
{
    std::vector<BridgeSource> sources;
    int card = -1;
    while (snd_card_next(&card) >= 0 && card >= 0) {
        const std::string control = "hw:" + std::to_string(card);
        snd_ctl_t *ctl = nullptr;
        if (snd_ctl_open(&ctl, control.c_str(), 0) < 0)
            continue;

        snd_ctl_card_info_t *card_info = nullptr;
        if (snd_ctl_card_info_malloc(&card_info) < 0) {
            snd_ctl_close(ctl);
            continue;
        }
        const int card_info_err = snd_ctl_card_info(ctl, card_info);
        const char *card_id_value = card_info_err < 0 ? nullptr : snd_ctl_card_info_get_id(card_info);
        const char *card_label_value = card_info_err < 0 ? nullptr : snd_ctl_card_info_get_name(card_info);
        const std::string card_id = card_id_value ? card_id_value : "";
        const std::string card_label = card_label_value ? card_label_value : "";
        snd_ctl_card_info_free(card_info);

        int device = -1;
        while (snd_ctl_pcm_next_device(ctl, &device) >= 0 && device >= 0) {
            snd_pcm_info_t *pcm_info = nullptr;
            if (snd_pcm_info_malloc(&pcm_info) < 0)
                break;
            snd_pcm_info_set_device(pcm_info, static_cast<unsigned int>(device));
            snd_pcm_info_set_subdevice(pcm_info, 0);
            snd_pcm_info_set_stream(pcm_info, SND_PCM_STREAM_CAPTURE);
            const int pcm_info_err = snd_ctl_pcm_info(ctl, pcm_info);
            if (pcm_info_err >= 0) {
                const char *pcm_label_value = snd_pcm_info_get_name(pcm_info);
                const std::string pcm_label = pcm_label_value ? pcm_label_value : "";
                const std::string id = source_id(card_id.empty() ? std::to_string(card) : card_id, device);
                const std::string device_name = "plughw:CARD=" +
                    (card_id.empty() ? std::to_string(card) : card_id) + ",DEV=" + std::to_string(device);
                const std::string label = card_label.empty()
                    ? (pcm_label.empty() ? device_name : pcm_label)
                    : (pcm_label.empty() ? card_label : card_label + " - " + pcm_label);
                sources.push_back({id, label, device_name});
            }
            snd_pcm_info_free(pcm_info);
        }
        snd_ctl_close(ctl);
    }

    return sources;
}

void bridge_capture_loop(Bridge &bridge, std::atomic<bool> &run, const BridgeSource &source,
                         uint32_t stream_rate, uint16_t stream_bits)
{
    const std::string &device = source.device;
    snd_pcm_t *pcm = nullptr;
    int err = snd_pcm_open(&pcm, device.c_str(), SND_PCM_STREAM_CAPTURE, SND_PCM_NONBLOCK);
    if (err < 0) {
        std::fprintf(stderr, "alsa open %s failed: %s\n", device.c_str(), snd_strerror(err));
        return;
    }

    enable_capture_controls(pcm);

    const bool wide = stream_bits > 16;
    const snd_pcm_format_t format = wide ? SND_PCM_FORMAT_S32_LE : SND_PCM_FORMAT_S16_LE;

    snd_pcm_hw_params_t *hw = nullptr;
    snd_pcm_hw_params_alloca(&hw);
    if ((err = snd_pcm_hw_params_any(pcm, hw)) < 0 ||
        (err = snd_pcm_hw_params_set_access(pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED)) < 0 ||
        (err = snd_pcm_hw_params_set_format(pcm, hw, format)) < 0 ||
        (err = snd_pcm_hw_params_set_channels(pcm, hw, 2)) < 0) {
        std::fprintf(stderr, "alsa configure %s failed: %s\n", device.c_str(), snd_strerror(err));
        snd_pcm_close(pcm);
        return;
    }
    // Take a rate the hardware really has: the library converts far better than ALSA's plug layer.
    snd_pcm_hw_params_set_rate_resample(pcm, hw, 0);
    unsigned int rate = stream_rate;
    if ((err = snd_pcm_hw_params_set_rate_near(pcm, hw, &rate, nullptr)) < 0) {
        std::fprintf(stderr, "alsa set rate for %s failed: %s\n", device.c_str(), snd_strerror(err));
        snd_pcm_close(pcm);
        return;
    }
    snd_pcm_uframes_t period = 352;
    if ((err = snd_pcm_hw_params_set_period_size_near(pcm, hw, &period, nullptr)) < 0 ||
        (err = snd_pcm_hw_params(pcm, hw)) < 0) {
        std::fprintf(stderr, "alsa hw_params for %s failed: %s\n", device.c_str(), snd_strerror(err));
        snd_pcm_close(pcm);
        return;
    }
    unsigned int actual_rate = 0;
    int rate_dir = 0;
    if ((err = snd_pcm_hw_params_get_rate(hw, &actual_rate, &rate_dir)) < 0) {
        std::fprintf(stderr, "alsa could not read the capture rate for %s: %s\n",
                     device.c_str(), snd_strerror(err));
        snd_pcm_close(pcm);
        return;
    }
    if (actual_rate < 8000 || actual_rate > 192000) {
        std::fprintf(stderr, "alsa negotiated an unsupported rate for %s: %u Hz\n", device.c_str(), actual_rate);
        snd_pcm_close(pcm);
        return;
    }
    rate = actual_rate;
    snd_pcm_uframes_t actual_period = 0;
    int period_dir = 0;
    if ((err = snd_pcm_hw_params_get_period_size(hw, &actual_period, &period_dir)) < 0) {
        std::fprintf(stderr, "alsa could not read the capture period for %s: %s\n",
                     device.c_str(), snd_strerror(err));
        snd_pcm_close(pcm);
        return;
    }
    period = actual_period;
    snd_pcm_uframes_t actual_buffer = 0;
    snd_pcm_hw_params_get_buffer_size(hw, &actual_buffer);
    if ((err = snd_pcm_prepare(pcm)) < 0 || (err = snd_pcm_start(pcm)) < 0) {
        std::fprintf(stderr, "alsa start %s failed: %s\n", device.c_str(), snd_strerror(err));
        snd_pcm_close(pcm);
        return;
    }

    std::vector<int16_t> narrow_buf(wide ? 0 : static_cast<size_t>(period) * 2);
    std::vector<int32_t> wide_buf(wide ? static_cast<size_t>(period) * 2 : 0);
    void *buf = wide ? static_cast<void *>(wide_buf.data()) : static_cast<void *>(narrow_buf.data());
    std::vector<float> samples;
    std::fprintf(stderr, "alsa capture started %s rate=%u bits=%d period=%lu buffer=%lu frames\n",
                 source.id.c_str(), rate,
                 wide ? 32 : 16,
                 static_cast<unsigned long>(period), static_cast<unsigned long>(actual_buffer));
    double delay_ema = 0.0;

    while (run.load() && bridge.connected()) {
        // Waits with a limit: an input without a signal may never deliver, and must still be able to stop.
        const int ready = snd_pcm_wait(pcm, 100);
        if (ready == 0)
            continue;
        const snd_pcm_sframes_t got = ready < 0 ? ready : snd_pcm_readi(pcm, buf, period);
        if (got == -EAGAIN)
            continue;
        if (got == -EPIPE) {
            snd_pcm_prepare(pcm);
            snd_pcm_start(pcm);
            continue;
        }
        if (got == -ENODEV) {
            std::fprintf(stderr, "alsa %s was unplugged\n", source.id.c_str());
            break;
        }
        if (got < 0) {
            std::fprintf(stderr, "alsa read: %s\n", snd_strerror(static_cast<int>(got)));
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }
        if (got > 0) {
            samples.resize(static_cast<size_t>(got) * 2);
            for (size_t i = 0; i < samples.size(); ++i)
                samples[i] = wide ? static_cast<float>(wide_buf[i]) / 2147483648.0f
                                  : static_cast<float>(narrow_buf[i]) / 32768.0f;
            const bool leading = bridge.push_input(source.id, samples, rate);
            // Delay = the period just read plus frames ALSA still holds.
            snd_pcm_sframes_t pending = 0;
            if (leading && snd_pcm_delay(pcm, &pending) == 0 && pending >= 0) {
                const double total = static_cast<double>(got) + static_cast<double>(pending);
                delay_ema = delay_ema == 0.0 ? total : delay_ema + (total - delay_ema) / 16.0;
                bridge.set_capture_delay(static_cast<uint32_t>(delay_ema + 0.5), rate);
            }
        }
    }

    snd_pcm_close(pcm);
}

#else

std::vector<BridgeSource> bridge_capture_sources()
{
    return {{"test-tone", "Built-in test tone", ""}};
}

void bridge_capture_loop(Bridge &bridge, std::atomic<bool> &run, const BridgeSource &source,
                         uint32_t stream_rate, uint16_t)
{
    std::fprintf(stderr, "alsa unavailable — using sine capture fallback\n");
    double angle = 0.0;
    const double step = 2.0 * M_PI * 440.0 / stream_rate;
    std::vector<float> buf(352 * 2);
    auto start = std::chrono::steady_clock::now();
    size_t sent = 0;
    while (run.load() && bridge.connected()) {
        for (int i = 0; i < 352; ++i) {
            const auto s = static_cast<float>(std::sin(angle) * 0.15);
            buf[static_cast<size_t>(2 * i)] = s;
            buf[static_cast<size_t>(2 * i + 1)] = s;
            angle += step;
            if (angle > 2.0 * M_PI)
                angle -= 2.0 * M_PI;
        }
        bridge.push_input(source.id, buf, stream_rate);
        sent += 352;
        const auto due = start + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                     std::chrono::duration<double>(static_cast<double>(sent) / stream_rate));
        std::this_thread::sleep_until(due);
    }
}

#endif
