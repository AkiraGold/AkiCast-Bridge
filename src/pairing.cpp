#include "pairing.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <sys/stat.h>

#include <openssl/rand.h>
#include <openssl/sha.h>

namespace {

constexpr int kMaxTries = 5;
constexpr size_t kMaxNameBytes = 64;

std::string hex(const unsigned char *data, size_t size)
{
    static const char *kHex = "0123456789abcdef";
    std::string out;
    for (size_t i = 0; i < size; ++i) {
        out += kHex[data[i] >> 4];
        out += kHex[data[i] & 0xf];
    }
    return out;
}

std::string random_hex(size_t bytes)
{
    std::vector<unsigned char> data(bytes);
    if (RAND_bytes(data.data(), static_cast<int>(bytes)) != 1)
        throw std::runtime_error("no secure random numbers available");
    return hex(data.data(), data.size());
}

std::string sha256_hex(const std::string &s)
{
    unsigned char digest[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char *>(s.data()), s.size(), digest);
    return hex(digest, sizeof(digest));
}

/* Names are stored one per line and shown in every app. */
std::string clean_name(std::string name)
{
    for (char &c : name) {
        if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f)
            c = ' ';
    }
    if (name.size() > kMaxNameBytes) {
        size_t end = kMaxNameBytes;
        while (end > 0 && (static_cast<unsigned char>(name[end]) & 0xc0) == 0x80)
            --end; // never cut a UTF-8 character in half
        name.resize(end);
    }
    return name.find_first_not_of(' ') == std::string::npos ? "Unnamed device" : name;
}

}

Pairing::Pairing(std::string path, std::chrono::milliseconds open_for, std::chrono::milliseconds code_lifetime)
    : path_(std::move(path)), code_lifetime_(code_lifetime)
{
    std::ifstream in(path_);
    PairedDevice d;
    while (in >> d.id >> d.token_hash && in.get() == '\t' && std::getline(in, d.name))
        devices_.push_back(d);

    // A list that exists but cannot be read must not count as "nothing paired yet".
    std::error_code ec;
    const auto size = std::filesystem::file_size(path_, ec);
    if (ec == std::errc::no_such_file_or_directory || (!ec && size == 0))
        open_until_ = std::chrono::steady_clock::now() + open_for;
}

bool Pairing::empty() const
{
    std::lock_guard lock(mu_);
    return devices_.empty();
}

bool Pairing::open() const
{
    std::lock_guard lock(mu_);
    return devices_.empty() && std::chrono::steady_clock::now() < open_until_;
}

std::vector<PairedDevice> Pairing::devices() const
{
    std::lock_guard lock(mu_);
    return devices_;
}

std::string Pairing::device_for(const std::string &token) const
{
    if (token.empty())
        return {};
    const std::string hash = sha256_hex(token);
    std::lock_guard lock(mu_);
    for (const auto &d : devices_) {
        if (d.token_hash == hash)
            return d.id;
    }
    return {};
}

std::chrono::seconds Pairing::code_lifetime() const
{
    return std::chrono::duration_cast<std::chrono::seconds>(code_lifetime_);
}

void Pairing::make_code()
{
    uint32_t value = 0;
    if (RAND_bytes(reinterpret_cast<unsigned char *>(&value), sizeof(value)) != 1)
        throw std::runtime_error("no secure random numbers available");
    char text[8];
    std::snprintf(text, sizeof(text), "%06u", static_cast<unsigned>(value % 1000000));
    code_ = text;
    tries_left_ = kMaxTries;
    code_expires_ = std::chrono::steady_clock::now() + code_lifetime_;
}

std::string Pairing::new_code()
{
    std::lock_guard lock(mu_);
    make_code();
    return code_;
}

bool Pairing::pair(const std::string &code, const std::string &name, std::string &token, std::string &err)
{
    std::lock_guard lock(mu_);
    const auto now = std::chrono::steady_clock::now();
    if (devices_.empty() && now < open_until_)
        return add_device(name, token, err);
    if (now >= code_expires_) {
        code_.clear();
        if (devices_.empty()) {
            make_code();
            std::fprintf(stderr, "pairing code: %s\n", code_.c_str());
        }
        err = devices_.empty()
                  ? "Enter the 6-digit code from the Bridge's log (docker logs akicast-bridge)."
                  : "Press Add device in an app that's already paired, then enter the code it shows.";
        return false;
    }
    if (tries_left_ <= 0) {
        // The used-up code keeps its lifetime, so guessing cannot simply ask for the next one.
        err = "Too many wrong codes. Wait 2 minutes or make a new code, then try again.";
        return false;
    }
    if (code.empty()) {
        err = devices_.empty() ? "Enter the 6-digit code from the Bridge's log (docker logs akicast-bridge)."
                               : "Enter the 6-digit code shown in the app that's already paired.";
        return false;
    }
    if (code != code_) {
        --tries_left_;
        err = "That code isn't right.";
        return false;
    }
    return add_device(name, token, err);
}

bool Pairing::add_device(const std::string &name, std::string &token, std::string &err)
{
    token = random_hex(32);
    auto updated = devices_;
    updated.push_back({random_hex(8), sha256_hex(token), clean_name(name)});
    if (!save(updated)) {
        err = "The Bridge couldn't save the pairing.";
        return false;
    }
    devices_ = std::move(updated);
    code_.clear();
    code_expires_ = {};
    open_until_ = {}; // unpairing everything later must not let the next caller straight in
    err.clear();
    return true;
}

bool Pairing::remove(const std::string &id)
{
    std::lock_guard lock(mu_);
    auto updated = devices_;
    std::erase_if(updated, [&id](const PairedDevice &d) { return d.id == id; });
    if (updated.size() == devices_.size() || !save(updated))
        return false;
    devices_ = std::move(updated);
    return true;
}

bool Pairing::save(const std::vector<PairedDevice> &devices) const
{
    const std::string tmp = path_ + ".tmp";
    std::ofstream out(tmp, std::ios::trunc);
    ::chmod(tmp.c_str(), 0600);
    for (const auto &d : devices)
        out << d.id << ' ' << d.token_hash << '\t' << d.name << '\n';
    out.close();
    return out && std::rename(tmp.c_str(), path_.c_str()) == 0;
}
