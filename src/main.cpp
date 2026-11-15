#include "touchplay.hpp"
#include <conio.h>
#include <iostream>
#include <stdexcept>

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
        auto initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(initialized)) throw std::runtime_error("COM initialization failed");
        struct Com { ~Com() { CoUninitialize(); } } com;
        auto media = tp::open_media(path);
        tp::WinHttpTransport control(device, port);
        std::cerr << "On the Touch, open Standalone Base > Web Access and display a physical pairing PIN.\nPIN: ";
        std::string pin; std::getline(std::cin, pin);
        control.pair(pin); SecureZeroMemory(pin.data(), pin.size()); pin.clear();
        tp::FileServer server(media, tp::local_address(device), device);
        tp::Json track = {{"title", media.title}, {"artist", media.artist}, {"album", media.album}, {"artwork_url", server.cover_url()}};
        if (media.duration_ms) track["duration_ms"] = media.duration_ms;
        tp::Json create = {{"api_version", 1}, {"format", media.format}, {"audio_url", server.audio_url()}, {"track", track}};
        SetConsoleCtrlHandler(interrupt, TRUE);
        if (!SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED)) throw std::runtime_error("Cannot request active-session sleep prevention");
        struct Sleep { ~Sleep() { SetThreadExecutionState(ES_CONTINUOUS); SetConsoleCtrlHandler(interrupt, FALSE); } } sleep;
        std::cerr << media.title << "\nControls: P pause, R resume, S stop, Ctrl+C stop.\n";
        tp::SessionOptions options;
        options.cancelled = [] { return cancelled.load(); };
        options.report = [](const std::string& state) { std::cerr << state << '\n'; };
        options.action = [] {
            if (_kbhit()) { int key = _getwch(); if (key == 'p' || key == 'P') return std::string("pause"); if (key == 'r' || key == 'R') return std::string("play"); if (key == 's' || key == 'S') return std::string("stop"); }
            return std::string();
        };
        return tp::run_session(control, create, options);
    } catch (const std::exception& e) { std::cerr << "TouchPlay: " << e.what() << '\n'; return 1; }
}
