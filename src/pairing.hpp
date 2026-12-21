#pragma once

#include <chrono>
#include <mutex>
#include <string>
#include <vector>

struct PairedDevice {
    std::string id;
    std::string token_hash;
    std::string name;
};

/* Devices allowed to control the Bridge. Each holds its own token; only the token's hash is stored. */
class Pairing {
public:
    /* open_for: how long after the start the first device may pair without a code. */
    explicit Pairing(std::string path, std::chrono::milliseconds open_for = {},
                     std::chrono::milliseconds code_lifetime = std::chrono::minutes(2));

    bool empty() const;
    bool open() const;
    std::vector<PairedDevice> devices() const;

    std::string device_for(const std::string &token) const;

    /* A fresh code for adding a device. Only for callers that are already paired. */
    std::string new_code();
    std::chrono::seconds code_lifetime() const;

    /* Trades a code for a token. While nothing is paired, the code is written to the log. */
    bool pair(const std::string &code, const std::string &name, std::string &token, std::string &err);
    bool remove(const std::string &id);

private:
    void make_code();
    bool add_device(const std::string &name, std::string &token, std::string &err);
    bool save(const std::vector<PairedDevice> &devices) const;

    mutable std::mutex mu_;
    const std::string path_;
    const std::chrono::milliseconds code_lifetime_;
    std::vector<PairedDevice> devices_;
    std::string code_;
    int tries_left_ = 0;
    std::chrono::steady_clock::time_point code_expires_{};
    std::chrono::steady_clock::time_point open_until_{};
};
