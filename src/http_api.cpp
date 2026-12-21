#include "http_api.hpp"

#include "httplib.h"

#include <algorithm>
#include <charconv>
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
    if (bridge.pairing().device_for(bearer_token(req)).empty()) {
        res.status = 401;
        res.set_content(R"({"error":"unauthorized"})", "application/json");
        return false;
    }
    return true;
}

std::string inputs_json(const std::vector<BridgeInput> &inputs)
{
    std::string out = "[";
    for (const auto &input : inputs) {
        if (out.size() > 1)
            out += ',';
        out += "{\"id\":\"" + json_escape(input.id) + "\",\"gain\":" + std::to_string(input.gain) +
               ",\"enabled\":" + (input.enabled ? "true" : "false") + "}";
    }
    return out + "]";
}

std::string status_json(const BridgeStatus &st)
{
    std::ostringstream o;
    o << "{"
      << "\"phase\":\"" << json_escape(st.phase) << "\","
      << "\"bridge_name\":\"" << json_escape(st.bridge_name) << "\","
      << "\"lib_version\":\"" << json_escape(st.lib_version) << "\","
      << "\"version\":\"" << json_escape(st.version) << "\","
      << "\"inputs\":" << inputs_json(st.inputs) << ","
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

bool json_hex4(const std::string &s, size_t pos, uint32_t &out)
{
    if (pos + 4 > s.size())
        return false;
    const auto r = std::from_chars(s.data() + pos, s.data() + pos + 4, out, 16);
    return r.ec == std::errc{} && r.ptr == s.data() + pos + 4;
}

void append_utf8(std::string &out, uint32_t c)
{
    if (c < 0x80) {
        out += static_cast<char>(c);
        return;
    }
    const int extra = c < 0x800 ? 1 : c < 0x10000 ? 2 : 3;
    out += static_cast<char>((0xff00 >> (extra + 1) & 0xff) | c >> (6 * extra));
    for (int i = extra - 1; i >= 0; --i)
        out += static_cast<char>(0x80 | (c >> (6 * i) & 0x3f));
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
    out.clear();
    for (size_t i = pos + 1; i < body.size(); ++i) {
        if (body[i] == '"')
            return true;
        if (body[i] != '\\') {
            out += body[i];
            continue;
        }
        if (++i >= body.size())
            return false;
        switch (body[i]) {
        case 'n':
        case 'r':
        case 't':
        case 'b':
        case 'f':
            out += ' ';
            break;
        case 'u': {
            uint32_t c = 0;
            if (!json_hex4(body, i + 1, c))
                return false;
            i += 4;
            uint32_t low = 0;
            if (c >= 0xd800 && c < 0xdc00 && body.compare(i + 1, 2, "\\u") == 0 && json_hex4(body, i + 3, low) &&
                low >= 0xdc00 && low < 0xe000) {
                c = 0x10000 + ((c - 0xd800) << 10) + (low - 0xdc00);
                i += 6;
            }
            append_utf8(out, c >= 0xd800 && c < 0xe000 ? 0xfffd : c);
            break;
        }
        default:
            out += body[i];
        }
    }
    return false;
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

    svr->Post("/v1/pair", [this](const httplib::Request &req, httplib::Response &res) {
        if (req.has_header("Origin")) { // only browsers send it: a website must not be able to pair
            res.status = 403;
            res.set_content(R"({"error":"Pair from an AkiCast app."})", "application/json");
            return;
        }
        std::string code, name, token, err;
        json_get_string(req.body, "code", code);
        json_get_string(req.body, "name", name);
        if (!bridge_.pairing().pair(code, name, token, err)) {
            res.status = 403;
            res.set_content(std::string("{\"error\":\"") + json_escape(err) + "\"}", "application/json");
            return;
        }
        res.set_content(std::string("{\"token\":\"") + token + "\",\"bridge_name\":\"" +
                            json_escape(bridge_.bridge_name()) + "\"}",
                        "application/json");
    });

    svr->Post("/v1/pair/code", [this](const httplib::Request &req, httplib::Response &res) {
        if (!require_auth(bridge_, req, res))
            return;
        const std::string code = bridge_.pairing().new_code();
        res.set_content("{\"code\":\"" + code + "\",\"expires_s\":" +
                            std::to_string(bridge_.pairing().code_lifetime().count()) + "}",
                        "application/json");
    });

    svr->Get("/v1/devices", [this](const httplib::Request &req, httplib::Response &res) {
        if (!require_auth(bridge_, req, res))
            return;
        const std::string self = bridge_.pairing().device_for(bearer_token(req));
        std::ostringstream o;
        o << "[";
        bool first = true;
        for (const auto &d : bridge_.pairing().devices()) {
            if (!first)
                o << ",";
            first = false;
            o << "{\"id\":\"" << json_escape(d.id) << "\",\"name\":\"" << json_escape(d.name)
              << "\",\"current\":" << (d.id == self ? "true" : "false") << "}";
        }
        o << "]";
        res.set_content(o.str(), "application/json");
    });

    svr->Delete("/v1/devices/:id", [this](const httplib::Request &req, httplib::Response &res) {
        if (!require_auth(bridge_, req, res))
            return;
        if (!bridge_.pairing().remove(req.path_params.at("id"))) {
            res.status = 404;
            res.set_content(R"({"error":"device not found"})", "application/json");
            return;
        }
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

    svr->Post("/v1/inputs/:id", [this](const httplib::Request &req, httplib::Response &res) {
        if (!require_auth(bridge_, req, res))
            return;
        BridgeInputChange change;
        if (long gain = 0; json_get_int(req.body, "gain", gain))
            change.gain = static_cast<int>(std::clamp(gain, -1L, 101L));
        if (bool enabled = false; json_get_bool(req.body, "enabled", enabled))
            change.enabled = enabled;
        json_get_string(req.body, "replaces", change.replaces);
        std::string err;
        if (!bridge_.set_input(req.path_params.at("id"), change, err)) {
            res.status = 400;
            res.set_content(std::string("{\"error\":\"") + json_escape(err) + "\"}", "application/json");
            return;
        }
        res.set_content(R"({"ok":true})", "application/json");
    });

    svr->Delete("/v1/inputs/:id", [this](const httplib::Request &req, httplib::Response &res) {
        if (!require_auth(bridge_, req, res))
            return;
        bridge_.remove_input(req.path_params.at("id"));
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
