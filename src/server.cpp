#include "touchplay.hpp"
#include "httplib.h"
#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <string_view>

namespace tp {
static constexpr std::string_view seek_query = "?seek_ms=";

static std::optional<uint64_t> seek_target(const httplib::Request& req) {
    auto suffix = std::string_view(req.target).substr(req.path.size());
    if (!suffix.starts_with(seek_query)) return {};
    suffix.remove_prefix(seek_query.size());
    if (suffix.empty() || (suffix.size() > 1 && suffix.front() == '0')) return {};
    uint64_t target = 0;
    const auto end = suffix.data() + suffix.size();
    const auto result = std::from_chars(suffix.data(), end, target);
    if (result.ec != std::errc{} || result.ptr != end) return {};
    return target;
}

struct Winsock {
    Winsock() { WSADATA data{}; if (WSAStartup(MAKEWORD(2, 2), &data)) throw std::runtime_error("Winsock initialization failed"); }
    ~Winsock() { WSACleanup(); }
};
static void sockets() { static Winsock init; }
void validate_device(const std::string& device, bool allow_loopback) {
    sockets(); IN_ADDR address{};
    if (InetPtonA(AF_INET, device.c_str(), &address) != 1) throw std::runtime_error("Device must be a literal IPv4 address");
    auto ip = ntohl(address.S_un.S_addr);
    if (!ip || (ip >> 24) >= 224 || (ip >> 24) == 0 || (!allow_loopback && (ip >> 24) == 127))
        throw std::runtime_error("Device address is not a direct LAN address");
}
std::string local_address(const std::string& device) {
    validate_device(device);
    SOCKET socket = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (socket == INVALID_SOCKET) throw std::runtime_error("Cannot create routing probe");
    sockaddr_in remote{}; remote.sin_family = AF_INET; remote.sin_port = htons(80); InetPtonA(AF_INET, device.c_str(), &remote.sin_addr);
    sockaddr_in local{}; int length = sizeof local;
    int result = connect(socket, reinterpret_cast<sockaddr*>(&remote), sizeof remote);
    if (!result) result = getsockname(socket, reinterpret_cast<sockaddr*>(&local), &length);
    closesocket(socket);
    char text[INET_ADDRSTRLEN]{};
    if (result || !InetNtopA(AF_INET, &local.sin_addr, text, sizeof text)) throw std::runtime_error("Cannot determine interface to Touch");
    return text;
}
class CancellableStream : public httplib::Stream {
    using Clock = std::chrono::steady_clock;
    httplib::detail::SocketStream reader_;
    SOCKET socket_;
    const std::atomic<bool>& stopping_;
    const std::atomic<bool>& cancelled_;
    std::chrono::seconds timeout_;

    bool wait_writable(Clock::time_point deadline) const {
        // Winsock shutdown does not wake a thread blocked in select for writing.
        while (!stopping_ && !cancelled_ && Clock::now() < deadline) {
            auto ready = httplib::detail::select_write(socket_, 0, 100000);
            if (ready != 0) return ready > 0;
        }
        WSASetLastError(stopping_ || cancelled_ ? WSAEINTR : WSAETIMEDOUT);
        return false;
    }
public:
    CancellableStream(SOCKET socket, time_t read_seconds, time_t read_microseconds,
                      time_t write_seconds, const std::atomic<bool>& stopping, const std::atomic<bool>& cancelled)
        : reader_(socket, read_seconds, read_microseconds, 0, 0),
          socket_(socket), stopping_(stopping), cancelled_(cancelled), timeout_(write_seconds) {}

    bool is_readable() const override { return reader_.is_readable(); }
    ssize_t read(char* data, size_t size) override { return reader_.read(data, size); }
    void get_remote_ip_and_port(std::string& ip, int& port) const override { reader_.get_remote_ip_and_port(ip, port); }
    void get_local_ip_and_port(std::string& ip, int& port) const override { reader_.get_local_ip_and_port(ip, port); }
    SOCKET socket() const override { return socket_; }
    bool is_writable() const override { return wait_writable(Clock::now() + timeout_); }

