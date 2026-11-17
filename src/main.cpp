#include "touchplay.hpp"
#include <conio.h>
#include <iostream>
#include <stdexcept>
#include <filesystem>

static std::atomic<bool> cancelled{false};
static BOOL WINAPI interrupt(DWORD event) {
    if (event == CTRL_C_EVENT || event == CTRL_BREAK_EVENT || event == CTRL_CLOSE_EVENT) { cancelled = true; return TRUE; }
    return FALSE;
}
int wmain(int argc, wchar_t** argv) {
    try {
        std::string device; std::wstring path; unsigned short port = 80;
        for (int i = 1; i < argc; ++i) {
            std::wstring arg = argv[i];
            if (arg == L"--device" && i + 1 < argc) device = tp::utf8(argv[++i]);
            else if (arg == L"--port" && i + 1 < argc) {
                std::wstring number = argv[++i];
                if (number.empty() || number.find_first_not_of(L"0123456789") != std::wstring::npos) throw std::runtime_error("Invalid port");
                auto value = std::stoul(number); if (!value || value > 65535) throw std::runtime_error("Invalid port"); port = static_cast<unsigned short>(value);
            } else if (arg == L"--" && i + 2 == argc) { path = argv[++i]; break; }
            else throw std::runtime_error("Usage: TouchPlay.exe --device 10.0.0.2 [--port 80] -- <audio-file>");
        }
        if (device.empty() || path.empty()) throw std::runtime_error("Usage: TouchPlay.exe --device 10.0.0.2 -- <audio-file>");
        tp::validate_device(device);
        // Resolve relative filenames in the launching process, not the owner's cwd.
        path = std::filesystem::absolute(path).wstring();
        tp::Instance instance(device, port);
        if (!instance.primary()) {
            instance.forward(path);
            std::cerr << "File queued in running TouchPlay.\n";
            return 0;
        }
        auto initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(initialized)) throw std::runtime_error("COM initialization failed");
        struct Com { ~Com() { CoUninitialize(); } } com;
        tp::WinHttpTransport control(device, port);
        auto local = tp::local_address(device);
        std::unique_ptr<tp::FileServer> active, candidate;
        std::string candidate_title;
        auto prepare = [&](const std::wstring& file) {
            auto media = tp::open_media(file);
            auto server = std::make_unique<tp::FileServer>(media, local, device);
            tp::Json track = {{"title", media.title}, {"artist", media.artist}, {"album", media.album}, {"artwork_url", server->cover_url()}};
            if (media.duration_ms) track["duration_ms"] = media.duration_ms;
            tp::Json create = {{"api_version", 1}, {"format", media.format}, {"audio_url", server->audio_url()}, {"track", track}};
            candidate_title = media.title;
            candidate = std::move(server);
            return create;
        };
        auto create = prepare(path);
        active = std::move(candidate);
        SetConsoleCtrlHandler(interrupt, TRUE);
        if (!SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED)) throw std::runtime_error("Cannot request active-session sleep prevention");
        struct Sleep { ~Sleep() { SetThreadExecutionState(ES_CONTINUOUS); SetConsoleCtrlHandler(interrupt, FALSE); } } sleep;
        std::cerr << candidate_title << "\nControls: P pause, R resume, S stop, Ctrl+C stop.\n";
        tp::SessionOptions options;
        options.replacement = [&]() -> tp::Json {
            auto next = instance.take();
            if (next.empty()) return nullptr;
            try { return prepare(next); }
            catch (const std::exception& e) { std::cerr << "Replacement rejected: " << e.what() << '\n'; return nullptr; }
        };
        options.replacement_accepted = [&] {
            active = std::move(candidate);
            std::cerr << "Now playing: " << candidate_title << '\n';
        };
        options.replacement_rejected = [&](const std::string& error) { candidate.reset(); std::cerr << error << '\n'; };
        options.cancelled = [] { return cancelled.load(); };
        options.report = [](const std::string& state) { std::cerr << state << '\n'; };
        options.action = [] {
            if (_kbhit()) { int key = _getwch(); if (key == 'p' || key == 'P') return std::string("pause"); if (key == 'r' || key == 'R') return std::string("play"); if (key == 's' || key == 'S') return std::string("stop"); }
            return std::string();
        };
        return tp::run_session(control, create, options);
    } catch (const std::exception& e) { std::cerr << "TouchPlay: " << e.what() << '\n'; return 1; }
}
