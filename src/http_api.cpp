#include "http_api.hpp"

#include "httplib.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <sstream>
#include <thread>

namespace {

std::string json_escape(const std::string &s)
{
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
        case '\\':
            out += "\\\\";
            break;
        case '"':
            out += "\\\"";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            out += c;
            break;
        }
    }
    return out;
}

std::string bearer_token(const httplib::Request &req)
{
    const auto it = req.headers.find("Authorization");
    if (it == req.headers.end())
        return {};
    const std::string &h = it->second;
    const std::string prefix = "Bearer ";
    if (h.rfind(prefix, 0) != 0)
        return {};
    return h.substr(prefix.size());
}

bool require_auth(Bridge &bridge, const httplib::Request &req, httplib::Response &res)
{
    if (!bridge.paired()) {
        res.status = 401;
        res.set_content(R"({"error":"not paired"})", "application/json");
        return false;
    }
    if (!bridge.check_token(bearer_token(req))) {
        res.status = 401;
        res.set_content(R"({"error":"unauthorized"})", "application/json");
        return false;
    }
    return true;
}

std::string status_json(const BridgeStatus &st)
{
    std::ostringstream o;
    o << "{"
      << "\"phase\":\"" << json_escape(st.phase) << "\","
      << "\"bridge_name\":\"" << json_escape(st.bridge_name) << "\","
      << "\"lib_version\":\"" << json_escape(st.lib_version) << "\","
      << "\"version\":\"" << json_escape(st.version) << "\","
      << "\"paired\":" << (st.paired ? "true" : "false") << ","
      << "\"selected_source\":\"" << json_escape(st.selected_source) << "\","
      << "\"receiver_name\":\"" << json_escape(st.receiver_name) << "\","
      << "\"receiver_host\":\"" << json_escape(st.receiver_host) << "\","
      << "\"receiver_port\":" << st.receiver_port << ","
      << "\"volume\":" << st.volume << ","
      << "\"volume_reported\":" << st.volume_reported << ","
      << "\"latency_auto\":" << (st.latency_auto ? "true" : "false") << ","
      << "\"latency_ms\":" << st.latency_ms << ","
      << "\"latency_now_ms\":" << st.latency_now_ms << ","
      << "\"sample_rate\":" << st.sample_rate << ","
      << "\"bits\":" << st.bits << ","
      << "\"underruns\":" << st.underruns << ","
      << "\"dropped\":" << st.dropped << ","
      << "\"queued\":" << st.queued << ","
      << "\"capture_ms\":" << st.capture_ms << ","
      << "\"error\":\"" << json_escape(st.error) << "\""
      << "}";
    return o.str();
}

bool json_get_string(const std::string &body, const char *key, std::string &out)
{
    const std::string pat = std::string("\"") + key + "\"";
    auto pos = body.find(pat);
    if (pos == std::string::npos)
        return false;
    pos = body.find(':', pos);
    if (pos == std::string::npos)
        return false;
    pos = body.find('"', pos);
    if (pos == std::string::npos)
        return false;
    const auto end = body.find('"', pos + 1);
    if (end == std::string::npos)
        return false;
    out = body.substr(pos + 1, end - pos - 1);
    return true;
}

bool json_get_int(const std::string &body, const char *key, long &out)
{
    const std::string pat = std::string("\"") + key + "\"";
    auto pos = body.find(pat);
    if (pos == std::string::npos)
        return false;
    pos = body.find(':', pos);
    if (pos == std::string::npos)
        return false;
    ++pos;
    while (pos < body.size() && (body[pos] == ' ' || body[pos] == '\t'))
        ++pos;
    char *end = nullptr;
    out = std::strtol(body.c_str() + pos, &end, 10);
    return end != body.c_str() + pos;
}

