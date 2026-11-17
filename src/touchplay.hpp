#pragma once
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <objbase.h>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>
#include "json.hpp"

namespace tp {
using Json = nlohmann::json;
std::string utf8(const std::wstring&);
std::wstring wide(const std::string&);
std::string random_id();
std::string local_address(const std::string& device);
void validate_device(const std::string&, bool allow_loopback = false);

class File {
    HANDLE handle_ = INVALID_HANDLE_VALUE;
    std::mutex mutex_;
public:
    uint64_t size = 0;
    explicit File(const std::wstring& path);
    ~File();
    size_t read(uint64_t offset, char* data, size_t count);
};
struct Media {
    struct SeekPoint { uint64_t time_ms, offset; };
    std::shared_ptr<File> file;
    std::string format, title, artist, album;
    uint64_t duration_ms = 0;
    std::vector<char> cover;
    std::shared_ptr<const std::vector<SeekPoint>> seek_points;
    std::vector<char> seek_header;
};
void index_flac(Media&);
Media open_media(const std::wstring& path);
std::vector<char> prepare_cover(const std::vector<char>& encoded);

class FileServer {
    struct Impl;
    std::unique_ptr<Impl> impl_;
public:
    FileServer(Media media, const std::string& local, const std::string& peer);
    ~FileServer();
    std::string audio_url() const;
    std::string cover_url() const;
    int port() const;
};
struct Response { int status; Json body; };
class Transport {
public:
    virtual ~Transport() = default;
    virtual Response request(const std::string& method, const std::string& path, const Json& body = nullptr) = 0;
};
class WinHttpTransport : public Transport {
    struct Impl;
    std::unique_ptr<Impl> impl_;
public:
    WinHttpTransport(const std::string& device, unsigned short port);
    ~WinHttpTransport();
    Response request(const std::string&, const std::string&, const Json& = nullptr) override;
};
struct SessionOptions {
    unsigned poll_ms = 1000, heartbeat_ms = 5000, reconnect_ms = 12000;
    std::function<bool()> cancelled = [] { return false; };
    std::function<std::string()> action = [] { return std::string(); };
    std::function<std::optional<uint64_t>()> seek_action = [] { return std::nullopt; };
    std::function<void(bool)> seek_enabled = [](bool) {};
    std::function<void(const std::string&)> seek_finished = [](const std::string&) {};
    std::function<void(const std::string&)> report = [](const std::string&) {};
    std::function<void(const std::string&)> volume_report = [](const std::string&) {};
    // Confirmed, identity/revision-checked status, including unchanged paused polls.
    std::function<void(const Json&)> status = [](const Json&) {};
    std::function<void(unsigned)> wait;
    // Prepare a successor without dropping the current file/listener. Null means none.
    std::function<Json()> replacement = [] { return Json(); };
    std::function<void()> replacement_accepted = [] {};
    std::function<void(const std::string&)> replacement_rejected = [](const std::string&) {};
};
class Instance {
    struct Impl;
    std::unique_ptr<Impl> impl_;
public:
    Instance(const std::string& device, unsigned short port);
    ~Instance();
    bool primary() const;
    void forward(const std::wstring& path);
    std::wstring take();
};
// Retries retain create/command IDs. Only the accepted identity can be controlled.
int run_session(Transport&, Json create, const SessionOptions& = {});
}
