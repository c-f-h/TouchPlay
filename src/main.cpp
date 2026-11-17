#include "touchplay.hpp"
#include "window.hpp"
#include <conio.h>
#include <iostream>
#include <stdexcept>
#include <filesystem>
#include <cstdio>

static std::atomic<bool> cancelled{false};
static BOOL WINAPI interrupt(DWORD event) {
    if (event == CTRL_C_EVENT || event == CTRL_BREAK_EVENT || event == CTRL_CLOSE_EVENT) { cancelled = true; return TRUE; }
    return FALSE;
}
int wmain(int argc, wchar_t** argv) {
    bool console = false;
    // Detect presentation before parsing, so command-line errors use the same UI.
    for (int i = 1; i < argc && std::wstring(argv[i]) != L"--"; ++i)
        if (std::wstring(argv[i]) == L"--console") console = true;
    if (console && !GetConsoleWindow()) {
        // Preserve redirected stdout/stderr used by scripts and process tests.
        if (AttachConsole(ATTACH_PARENT_PROCESS)) {
            FILE* stream = nullptr;
            if (GetFileType(GetStdHandle(STD_ERROR_HANDLE)) != FILE_TYPE_PIPE && GetFileType(GetStdHandle(STD_ERROR_HANDLE)) != FILE_TYPE_DISK)
                _wfreopen_s(&stream, L"CONOUT$", L"w", stderr);
            if (GetFileType(GetStdHandle(STD_OUTPUT_HANDLE)) != FILE_TYPE_PIPE && GetFileType(GetStdHandle(STD_OUTPUT_HANDLE)) != FILE_TYPE_DISK)
                _wfreopen_s(&stream, L"CONOUT$", L"w", stdout);
        }
    }
    try {
        std::string device; std::wstring path; unsigned short port = 80;
        for (int i = 1; i < argc; ++i) {
            std::wstring arg = argv[i];
            if (arg == L"--console") continue;
            if (arg == L"--device" && i + 1 < argc) device = tp::utf8(argv[++i]);
            else if (arg == L"--port" && i + 1 < argc) {
                std::wstring number = argv[++i];
                if (number.empty() || number.find_first_not_of(L"0123456789") != std::wstring::npos) throw std::runtime_error("Invalid port");
                auto value = std::stoul(number); if (!value || value > 65535) throw std::runtime_error("Invalid port"); port = static_cast<unsigned short>(value);
            } else if (arg == L"--" && i + 2 == argc) { path = argv[++i]; break; }
            else throw std::runtime_error("Usage: TouchPlay.exe [--console] --device 10.0.0.2 [--port 80] -- <audio-file>");
        }
        if (device.empty() || path.empty()) throw std::runtime_error("Usage: TouchPlay.exe --device 10.0.0.2 -- <audio-file>");
        tp::validate_device(device);
        // Resolve relative filenames in the launching process, not the owner's cwd.
        path = std::filesystem::absolute(path).wstring();
        auto instance = std::make_unique<tp::Instance>(device, port);
        if (!instance->primary()) {
            instance->forward(path);
            if (console) std::cerr << "File queued in running TouchPlay.\n";
            return 0;
        }
        auto initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(initialized)) throw std::runtime_error("COM initialization failed");
        struct Com { ~Com() { CoUninitialize(); } } com;
        std::unique_ptr<tp::PlayerWindow> window;
        if (!console) window = std::make_unique<tp::PlayerWindow>(device);
        auto playback = [&]() {
        // A retained error window must not accept launches into a finished worker.
        struct ReleaseInstance { std::unique_ptr<tp::Instance>& value; ~ReleaseInstance() { value.reset(); } } release{instance};
        auto initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(initialized)) throw std::runtime_error("Playback COM initialization failed");
        Com worker_com;
        tp::WinHttpTransport control(device, port);
        auto local = tp::local_address(device);
        std::unique_ptr<tp::FileServer> active, candidate;
        tp::Media candidate_media;
        auto report = [&](const std::string& text) {
            if (window) window->report(text);
            else std::cerr << text << '\n';
        };
        auto prepare = [&](const std::wstring& file) {
            auto media = tp::open_media(file);
            auto server = std::make_unique<tp::FileServer>(media, local, device);
            tp::Json track = {{"title", media.title}, {"artist", media.artist}, {"album", media.album}, {"artwork_url", server->cover_url()}};
            if (media.duration_ms) track["duration_ms"] = media.duration_ms;
            tp::Json create = {{"api_version", 1}, {"format", media.format}, {"audio_url", server->audio_url()}, {"track", track}};
            if (media.seek_points && media.duration_ms <= INT32_MAX) create["seekable"] = true;
            candidate_media = std::move(media);
            candidate = std::move(server);
            return create;
        };
        auto create = prepare(path);
        active = std::move(candidate);
        if (window) window->media(candidate_media);
        candidate_media.file.reset();
        if (console) SetConsoleCtrlHandler(interrupt, TRUE);
        if (!SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED)) throw std::runtime_error("Cannot request active-session sleep prevention");
        struct Sleep { ~Sleep() { SetThreadExecutionState(ES_CONTINUOUS); SetConsoleCtrlHandler(interrupt, FALSE); } } sleep;
        if (console) std::cerr << candidate_media.title << "\nControls: P pause, R resume, S stop, [/] seek 30 seconds, +/- Touch volume, Ctrl+C stop.\n";
        tp::SessionOptions options;
        options.replacement = [&]() -> tp::Json {
            auto next = instance->take();
            if (next.empty()) return nullptr;
            try { return prepare(next); }
            catch (const std::exception& e) { report(std::string("Replacement rejected: ") + e.what()); return nullptr; }
        };
        options.replacement_accepted = [&] {
            active = std::move(candidate);
            if (window) window->media(candidate_media);
            candidate_media.file.reset();
            if (console) report("Now playing: " + candidate_media.title);
        };
        options.replacement_rejected = [&](const std::string& error) { candidate.reset(); candidate_media.file.reset(); report(error); };
        options.cancelled = [&] { return cancelled.load() || (window && window->cancelled()); };
        options.report = [&](const std::string& state) { if (console || state.find("Control unavailable") == 0) report(state); };
        options.volume_report = [&](const std::string& error) {
            if (window) window->volume_report(error);
            else if (!error.empty()) report(error);
        };
        options.status = [&](const tp::Json& status) { if (window) window->status(status); };
        options.seek_action = [&]() -> std::optional<uint64_t> { return window ? window->seek_action() : std::nullopt; };
        options.seek_enabled = [&](bool enabled) { if (window) window->seek_enabled(enabled); };
        options.seek_finished = [&](const std::string& error) {
            if (window) window->seek_finished(error);
            else report(error.empty() ? "Seek confirmed" : error);
        };
        if (window) options.wait = [&](unsigned ms) { window->wait(ms); };
        options.action = [&] {
            if (window) return window->action();
            if (_kbhit()) {
                switch (_getwch()) {
                    case 'p': case 'P': return std::string("pause");
                    case 'r': case 'R': return std::string("play");
                    case 's': case 'S': return std::string("stop");
                    case '[': return std::string("seek_back");
                    case ']': return std::string("seek_forward");
                    case '-': return std::string("volume_down");
                    case '+': return std::string("volume_up");
                }
            }
            return std::string();
        };
        return tp::run_session(control, create, options);
        };
        return window ? window->run(playback) : playback();
    } catch (const std::exception& e) {
        if (console) std::cerr << "TouchPlay: " << e.what() << '\n';
        else MessageBoxW(nullptr, tp::wide(e.what()).c_str(), L"TouchPlay", MB_OK | MB_ICONERROR);
        return 1;
    }
}