bool json_get_bool(const std::string &body, const char *key, bool &out)
{
    const std::string pat = std::string("\"") + key + "\"";
    auto pos = body.find(pat);
    if (pos == std::string::npos)
        return false;
    pos = body.find(':', pos);
    if (pos == std::string::npos)
        return false;
    const auto true_pos = body.find("true", pos);
    const auto false_pos = body.find("false", pos);
    if (true_pos != std::string::npos && (false_pos == std::string::npos || true_pos < false_pos)) {
        out = true;
        return true;
    }
    if (false_pos != std::string::npos) {
        out = false;
        return true;
    }
    return false;
}

}

HttpApi::HttpApi(Bridge &bridge) : bridge_(bridge) {}

HttpApi::~HttpApi()
{
    stop();
}

bool HttpApi::start(uint16_t port)
{
    if (run_)
        return true;
    auto *svr = new httplib::Server();
    server_ = svr;

    svr->Get("/v1/health", [](const httplib::Request &, httplib::Response &res) {
        res.set_content(R"({"ok":true})", "application/json");
    });

    svr->Post("/v1/pair", [this](const httplib::Request &, httplib::Response &res) {
        std::string token, err;
        if (!bridge_.pair(token, err)) {
            res.status = 409;
            res.set_content(std::string("{\"error\":\"") + json_escape(err) + "\"}", "application/json");
            return;
        }
        res.set_content(std::string("{\"token\":\"") + json_escape(token) + "\",\"bridge_name\":\"" +
                            json_escape(bridge_.bridge_name()) + "\"}",
                        "application/json");
    });

    svr->Post("/v1/unpair", [this](const httplib::Request &req, httplib::Response &res) {
        if (!require_auth(bridge_, req, res))
            return;
        bridge_.unpair();
        res.set_content(R"({"ok":true})", "application/json");
    });

    svr->Get("/v1/status", [this](const httplib::Request &req, httplib::Response &res) {
        if (!require_auth(bridge_, req, res))
            return;
        res.set_content(status_json(bridge_.status()), "application/json");
    });

    svr->Get("/v1/sources", [this](const httplib::Request &req, httplib::Response &res) {
        if (!require_auth(bridge_, req, res))
            return;
        std::ostringstream o;
        o << "[";
        bool first = true;
        for (const auto &s : bridge_.sources()) {
            if (!first)
                o << ",";
            first = false;
            o << "{\"id\":\"" << json_escape(s.id) << "\",\"label\":\"" << json_escape(s.label) << "\"}";
        }
        o << "]";
        res.set_content(o.str(), "application/json");
    });

    svr->Post("/v1/sources/:id/select", [this](const httplib::Request &req, httplib::Response &res) {
        if (!require_auth(bridge_, req, res))
            return;
        std::string err;
        const std::string id = req.path_params.at("id");
        if (!bridge_.select_source(id, err)) {
            res.status = 400;
            res.set_content(std::string("{\"error\":\"") + json_escape(err) + "\"}", "application/json");
            return;
        }
        res.set_content(R"({"ok":true})", "application/json");
    });

    svr->Post("/v1/sources/:id/gain", [this](const httplib::Request &req, httplib::Response &res) {
        if (!require_auth(bridge_, req, res))
            return;
        long value = 0;
        if (!json_get_int(req.body, "value", value) || value < 0 || value > 100) {
            res.status = 400;
            res.set_content(R"({"error":"value must be between 0 and 100"})", "application/json");
            return;
        }
        std::string err;
        if (!bridge_.set_source_gain(req.path_params.at("id"), static_cast<int>(value), err)) {
            res.status = 400;
            res.set_content(std::string("{\"error\":\"") + json_escape(err) + "\"}", "application/json");
            return;
        }
        res.set_content(R"({"ok":true})", "application/json");
    });

    svr->Get("/v1/receivers", [this](const httplib::Request &req, httplib::Response &res) {
        if (!require_auth(bridge_, req, res))
            return;
        std::ostringstream o;
        o << "[";
        bool first = true;
        for (const auto &r : bridge_.receivers()) {
            if (!first)
                o << ",";
            first = false;
            o << "{\"id\":\"" << json_escape(r.id) << "\",\"name\":\"" << json_escape(r.name)
              << "\",\"host\":\"" << json_escape(r.host) << "\",\"port\":" << r.port << ",\"model\":\""
              << json_escape(r.model) << "\"}";
        }
        o << "]";
        res.set_content(o.str(), "application/json");
    });

    svr->Post("/v1/receivers/discover", [this](const httplib::Request &req, httplib::Response &res) {
        if (!require_auth(bridge_, req, res))
            return;
        std::string err;
        const int n = bridge_.discover_receivers(3000, err);
        if (n < 0) {
            res.status = 500;
            res.set_content(std::string("{\"error\":\"") + json_escape(err) + "\"}", "application/json");
            return;
        }
        res.set_content(std::string("{\"count\":") + std::to_string(n) + "}", "application/json");
    });

    svr->Post("/v1/connect", [this](const httplib::Request &req, httplib::Response &res) {
        if (!require_auth(bridge_, req, res))
            return;
        std::string host;
        long port = 7000;
        json_get_string(req.body, "host", host);
        json_get_int(req.body, "port", port);
        if (host.empty()) {
            res.status = 400;
            res.set_content(R"({"error":"host required"})", "application/json");
            return;
        }
        std::string err;
        if (!bridge_.connect(host, static_cast<uint16_t>(port), err)) {
            res.status = 500;
            res.set_content(std::string("{\"error\":\"") + json_escape(err) + "\"}", "application/json");
            return;
        }
        res.set_content(R"({"ok":true})", "application/json");
    });

    svr->Post("/v1/disconnect", [this](const httplib::Request &req, httplib::Response &res) {
        if (!require_auth(bridge_, req, res))
            return;
        bridge_.disconnect();
        res.set_content(R"({"ok":true})", "application/json");
    });

    svr->Post("/v1/volume", [this](const httplib::Request &req, httplib::Response &res) {
        if (!require_auth(bridge_, req, res))
            return;
        long value = 0;
        if (!json_get_int(req.body, "value", value)) {
            res.status = 400;
            res.set_content(R"({"error":"value required"})", "application/json");
            return;
        }
        bridge_.set_volume(static_cast<int>(value));
        res.set_content(R"({"ok":true})", "application/json");
    });

    svr->Post("/v1/latency", [this](const httplib::Request &req, httplib::Response &res) {
        if (!require_auth(bridge_, req, res))
            return;
        bool auto_mode = true;
        long ms = 100;
        json_get_bool(req.body, "auto", auto_mode);
        json_get_int(req.body, "ms", ms);
        bridge_.set_latency(auto_mode, static_cast<uint32_t>(ms));
        res.set_content(R"({"ok":true})", "application/json");
    });

    svr->Post("/v1/format", [this](const httplib::Request &req, httplib::Response &res) {
        if (!require_auth(bridge_, req, res))
            return;
        long rate = 0;
        long bits = 0;
        std::string err = "rate and bits required";
        if (!json_get_int(req.body, "rate", rate) || !json_get_int(req.body, "bits", bits) || rate < 0 ||
            bits < 0 || !bridge_.set_format(static_cast<uint32_t>(rate), static_cast<uint32_t>(bits), err)) {
            res.status = 400;
            res.set_content(std::string("{\"error\":\"") + json_escape(err) + "\"}", "application/json");
            return;
        }
        res.set_content(R"({"ok":true})", "application/json");
    });

    run_ = true;
    thread_ = std::make_unique<std::thread>([this, svr, port]() {
        try {
            std::fprintf(stderr, "http listening on 0.0.0.0:%u\n", static_cast<unsigned>(port));
            svr->listen("0.0.0.0", static_cast<int>(port));
        } catch (const std::exception &ex) {
            std::fprintf(stderr, "http thread exception: %s\n", ex.what());
        } catch (...) {
            std::fprintf(stderr, "http thread unknown exception\n");
        }
        run_ = false;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    return true;
}

void HttpApi::stop()
{
    if (server_) {
        auto *svr = static_cast<httplib::Server *>(server_);
        svr->stop();
        if (thread_ && thread_->joinable())
            thread_->join();
        delete svr;
        server_ = nullptr;
        thread_.reset();
    }
    run_ = false;
}
