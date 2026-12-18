#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>

class MdnsAdvertiser {
public:
    MdnsAdvertiser(std::string instance_name, uint16_t port, bool paired);
    ~MdnsAdvertiser();

    void set_paired(bool paired);
    void start();
    void stop();

private:
    void loop();
    void send_announce(bool goodbye);

    std::string instance_name_;
    uint16_t port_;
    std::atomic<bool> paired_{false};
    std::atomic<bool> run_{false};
    std::thread thread_;
    int fd_ = -1;
};