    ssize_t write(const char* data, size_t size) override {
        auto deadline = Clock::now() + timeout_;
        while (wait_writable(deadline)) {
            auto written = httplib::detail::send_socket(socket_, data, size, CPPHTTPLIB_SEND_FLAGS);
            if (written > 0) return written;
            if (written == 0 || WSAGetLastError() != WSAEWOULDBLOCK) break;
        }
        return -1;
    }
};

class CancellableServer : public httplib::Server {
    std::atomic<bool> stopping_{false};
    // Each HTTP worker processes a single connection at a time.
    inline static thread_local std::weak_ptr<std::atomic<bool>> connection_cancel_;
    bool process_and_close_socket(SOCKET socket) override {
        if (stopping_) { closesocket(socket); return false; }
        std::string remote, local;
        int remote_port = 0, local_port = 0;
        httplib::detail::get_remote_ip_and_port(socket, remote, remote_port);
        httplib::detail::get_local_ip_and_port(socket, local, local_port);
        auto cancelled = std::make_shared<std::atomic<bool>>(false);
        connection_cancel_ = cancelled;
        u_long nonblocking = 1;
        auto result = ioctlsocket(socket, FIONBIO, &nonblocking) == 0 &&
            httplib::detail::process_server_socket_core(svr_sock_, socket, keep_alive_max_count_, keep_alive_timeout_sec_,
                [&](bool close, bool& closed) {
                    CancellableStream stream(socket, read_timeout_sec_, read_timeout_usec_, write_timeout_sec_, stopping_, *cancelled);
                    return process_request(stream, remote, remote_port, local, local_port, close, closed, nullptr);
                });
        shutdown(socket, SD_BOTH);
        closesocket(socket);
        return result;
    }
public:
    std::shared_ptr<std::atomic<bool>> connection_cancel() const { return connection_cancel_.lock(); }
    bool stopping() const { return stopping_; }
    void cancel() {
        stopping_ = true;
        stop();
    }
};

// Retain the latest unexpected transfer failure for Explorer launches too.
static void log_transfer_failure(size_t offset, uint64_t size, const char* reason, int socket_error = 0) noexcept {
    try {
        wchar_t local_app_data[MAX_PATH];
        auto length = GetEnvironmentVariableW(L"LOCALAPPDATA", local_app_data, MAX_PATH);
        if (!length || length >= MAX_PATH) return;
        auto directory = std::filesystem::path(local_app_data) / L"TouchPlay";
        std::filesystem::create_directories(directory);
        std::ofstream log(directory / L"last-transfer-error.log");
        SYSTEMTIME time{};
        GetLocalTime(&time);
        log << time.wYear << '-' << time.wMonth << '-' << time.wDay << ' '
            << time.wHour << ':' << time.wMinute << ':' << time.wSecond << ' '
            << reason << " at file offset " << offset << " of " << size;
        if (socket_error) log << " (Winsock " << socket_error << ')';
        log << '\n';
    } catch (...) { /* Diagnostics must never affect the transfer. */ }
}

struct FileServer::Impl {
    CancellableServer server;
    Media media;
    std::thread worker;
    std::string origin, prefix, peer;
    int port = 0;
    std::mutex audio_mutex;
    std::shared_ptr<std::atomic<bool>> audio_cancel;
    Impl(Media value, const std::string& local, const std::string& target) : media(std::move(value)), peer(target) {
        sockets();
        prefix = "/s/" + random_id();
        server.new_task_queue = [] { return new httplib::ThreadPool(4, 8); };
        server.set_socket_options([](SOCKET s) {
            int exclusive = 1;
            if (setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof exclusive))
                throw std::runtime_error("Cannot make listener exclusive");
        });
        server.set_read_timeout(3, 0);
        server.set_write_timeout(60, 0);
        server.set_keep_alive_max_count(1); server.set_keep_alive_timeout(1);
        server.set_payload_max_length(0);
        server.set_error_handler([this](const httplib::Request& req, httplib::Response& res) {
            if (res.status == 416 && req.remote_addr == peer) {
                res.set_header("Content-Range", "bytes */" + std::to_string(req.path.ends_with("cover.png") ? media.cover.size() : media.file->size));
            }
        });
        server.set_pre_routing_handler([this](const httplib::Request& req, httplib::Response& res) {
            res.set_header("Cache-Control", "no-store");
            res.set_header("Connection", "close");
            if (req.remote_addr != peer) { res.status = 403; return httplib::Server::HandlerResponse::Handled; }
            if (req.method != "GET" && req.method != "HEAD") { res.status = 405; return httplib::Server::HandlerResponse::Handled; }
            const bool audio = req.path == prefix + "/audio." + media.format;
            const bool original = req.target == req.path;
            const bool seek = audio && req.target.starts_with(req.path) && seek_target(req).has_value();
            if ((!audio && req.path != prefix + "/cover.png") || (!original && !seek)) {
                res.status = 404; return httplib::Server::HandlerResponse::Handled;
            }
            if (seek && req.has_header("Range")) {
                res.status = 400; return httplib::Server::HandlerResponse::Handled;
            }
            if (req.get_header_value_count("Range") > 1 || req.get_header_value("Range").find(',') != std::string::npos) {
                res.status = 416; res.set_header("Content-Range", "bytes */" + std::to_string(req.path.ends_with("cover.png") ? media.cover.size() : media.file->size));
                return httplib::Server::HandlerResponse::Handled;
            }
            return httplib::Server::HandlerResponse::Unhandled;
        });
        server.Get(prefix + "/audio\\." + media.format, [this](const httplib::Request& req, httplib::Response& res) {
            uint64_t start_offset = 0;
            auto target = seek_target(req);
            if (target) {
                if (!media.seek_points || media.seek_points->empty() || *target >= media.duration_ms) { res.status = 400; return; }
                uint64_t start_ms = 0;
                if (*target > 0) {
                    // Leave audio for startup even at the end of the track.
                    // MP3 also needs earlier frames for its bit reservoir.
                    const uint64_t preroll_ms = media.format == "mp3" ? 125 : 100;
                    const auto before = *target > preroll_ms ? *target - preroll_ms : 0;
                    const auto& points = *media.seek_points;
                    auto after = std::upper_bound(points.begin(), points.end(), before,
                        [](uint64_t time, const Media::SeekPoint& point) { return time < point.time_ms; });
                    const auto& point = *std::prev(after);
                    start_offset = point.offset;
                    start_ms = point.time_ms;
                }
                res.set_header("X-TouchPlay-Start-Ms", std::to_string(start_ms));
            } else {
                res.set_header("Accept-Ranges", "bytes");
            }
            std::shared_ptr<std::atomic<bool>> cancel;
            if (req.method != "HEAD") {
                cancel = server.connection_cancel();
                std::lock_guard lock(audio_mutex);
                if (audio_cancel) {
                    if (!target) { res.status = 429; return; }
                    *audio_cancel = true;
                }
                audio_cancel = cancel;
            }
            struct Transfer { size_t offset = 0; bool file_error = false; };
            auto transfer = std::make_shared<Transfer>();
            const auto header_size = target && *target > 0 ? media.seek_header.size() : 0;
            res.set_content_provider(static_cast<size_t>(media.file->size - start_offset) + header_size,
                media.format == "mp3" ? "audio/mpeg" : "audio/flac",
                [this, transfer, start_offset, header_size](size_t offset, size_t length, httplib::DataSink& sink) {
                    if (offset < header_size)
                        return sink.write(media.seek_header.data() + offset, std::min(length, header_size - offset));
                    transfer->offset = static_cast<size_t>(start_offset + offset - header_size);
                    std::array<char, 65536> bytes{};
                    size_t got = 0;
                    try { got = media.file->read(transfer->offset, bytes.data(), std::min(length, bytes.size())); }
                    catch (...) { /* Report a failed file read below. */ }
                    transfer->file_error = !got;
                    if (!got || !sink.write(bytes.data(), got)) return false;
                    transfer->offset += got;
                    return true;
                }, [this, cancel, transfer](bool success) {
                    if (!cancel) return;
                    {
                        std::lock_guard lock(audio_mutex);
                        if (audio_cancel == cancel) audio_cancel.reset();
                    }
                    if (!success && !server.stopping() && !*cancel) {
                        log_transfer_failure(transfer->offset, media.file->size,
                            transfer->file_error ? "Audio file read failed" : "Audio socket write failed",
                            transfer->file_error ? 0 : WSAGetLastError());
                    }
                });
        });
        server.Get(prefix + "/cover\\.png", [this](const httplib::Request&, httplib::Response& res) {
            res.set_header("Accept-Ranges", "bytes");
            res.set_content(std::string(media.cover.begin(), media.cover.end()), "image/png");
        });
        port = server.bind_to_any_port(local);
        if (port < 1024) { server.stop(); throw std::runtime_error("Cannot bind exclusive high-port listener"); }
        origin = "http://" + local + ":" + std::to_string(port);
        worker = std::thread([this] { server.listen_after_bind(); });
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!server.is_running()) {
            if (std::chrono::steady_clock::now() >= deadline) {
                server.cancel(); worker.join(); throw std::runtime_error("File listener did not start");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        // The bound socket already accepts connections into its backlog before the
        // control request is sent. No play submission races listener creation.
    }
    ~Impl() { server.cancel(); if (worker.joinable()) worker.join(); }
};
FileServer::FileServer(Media m, const std::string& local, const std::string& peer) : impl_(std::make_unique<Impl>(std::move(m), local, peer)) {}
FileServer::~FileServer() = default;
std::string FileServer::audio_url() const { return impl_->origin + impl_->prefix + "/audio." + impl_->media.format; }
std::string FileServer::cover_url() const { return impl_->origin + impl_->prefix + "/cover.png"; }
int FileServer::port() const { return impl_->port; }
}
