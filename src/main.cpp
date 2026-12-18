#include "bridge.hpp"
#include "http_api.hpp"
#include "mdns_advertise.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <thread>

namespace {
std::atomic<bool> g_run{true};
void on_signal(int)
{
    g_run = false;
}
} // namespace

int main(int argc, char **argv)
{
    std::string data_dir = "data";
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--data-dir") && i + 1 < argc) {
            data_dir = argv[++i];
        } else if (!std::strcmp(argv[i], "--help") || !std::strcmp(argv[i], "-h")) {
            std::fprintf(stderr,
                         "Usage: %s [--data-dir DIR]\n"
                         "Env: AKICAST_BRIDGE_NAME, AKICAST_BRIDGE_PORT, AKICAST_BRIDGE_ALSA_DEVICE,\n"
                         "     AKICAST_BRIDGE_UNPAIR=1\n",
                         argv[0]);
            return 0;
        }
    }

    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);

    try {
        Bridge bridge(data_dir);
        if (!bridge.start_http_ready()) {
            std::fprintf(stderr, "bridge init failed\n");
            return 1;
        }

        HttpApi http(bridge);
        if (!http.start(bridge.http_port())) {
            std::fprintf(stderr, "http start failed\n");
            return 1;
        }

        MdnsAdvertiser mdns(bridge.bridge_name(), bridge.http_port(), bridge.paired());
        mdns.start();
        std::fprintf(stderr, "AkiCast Bridge '%s' on port %u (paired=%s) lib %s\n",
                     bridge.bridge_name().c_str(), static_cast<unsigned>(bridge.http_port()),
                     bridge.paired() ? "yes" : "no",
                     bridge.status().lib_version.c_str());

        while (g_run) {
            mdns.set_paired(bridge.paired());
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }

        mdns.stop();
        http.stop();
        bridge.shutdown();
    } catch (const std::exception &ex) {
        std::fprintf(stderr, "fatal: %s\n", ex.what());
        return 1;
    }
    return 0;
}
