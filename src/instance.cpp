#include "touchplay.hpp"
#include <sddl.h>
#include <deque>
#include <stdexcept>
#include <chrono>

namespace tp {
namespace {
struct Handle {
    HANDLE h = INVALID_HANDLE_VALUE;
    explicit Handle(HANDLE value) : h(value) {}
    ~Handle() { if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h); }
};
// All pipe operations are cancellable and bounded, including a silent client.
bool finish(HANDLE pipe, OVERLAPPED& ov, BOOL started, HANDLE stop, DWORD& bytes) {
    if (started) return true;
    if (GetLastError() != ERROR_IO_PENDING) return false;
    HANDLE events[] = {ov.hEvent, stop};
    auto result = WaitForMultipleObjects(stop ? 2 : 1, events, FALSE, 3000);
    if (result != WAIT_OBJECT_0) {
        CancelIoEx(pipe, &ov);
        GetOverlappedResult(pipe, &ov, &bytes, TRUE);
        return false;
    }
    return GetOverlappedResult(pipe, &ov, &bytes, FALSE) != FALSE;
}
bool transfer(HANDLE pipe, void* data, DWORD size, bool write, HANDLE stop, DWORD& bytes) {
    Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!event.h) return false;
    OVERLAPPED ov{}; ov.hEvent = event.h;
    auto started = write ? WriteFile(pipe, data, size, &bytes, &ov) : ReadFile(pipe, data, size, &bytes, &ov);
    return finish(pipe, ov, started, stop, bytes);
}
}
struct Instance::Impl {
    Handle mutex{INVALID_HANDLE_VALUE}, stopping{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    std::wstring pipe_name;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    std::thread worker;
    std::mutex lock;
    std::deque<std::wstring> files;
    bool owner = false;
    explicit Impl(const std::string& device, unsigned short port) {
        if (!stopping.h) throw std::runtime_error("Cannot create instance shutdown event");
        Handle token(nullptr);
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token.h)) throw std::runtime_error("Cannot identify Windows user");
        DWORD size = 0; GetTokenInformation(token.h, TokenUser, nullptr, 0, &size);
        std::vector<char> info(size);
        if (!GetTokenInformation(token.h, TokenUser, info.data(), size, &size)) throw std::runtime_error("Cannot read Windows user");
        LPWSTR sid = nullptr;
        if (!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(info.data())->User.Sid, &sid)) throw std::runtime_error("Cannot encode Windows user");
        std::wstring user(sid); LocalFree(sid);
        // Protected DACL: only this user, no inherited entries or remote clients.
        auto sddl = L"D:P(A;;GA;;;" + user + L")";
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &descriptor, nullptr)) throw std::runtime_error("Cannot secure instance pipe");
        try {
            auto key = L"TouchPlay-" + user + L"-" + wide(device) + L"-" + std::to_wstring(port);
            SECURITY_ATTRIBUTES sa{sizeof(sa), descriptor, FALSE};
            // Global makes the same user's desktop sessions share one device owner.
            mutex.h = CreateMutexW(&sa, FALSE, (L"Global\\" + key).c_str());
            auto error = GetLastError();
            if (!mutex.h) throw std::runtime_error("Cannot create TouchPlay instance mutex");
            owner = error != ERROR_ALREADY_EXISTS;
            pipe_name = L"\\\\.\\pipe\\" + key;
            if (owner) {
                // Create before launching the worker, so forwarding cannot race startup.
                HANDLE pipe = make_pipe();
                try { worker = std::thread([this, pipe] { serve(pipe); }); }
                catch (...) { CloseHandle(pipe); throw; }
            }
        } catch (...) { LocalFree(descriptor); descriptor = nullptr; throw; }
    }
    HANDLE make_pipe() {
        SECURITY_ATTRIBUTES sa{sizeof(sa), descriptor, FALSE};
        auto pipe = CreateNamedPipeW(pipe_name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
            PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 16, 65536, 0, &sa);
        if (pipe == INVALID_HANDLE_VALUE) throw std::runtime_error("Cannot create private TouchPlay pipe");
        return pipe;
    }
    void serve(HANDLE raw) {
        Handle pipe(raw);
        while (WaitForSingleObject(stopping.h, 0) != WAIT_OBJECT_0) {
            Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
            if (!event.h) return;
            OVERLAPPED ov{}; ov.hEvent = event.h;
            BOOL connected = ConnectNamedPipe(pipe.h, &ov);
            auto error = connected ? ERROR_SUCCESS : GetLastError();
            DWORD bytes = 0;
            if (!connected && error == ERROR_IO_PENDING) {
                HANDLE events[] = {event.h, stopping.h};
                if (WaitForMultipleObjects(2, events, FALSE, INFINITE) != WAIT_OBJECT_0) {
                    CancelIoEx(pipe.h, &ov); GetOverlappedResult(pipe.h, &ov, &bytes, TRUE); return;
                }
                connected = GetOverlappedResult(pipe.h, &ov, &bytes, FALSE);
            } else if (error == ERROR_PIPE_CONNECTED) connected = TRUE;
            if (connected) {
                std::vector<wchar_t> buffer(32768);
                DWORD reply = 0;
                if (transfer(pipe.h, buffer.data(), static_cast<DWORD>(buffer.size()*sizeof(wchar_t)), false, stopping.h, bytes) &&
                    bytes && bytes % sizeof(wchar_t) == 0) {
                    std::wstring path(buffer.data(), bytes / sizeof(wchar_t));
                    if (path.find(L'\0') == std::wstring::npos) {
                        std::lock_guard guard(lock);
                        if (files.size() < 8) { files.push_back(std::move(path)); reply = 1; }
                    }
                }
                transfer(pipe.h, &reply, sizeof reply, true, stopping.h, bytes);
                // Client reads the reply then sends an acknowledgement before disconnect.
                DWORD ack = 0; transfer(pipe.h, &ack, sizeof ack, false, stopping.h, bytes);
            }
            DisconnectNamedPipe(pipe.h);
        }
    }
    ~Impl() {
        SetEvent(stopping.h);
        if (worker.joinable()) worker.join();
        if (descriptor) LocalFree(descriptor);
    }
};
Instance::Instance(const std::string& device, unsigned short port) : impl_(std::make_unique<Impl>(device, port)) {}
Instance::~Instance() = default;
bool Instance::primary() const { return impl_->owner; }
void Instance::forward(const std::wstring& path) {
    if (path.empty() || path.size() > 32767 || path.find(L'\0') != std::wstring::npos) throw std::runtime_error("Invalid forwarded filename");
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    Handle pipe(INVALID_HANDLE_VALUE);
    while (std::chrono::steady_clock::now() < deadline) {
        pipe.h = CreateFileW(impl_->pipe_name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
        if (pipe.h != INVALID_HANDLE_VALUE) break;
        auto error = GetLastError();
        if (error != ERROR_PIPE_BUSY && error != ERROR_FILE_NOT_FOUND) break;
        WaitNamedPipeW(impl_->pipe_name.c_str(), 100);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (pipe.h == INVALID_HANDLE_VALUE) throw std::runtime_error("Running TouchPlay is unavailable; launch again after it exits");
    DWORD mode = PIPE_READMODE_MESSAGE;
    if (!SetNamedPipeHandleState(pipe.h, &mode, nullptr, nullptr)) throw std::runtime_error("Cannot configure instance pipe");
    DWORD bytes = 0, reply = 0;
    if (!transfer(pipe.h, const_cast<wchar_t*>(path.data()), static_cast<DWORD>(path.size()*sizeof(wchar_t)), true, nullptr, bytes) ||
        !transfer(pipe.h, &reply, sizeof reply, false, nullptr, bytes) || bytes != sizeof reply || reply != 1)
        throw std::runtime_error("Running TouchPlay did not queue the file");
    DWORD ack = 1; transfer(pipe.h, &ack, sizeof ack, true, nullptr, bytes);
}
std::wstring Instance::take() {
    std::lock_guard guard(impl_->lock);
    if (impl_->files.empty()) return {};
    auto path = std::move(impl_->files.front()); impl_->files.pop_front(); return path;
}
}
