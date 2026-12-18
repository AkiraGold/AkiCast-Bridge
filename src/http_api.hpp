#pragma once

#include "bridge.hpp"

#include <atomic>
#include <memory>
#include <thread>

class HttpApi {
public:
    explicit HttpApi(Bridge &bridge);
    ~HttpApi();

    bool start(uint16_t port);
    void stop();

private:
    Bridge &bridge_;
    std::unique_ptr<std::thread> thread_;
    std::atomic<bool> run_{false};
    void *server_ = nullptr; // httplib::Server*
};
