#include "mdns_advertise.hpp"
#include "version.hpp"

#include <arpa/inet.h>
#include <cstring>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <vector>

namespace {

constexpr const char *kGroup = "224.0.0.251";
constexpr uint16_t kPort = 5353;

void write_u16(std::vector<uint8_t> &b, uint16_t v)
{
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xff));
    b.push_back(static_cast<uint8_t>(v & 0xff));
}

void write_u32(std::vector<uint8_t> &b, uint32_t v)
{
    b.push_back(static_cast<uint8_t>((v >> 24) & 0xff));
    b.push_back(static_cast<uint8_t>((v >> 16) & 0xff));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xff));
    b.push_back(static_cast<uint8_t>(v & 0xff));
}

void write_name(std::vector<uint8_t> &b, const std::string &dotted)
{
    size_t start = 0;
    while (start < dotted.size()) {
        size_t dot = dotted.find('.', start);
        if (dot == std::string::npos)
            dot = dotted.size();
        const size_t len = dot - start;
        b.push_back(static_cast<uint8_t>(len));
        for (size_t i = start; i < dot; ++i)
            b.push_back(static_cast<uint8_t>(dotted[i]));
        start = dot + 1;
    }
    b.push_back(0);
}

std::string sanitize_instance(std::string name)
{
    for (char &c : name) {
        if (c == '.' || c == ' ' || c == '/' || c == '\\')
            c = '-';
    }
    if (name.empty())
        name = "AkiCast-Bridge";
    return name;
}

} // namespace

MdnsAdvertiser::MdnsAdvertiser(std::string instance_name, uint16_t port, bool paired)
    : instance_name_(sanitize_instance(std::move(instance_name))), port_(port), paired_(paired)
{
}

MdnsAdvertiser::~MdnsAdvertiser()
{
    stop();
}

void MdnsAdvertiser::set_paired(bool paired)
{
    paired_ = paired;
}

void MdnsAdvertiser::start()
{
    if (run_)
        return;
    fd_ = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd_ < 0) {
        std::perror("mdns socket");
        return;
    }
    int yes = 1;
    setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
#ifdef SO_REUSEPORT
    setsockopt(fd_, SOL_SOCKET, SO_REUSEPORT, &yes, sizeof(yes));
#endif
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(kPort);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd_, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0)
        std::perror("mdns bind");
    unsigned char ttl = 255;
    setsockopt(fd_, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));

    run_ = true;
    thread_ = std::thread([this]() { loop(); });
}

void MdnsAdvertiser::stop()
{
    if (!run_)
        return;
    run_ = false;
    send_announce(true);
    if (thread_.joinable())
        thread_.join();
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

void MdnsAdvertiser::send_announce(bool goodbye)
{
    if (fd_ < 0)
        return;

    const std::string service = "_akicast-bridge._tcp.local";
    const std::string full = instance_name_ + "." + service;
    const std::string host = instance_name_ + ".local";
    const uint32_t ttl = goodbye ? 0 : 120;

    std::vector<uint8_t> pkt;
    write_u16(pkt, 0);
    write_u16(pkt, 0x8400); // response, AA
    write_u16(pkt, 0);
    write_u16(pkt, 3); // PTR + SRV + TXT
    write_u16(pkt, 0);
    write_u16(pkt, 0);

    write_name(pkt, service);
    write_u16(pkt, 12); // PTR
    write_u16(pkt, 1);  // IN
    write_u32(pkt, ttl);
    std::vector<uint8_t> ptr_rdata;
    write_name(ptr_rdata, full);
    write_u16(pkt, static_cast<uint16_t>(ptr_rdata.size()));
    pkt.insert(pkt.end(), ptr_rdata.begin(), ptr_rdata.end());

    write_name(pkt, full);
    write_u16(pkt, 33); // SRV
    write_u16(pkt, 1);
    write_u32(pkt, ttl);
    std::vector<uint8_t> srv;
    write_u16(srv, 0);
    write_u16(srv, 0);
    write_u16(srv, port_);
    write_name(srv, host);
    write_u16(pkt, static_cast<uint16_t>(srv.size()));
    pkt.insert(pkt.end(), srv.begin(), srv.end());

    write_name(pkt, full);
    write_u16(pkt, 16); // TXT
    write_u16(pkt, 1);
    write_u32(pkt, ttl);
    const std::string txt1 = std::string("name=") + instance_name_;
    const std::string txt2 = std::string("ver=") + kBridgeVersion;
    const std::string txt3 = paired_ ? "paired=1" : "paired=0";
    std::vector<uint8_t> txt;
    for (const std::string &s : {txt1, txt2, txt3}) {
        txt.push_back(static_cast<uint8_t>(s.size()));
        txt.insert(txt.end(), s.begin(), s.end());
    }
    write_u16(pkt, static_cast<uint16_t>(txt.size()));
    pkt.insert(pkt.end(), txt.begin(), txt.end());

    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(kPort);
    inet_pton(AF_INET, kGroup, &dst.sin_addr);
    sendto(fd_, pkt.data(), pkt.size(), 0, reinterpret_cast<sockaddr *>(&dst), sizeof(dst));
}

void MdnsAdvertiser::loop()
{
    send_announce(false);
    auto next = std::chrono::steady_clock::now();
    while (run_) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= next) {
            send_announce(false);
            next = now + std::chrono::seconds(30);
        }
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(fd_, &fds);
        timeval tv{0, 200000};
        if (select(fd_ + 1, &fds, nullptr, nullptr, &tv) > 0 && FD_ISSET(fd_, &fds)) {
            uint8_t buf[1500];
            sockaddr_in src{};
            socklen_t sl = sizeof(src);
            const ssize_t n = recvfrom(fd_, buf, sizeof(buf), 0, reinterpret_cast<sockaddr *>(&src), &sl);
            if (n > 12)
                send_announce(false);
        }
    }
}
