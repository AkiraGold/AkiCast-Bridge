#include "pairing.hpp"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <thread>

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::fprintf(stderr, "line %d failed: %s\n", __LINE__, #cond); \
            std::exit(1);                                                 \
        }                                                                 \
    } while (0)

int main()
{
    using namespace std::chrono_literals;
    const auto dir = std::filesystem::temp_directory_path() / ("akicast-pairing-" + std::to_string(std::random_device{}()));
    std::filesystem::create_directory(dir);
    const std::string path = (dir / "devices").string();
    std::string first, second, err, unused;

    {
        Pairing p(path);
        CHECK(p.empty());
        CHECK(!p.pair("", "x", unused, err)); // nothing paired: only writes a code to the log
        CHECK(p.empty() && unused.empty());

        std::string code = p.new_code();
        CHECK(code.size() == 6);
        CHECK(!p.pair(code == "000000" ? "000001" : "000000", "x", unused, err));
        CHECK(p.pair(code, "Akira's PC", first, err));
        CHECK(first.size() == 64);
        CHECK(!p.pair(code, "replay", unused, err));

        code = p.new_code();
        CHECK(p.pair(code, "Mac\tBook\nčeština", second, err));
        CHECK(first != second);
        CHECK(!p.device_for(first).empty() && !p.device_for(second).empty());
        CHECK(p.device_for(first) != p.device_for(second));
        CHECK(p.device_for("").empty() && p.device_for("nope").empty());
    }
    {
        Pairing p(path);
        CHECK(p.devices().size() == 2);
        CHECK(p.devices()[0].name == "Akira's PC");
        CHECK(p.devices()[1].name == "Mac Book čeština");
        CHECK(!p.device_for(second).empty());

        std::ifstream in(path);
        const std::string stored((std::istreambuf_iterator<char>(in)), {});
        CHECK(stored.find(first) == std::string::npos);
        CHECK((std::filesystem::status(path).permissions() & std::filesystem::perms(077)) ==
              std::filesystem::perms::none);

        CHECK(p.remove(p.device_for(first)));
        CHECK(p.device_for(first).empty() && !p.device_for(second).empty());
        CHECK(!p.remove("unknown"));

        const std::string code = p.new_code(); // five wrong tries use a code up
        for (int i = 0; i < 5; ++i)
            CHECK(!p.pair("wrong", "x", unused, err));
        CHECK(!p.pair(code, "x", unused, err));
        CHECK(p.pair(p.new_code(), std::string(63, 'a') + "č", unused, err));
        CHECK(p.devices().back().name == std::string(63, 'a'));
    }
    {
        Pairing p(path, 0ms, 20ms);
        const std::string code = p.new_code();
        std::this_thread::sleep_for(40ms);
        CHECK(!p.pair(code, "late", unused, err));
    }
    {
        const std::string fresh = (dir / "fresh").string();
        Pairing p(fresh, 5min);
        CHECK(p.pair("", "first", first, err)); // just started, nothing paired
        CHECK(!p.pair("", "second", unused, err));
        CHECK(p.remove(p.device_for(first)));
        CHECK(!p.pair("", "after unpairing", unused, err));
        Pairing restarted(fresh, 5min);
        CHECK(restarted.pair("", "after a restart", unused, err));
        Pairing paired(fresh, 5min);
        CHECK(!paired.pair("", "already paired", unused, err));

        std::ofstream(fresh, std::ios::trunc) << "damaged";
        Pairing damaged(fresh, 5min);
        CHECK(damaged.empty() && !damaged.pair("", "x", unused, err));

        Pairing late((dir / "late").string(), 20ms);
        std::this_thread::sleep_for(40ms);
        CHECK(!late.pair("", "late", unused, err));
    }
    std::filesystem::remove_all(dir);
    std::puts("pairing ok");
}
