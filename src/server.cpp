#include "touchplay.hpp"
#include "httplib.h"
#include <array>
#include <stdexcept>
#include <chrono>
#include <chrono>

namespace tp {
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
struct FileServer::Impl {
    httplib::Server server;
    Media media;
    std::thread worker;
    std::string origin, prefix, peer;
    int port = 0;
    std::atomic<bool> audio_busy{false};
    Impl(Media value, const std::string& local, const std::string& target) : media(std::move(value)), peer(target) {
        sockets();
        prefix = "/s/" + random_id();
        server.new_task_queue = [] { return new httplib::ThreadPool(4, 8); };
        server.set_socket_options([](SOCKET s) {
            int exclusive = 1;
            if (setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof exclusive))
                throw std::runtime_error("Cannot make listener exclusive");
        });
        server.set_read_timeout(3, 0); server.set_write_timeout(3, 0);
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
            if (req.target != req.path || (req.path != prefix + "/audio." + media.format && req.path != prefix + "/cover.png")) {
                res.status = 404; return httplib::Server::HandlerResponse::Handled;
            }
            if (req.get_header_value_count("Range") > 1 || req.get_header_value("Range").find(',') != std::string::npos) {
                res.status = 416; res.set_header("Content-Range", "bytes */" + std::to_string(req.path.ends_with("cover.png") ? media.cover.size() : media.file->size));
                return httplib::Server::HandlerResponse::Handled;
            }
            return httplib::Server::HandlerResponse::Unhandled;
        });
        server.Get(prefix + "/audio\\." + media.format, [this](const httplib::Request& req, httplib::Response& res) {
            res.set_header("Accept-Ranges", "bytes");
            bool owns = req.method != "HEAD";
            if (owns && audio_busy.exchange(true)) { res.status = 429; return; }
            res.set_content_provider(static_cast<size_t>(media.file->size), media.format == "mp3" ? "audio/mpeg" : "audio/flac",
                [this](size_t offset, size_t length, httplib::DataSink& sink) {
                    try {
                        std::array<char, 65536> bytes{};
                        auto got = media.file->read(offset, bytes.data(), std::min(length, bytes.size()));
                        return got && sink.write(bytes.data(), got);
                    } catch (...) { return false; }
                }, [this, owns](bool) { if (owns) audio_busy = false; });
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
                server.stop(); worker.join(); throw std::runtime_error("File listener did not start");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        // The bound socket already accepts connections into its backlog before the
        // control request is sent. No play submission races listener creation.
    }
    ~Impl() { server.stop(); if (worker.joinable()) worker.join(); }
};
FileServer::FileServer(Media m, const std::string& local, const std::string& peer) : impl_(std::make_unique<Impl>(std::move(m), local, peer)) {}
FileServer::~FileServer() = default;
std::string FileServer::audio_url() const { return impl_->origin + impl_->prefix + "/audio." + impl_->media.format; }
std::string FileServer::cover_url() const { return impl_->origin + impl_->prefix + "/cover.png"; }
int FileServer::port() const { return impl_->port; }
}
