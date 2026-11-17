#include "touchplay.hpp"
#include <winhttp.h>
#include <algorithm>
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
    Impl(const std::string& device, unsigned short port) : connection(WinHttpConnect(session.value, wide(device).c_str(), port, 0)) {
        if (!WinHttpSetTimeouts(session.value, 2000, 2000, 2000, 2000)) throw std::runtime_error("Cannot set control timeouts");
    }
    Response request(const std::string& method, const std::string& path, const Json& payload) {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(6);
        HttpHandle request(WinHttpOpenRequest(connection.value, wide(method).c_str(), wide(path).c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0));
        DWORD disable = WINHTTP_DISABLE_REDIRECTS | WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_AUTHENTICATION;
        if (!WinHttpSetOption(request.value, WINHTTP_OPTION_DISABLE_FEATURE, &disable, sizeof disable)) throw std::runtime_error("Cannot disable HTTP redirects/cookies");
        std::string body = payload.is_null() ? "" : payload.dump();
        std::wstring headers = L"Content-Type: application/json\r\nAccept: application/json\r\n";
        if (!WinHttpSendRequest(request.value, headers.c_str(), static_cast<DWORD>(headers.size()), body.empty() ? nullptr : body.data(), static_cast<DWORD>(body.size()), static_cast<DWORD>(body.size()), 0) || !WinHttpReceiveResponse(request.value, nullptr))
            throw std::runtime_error("Touch control connection failed");
        DWORD status = 0, size = sizeof status;
        if (!WinHttpQueryHeaders(request.value, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX)) throw std::runtime_error("Missing HTTP status");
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
    auto controls = cap.value("controls", Json::array());
    const bool can_seek = controls.is_array() && std::find(controls.begin(),controls.end(),"seek") != controls.end();
    if (!can_seek && create.contains("seekable")) create.erase("seekable");
    auto duration = [](const Json& request) {
        if (!request.is_object() || !request.value("seekable",false)) return uint64_t(0);
        return request.at("track").value("duration_ms",uint64_t(0));
    };
    uint64_t seek_duration = duration(create), position = 0;
    options.seek_enabled(seek_duration != 0);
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
    std::string remote_client;
    unsigned remote_sequence = 0;
    Json pending;
    std::string seek_id;
    Clock::time_point seek_deadline{};
    Json replacement;
    Clock::time_point replacement_deadline{};
    try {
        for (;;) {
            if (options.cancelled() && !stopping && replacement.is_null()) { stopping = true; stop_deadline = Clock::now() + std::chrono::milliseconds(options.reconnect_ms); pending = stop; }
            if (!stopping) {
                if (replacement.is_null()) {
                    replacement = options.replacement();
                    if (!replacement.is_null()) {
                        if (!can_seek && replacement.contains("seekable")) replacement.erase("seekable");
                        replacement["request_id"] = random_id();
                        replacement_deadline = Clock::now() + std::chrono::milliseconds(options.reconnect_ms);
                    }
                }
                if (!replacement.is_null()) {
                    Response response{};
                    bool received = false;
                    try { response = http.request("POST", "/api/local-playback/sessions", replacement); received = true; }
                    catch (...) { /* Retry the same request while maintaining the old lease. */ }
                    if (received && response.status >= 400 && response.status < 500) {
                        options.replacement_rejected("Touch rejected replacement: HTTP " + std::to_string(response.status));
                        replacement = nullptr;
                    } else if (received && response.status == 202) {
                        // Install the new identity before any further controls or status reads.
                        auto next = response.body;
                        auto next_sid = next.at("session_id").get<std::string>();
                        if (!next.at("generation").is_number_unsigned() || !next.at("generation").get<uint64_t>() ||
                            next_sid.empty() || next_sid.size() > 63 || next_sid.find_first_not_of("0123456789abcdef-") != std::string::npos)
                            throw std::runtime_error("Unexpected replacement session identity");
                        identity = std::move(next);
                        path = "/api/local-playback/sessions/" + next_sid;
                        guard = {{"boot_id", identity.at("boot_id")}, {"generation", identity.at("generation")}};
                        stop = guard; stop["command_id"] = random_id(); stop["action"] = "stop";
                        if (identity.at("boot_id") != cap.at("boot_id")) throw std::runtime_error("Touch restarted during replacement");
                        pending = nullptr; revision = 0; previous.clear();
                        seek_id.clear(); position = 0; seek_duration = duration(replacement);
                        heartbeat = last_good = Clock::now();
                        replacement = nullptr;
                        options.replacement_accepted();
                        options.seek_enabled(seek_duration != 0);
                    } else if (Clock::now() >= replacement_deadline) {
                        throw std::runtime_error("Replacement acknowledgement unavailable; exiting, Touch lease will clean up");
                    }
                }
            }
            // Resolve an in-flight replacement before stopping: its acknowledgement
            // may have been lost after the Touch already transferred ownership.
            if (options.cancelled() && !stopping && replacement.is_null()) { stopping = true; stop_deadline = Clock::now() + std::chrono::milliseconds(options.reconnect_ms); pending = stop; }
            try {
                if (pending.is_null() && !stopping && replacement.is_null()) {
                    auto action = options.action();
                    auto target = action.empty() ? options.seek_action() : std::optional<uint64_t>{};
                    if (seek_duration && action == "seek_back") target = position > 30000 ? position - 30000 : 0;
                    if (seek_duration && action == "seek_forward")
                        target = std::min(std::min(position, seek_duration) + 30000, seek_duration - 1);
                    if (target) {
                        if (seek_duration && seek_id.empty() && *target < seek_duration &&
                            (previous == "playing" || previous == "paused")) {
                            seek_id = random_id();
                            seek_deadline = Clock::now() + std::chrono::seconds(20);
                            pending = guard;
                            pending["action"] = "seek";
                            pending["command_id"] = seek_id;
                            pending["target_ms"] = *target;
                        } else options.seek_finished("Seek unavailable");
                    }
                    if (action == "volume_down" || action == "volume_up") {
                        // Relative volume steps are device-wide remote inputs. Renew
                        // the short lease on demand and send each step only once.
                        try {
                            if (remote_client.empty()) remote_client = random_id();
                            auto lease = require(http.request("POST", "/api/remote/session", {{"client", remote_client}, {"source", "fb0"}}), 200);
                            if (!options.cancelled()) {
                                if (lease.at("readonly").get<bool>()) throw std::runtime_error("Web management is read-only");
                                require(http.request("POST", "/api/remote/input", {
                                    {"client", remote_client}, {"control", action}, {"phase", "short"}, {"sequence", ++remote_sequence}
                                }), 202);
                                options.volume_report("");
                            }
                        } catch (const std::exception& e) {
                            options.volume_report(std::string("Touch volume: ") + e.what());
                        }
                    } else if ((action == "pause" || action == "play") && !seek_id.empty()) {
                        options.report("Wait for seek confirmation");
                    } else if (action == "pause" || action == "play" || action == "stop") {
                        pending = guard; pending["command_id"] = random_id(); pending["action"] = action;
                        if (action == "stop") { stopping = true; stop_deadline = Clock::now() + std::chrono::milliseconds(options.reconnect_ms); }
                    }
                }
                if (!pending.is_null() && pending["action"] == "seek") {
                    std::optional<Response> response;
                    try { response = http.request("POST", path + "/commands", pending); }
                    catch (const std::exception&) {} // Confirm or retry the same command after a lost reply.
                    if (response) {
                        if (response->status == 202) pending = nullptr;
                        else if (response->status >= 400 && response->status < 500) {
                            options.seek_finished("Seek rejected");
                            pending = nullptr;
                            seek_id.clear();
                        }
                    }
                } else if (!pending.is_null()) {
                    require(http.request("POST", path + "/commands", pending), 202);
                    pending = nullptr;
                }
                auto response = http.request("GET", path);
                if (response.status == 404 || response.status == 409 || response.status == 401) { guarded_stop(); throw std::logic_error("Session no longer owned or available"); }
                auto status = require(std::move(response), 200);
                if (!same(identity, status)) { guarded_stop(); throw std::logic_error("Touch session identity changed"); }
                auto next_revision = status.at("revision").get<uint64_t>();
                if (next_revision < revision) throw std::runtime_error("Regressed Touch revision");
                revision = next_revision;
                auto state = status.at("state").get<std::string>();
                position = status.value("position_ms",uint64_t(0));
                if (replacement.is_null()) options.status(status);
                if (!seek_id.empty() && status.value("seek_id",std::string()) == seek_id) {
                    if (!pending.is_null() && pending["action"] == "seek") pending = nullptr;
                    const auto result = status.value("seek_state",std::string());
                    if (result == "applied" || result == "failed") {
                        options.seek_finished(result == "applied" ? "" : "Seek failed");
                        seek_id.clear();
                    }
                }
                if (!seek_id.empty() && Clock::now() >= seek_deadline) {
                    if (!pending.is_null() && pending["action"] == "seek") pending = nullptr;
                    seek_id.clear();
                    options.seek_finished("Seek confirmation timed out");
                }
                if (state != previous) { options.report(state); previous = state; }
                last_good = Clock::now();
                // Transfer completion is deliberately absent from this condition.
                // A lost replacement acknowledgement can make the old session appear
                // preempted. Keep both listeners until its deduplicated retry resolves.
                if (terminal(state) && replacement.is_null()) return (state == "completed" || state == "stopped") && !lost ? 0 : 1;
                if (Clock::now() >= heartbeat && !stopping && !terminal(state)) {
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
