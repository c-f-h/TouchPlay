#include "touchplay.hpp"
#include <winhttp.h>
#include <chrono>
#include <stdexcept>
#include <set>

namespace tp {
struct HttpHandle {
    HINTERNET value = nullptr;
    explicit HttpHandle(HINTERNET h) : value(h) { if (!h) throw std::runtime_error("WinHTTP handle creation failed"); }
    ~HttpHandle() { if (value) WinHttpCloseHandle(value); }
};
struct WinHttpTransport::Impl {
    HttpHandle session{WinHttpOpen(L"TouchPlay/0.1", WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0)};
    HttpHandle connection;
    std::string cookie;
    Impl(const std::string& device, unsigned short port) : connection(WinHttpConnect(session.value, wide(device).c_str(), port, 0)) {
        if (!WinHttpSetTimeouts(session.value, 2000, 2000, 2000, 2000)) throw std::runtime_error("Cannot set control timeouts");
    }
    ~Impl() { if (!cookie.empty()) SecureZeroMemory(cookie.data(), cookie.size()); }
    Response request(const std::string& method, const std::string& path, const Json& payload, bool pairing = false) {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(6);
        HttpHandle request(WinHttpOpenRequest(connection.value, wide(method).c_str(), wide(path).c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0));
        DWORD disable = WINHTTP_DISABLE_REDIRECTS | WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_AUTHENTICATION;
        if (!WinHttpSetOption(request.value, WINHTTP_OPTION_DISABLE_FEATURE, &disable, sizeof disable)) throw std::runtime_error("Cannot disable HTTP redirects/cookies");
        std::string body = payload.is_null() ? "" : payload.dump();
        std::wstring headers = L"Content-Type: application/json\r\nAccept: application/json\r\n";
        if (!cookie.empty()) headers += L"Cookie: " + wide(cookie) + L"\r\n";
        if (!WinHttpSendRequest(request.value, headers.c_str(), static_cast<DWORD>(headers.size()), body.empty() ? nullptr : body.data(), static_cast<DWORD>(body.size()), static_cast<DWORD>(body.size()), 0) || !WinHttpReceiveResponse(request.value, nullptr))
            throw std::runtime_error("Touch control connection failed");
        DWORD status = 0, size = sizeof status;
        if (!WinHttpQueryHeaders(request.value, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX)) throw std::runtime_error("Missing HTTP status");
        if (pairing && status == 200) {
            wchar_t header[512]{}; size = sizeof header;
            if (!WinHttpQueryHeaders(request.value, WINHTTP_QUERY_SET_COOKIE, WINHTTP_HEADER_NAME_BY_INDEX, header, &size, WINHTTP_NO_HEADER_INDEX)) throw std::runtime_error("Pairing response has no session cookie");
            auto value = utf8(header); value = value.substr(0, value.find(';'));
            if (value.size() != 75 || value.rfind("sb_session=", 0) != 0 || value.substr(11).find_first_not_of("0123456789abcdef") != std::string::npos)
                throw std::runtime_error("Invalid pairing cookie");
            cookie = std::move(value);
        }
        std::string received;
        char buffer[4096]; DWORD got = 0;
        do {
            if (std::chrono::steady_clock::now() >= deadline) throw std::runtime_error("Touch response deadline exceeded");
            if (!WinHttpReadData(request.value, buffer, sizeof buffer, &got)) throw std::runtime_error("Touch response read failed");
            if (received.size() + got > 8192) throw std::runtime_error("Touch response exceeds bound");
            received.append(buffer, got);
        } while (got);
        Json parsed = Json::object();
        try { if (!received.empty()) parsed = Json::parse(received); } catch (...) { throw std::runtime_error("Malformed Touch JSON response"); }
        return {static_cast<int>(status), std::move(parsed)};
    }
};
WinHttpTransport::WinHttpTransport(const std::string& d, unsigned short p) : impl_(std::make_unique<Impl>(d, p)) {}
WinHttpTransport::~WinHttpTransport() = default;
Response WinHttpTransport::request(const std::string& m, const std::string& p, const Json& b) { return impl_->request(m, p, b); }
void WinHttpTransport::pair(const std::string& pin) {
    if (pin.size() != 6 || pin.find_first_not_of("0123456789") != std::string::npos) throw std::runtime_error("Physical PIN must have six digits");
    auto result = impl_->request("POST", "/api/auth/pair", {{"pin", pin}}, true);
    if (result.status != 200) throw std::runtime_error("Physical PIN pairing failed (HTTP " + std::to_string(result.status) + ")");
}
static Json require(Response r, int code) {
    if (r.status != code) throw std::runtime_error("Touch API HTTP " + std::to_string(r.status) + ": " + r.body.value("error", std::string("request rejected")));
    return r.body;
}
static bool terminal(const std::string& state) { return state == "completed" || state == "stopped" || state == "failed" || state == "preempted" || state == "expired"; }
static bool same(const Json& a, const Json& b) { return a.at("boot_id") == b.at("boot_id") && a.at("session_id") == b.at("session_id") && a.at("generation") == b.at("generation"); }
int run_session(Transport& http, Json create, const SessionOptions& options) {
    using Clock = std::chrono::steady_clock;
    auto wait = options.wait ? options.wait : [](unsigned ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); };
    auto cap = require(http.request("GET", "/api/local-playback/capabilities"), 200);
    if (cap.at("api_version") != 1 || !cap.at("ready").get<bool>()) throw std::runtime_error("Touch playback API not ready");
    if (!create.contains("request_id")) create["request_id"] = random_id();
    Json identity;
    // A lost create response is retried with the identical id and payload.
    auto deadline = Clock::now() + std::chrono::milliseconds(options.reconnect_ms);
    for (;;) {
        try { identity = require(http.request("POST", "/api/local-playback/sessions", create), 202); break; }
        catch (...) { if (Clock::now() >= deadline || options.cancelled()) throw; wait(options.poll_ms); }
    }
    auto sid = identity.at("session_id").get<std::string>();
    if (!identity.at("generation").is_number_unsigned() || identity.at("generation").get<uint64_t>() == 0 || sid.empty() || sid.size() > 63 || sid.find_first_not_of("0123456789abcdef-") != std::string::npos)
        throw std::runtime_error("Unexpected accepted session identity");
    auto path = "/api/local-playback/sessions/" + identity.at("session_id").get<std::string>();
    Json guard = {{"boot_id", identity.at("boot_id")}, {"generation", identity.at("generation")}};
    Json stop = guard; stop["command_id"] = random_id(); stop["action"] = "stop";
    auto guarded_stop = [&] { try { http.request("POST", path + "/commands", stop); } catch (...) {} };
    if (identity.at("boot_id") != cap.at("boot_id")) { guarded_stop(); throw std::runtime_error("Touch restarted while accepting playback"); }
    auto heartbeat = Clock::now();
    auto last_good = Clock::now();
    bool stopping = false, lost = false;
    Clock::time_point stop_deadline{};
    uint64_t revision = 0;
    std::string previous;
    Json pending;
    try {
        for (;;) {
            if (options.cancelled() && !stopping) { stopping = true; stop_deadline = Clock::now() + std::chrono::milliseconds(options.reconnect_ms); pending = stop; }
            try {
                if (pending.is_null() && !stopping) {
                    auto action = options.action();
                    if (action == "pause" || action == "play" || action == "stop") {
                        pending = guard; pending["command_id"] = random_id(); pending["action"] = action;
                        if (action == "stop") { stopping = true; stop_deadline = Clock::now() + std::chrono::milliseconds(options.reconnect_ms); }
                    }
                }
                if (!pending.is_null()) { require(http.request("POST", path + "/commands", pending), 202); pending = nullptr; }
                auto response = http.request("GET", path);
                if (response.status == 404 || response.status == 409 || response.status == 401) { guarded_stop(); throw std::logic_error("Session no longer owned or available"); }
                auto status = require(std::move(response), 200);
                if (!same(identity, status)) { guarded_stop(); throw std::logic_error("Touch session identity changed"); }
                auto next_revision = status.at("revision").get<uint64_t>();
                if (next_revision < revision) throw std::runtime_error("Regressed Touch revision");
                revision = next_revision;
                auto state = status.at("state").get<std::string>();
                if (state != previous) { options.report(state); previous = state; }
                last_good = Clock::now();
                // Transfer completion is deliberately absent from this condition.
                if (terminal(state)) return (state == "completed" || state == "stopped") && !lost ? 0 : 1;
                if (Clock::now() >= heartbeat && !stopping) {
                    auto renewed = require(http.request("POST", path + "/heartbeat", guard), 202);
                    if (!same(identity, renewed)) throw std::logic_error("Heartbeat identity changed");
                    heartbeat = Clock::now() + std::chrono::milliseconds(options.heartbeat_ms);
                }
            } catch (const std::logic_error&) { throw; }
            catch (...) {
                // Loss of status ends this invocation; recovery is only to stop
                // its own session and observe terminal acknowledgement.
                if (!stopping) {
                    options.report("Control unavailable; stopping owned session");
                    lost = true; stopping = true; stop_deadline = last_good + std::chrono::milliseconds(options.reconnect_ms);
                }
                pending = stop;
            }
            if (stopping && Clock::now() >= stop_deadline) throw std::runtime_error("Control recovery deadline exceeded; Touch lease will clean up");
            wait(options.poll_ms);
        }
    } catch (...) { guarded_stop(); throw; }
}
}
