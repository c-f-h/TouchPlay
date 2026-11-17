#include "window.hpp"
#include "resource.h"
#include <commctrl.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <stdexcept>
#include <utility>

namespace tp {
using Microsoft::WRL::ComPtr;
static constexpr int jump_back_id = 105, jump_forward_id = 106;
static constexpr uint64_t jump_ms = 10000;
static std::wstring time_text(uint64_t ms) {
    auto seconds = ms / 1000;
    auto tail = seconds % 60;
    return std::to_wstring(seconds / 60) + L":" + (tail < 10 ? L"0" : L"") + std::to_wstring(tail);
}
struct PlayerWindow::Impl {
    std::mutex mutex;
    std::condition_variable input;
    std::atomic<bool> closing{false};
    std::wstring title = L"Opening file…", artist, album, state = L"Connecting…", notice, volume_notice;
    std::string command;
    std::vector<char> cover;
    uint64_t position = 0, duration = 0, cover_revision = 0, shown_cover = 0;
    std::optional<uint64_t> seek_target;
    std::optional<uint64_t> preview;
    std::chrono::steady_clock::time_point submit_after{};
    bool seekable = false, seeking = false, dragging = false;
    bool paused = false, controllable = false, done = false, wake_pending = false;
    int result = 1;
    HWND window = nullptr, heading = nullptr, artist_label = nullptr, album_label = nullptr,
         state_label = nullptr, time_label = nullptr, progress = nullptr, timeline = nullptr, pause = nullptr,
         stop = nullptr, volume_down = nullptr, volume_up = nullptr, jump_back = nullptr,
         jump_forward = nullptr, note = nullptr, artwork = nullptr;
    HFONT font = nullptr, title_font = nullptr;
    HBITMAP bitmap = nullptr;
    UINT dpi = 96;
    int scale(int n) const { return MulDiv(n, dpi, 96); }
    void wake_worker() {
        wake_pending = true;
        input.notify_one();
    }
    bool can_seek() const {
        return seekable && controllable && !seeking && !closing && !done && command.empty();
    }
    void submit_seek(uint64_t target) {
        preview = seek_target = target;
        seeking = true;
        wake_worker();
    }
    static LRESULT CALLBACK proc(HWND hwnd, UINT msg, WPARAM w, LPARAM l) {
        auto self = reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            self = static_cast<Impl*>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);
            self->window = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (!self) return DefWindowProcW(hwnd, msg, w, l);
        if (msg == WM_CLOSE || (msg == WM_COMMAND && LOWORD(w) == 102)) {
            std::lock_guard lock(self->mutex);
            if (self->done) DestroyWindow(hwnd);
            else { self->closing = true; self->command.clear(); self->wake_worker(); }
            return 0;
        }
        if (msg == WM_COMMAND && (LOWORD(w) == 101 || LOWORD(w) == 103 || LOWORD(w) == 104)) {
            std::lock_guard lock(self->mutex);
            if (self->controllable && !self->closing && !self->done && self->command.empty() &&
                !(LOWORD(w) == 101 && self->seeking)) {
                switch (LOWORD(w)) {
                    case 101: self->command = self->paused ? "play" : "pause"; break;
                    case 103: self->command = "volume_down"; break;
                    case 104: self->command = "volume_up"; break;
                }
                self->wake_worker();
            }
            return 0;
        }
        if (msg == WM_COMMAND && (LOWORD(w) == jump_back_id || LOWORD(w) == jump_forward_id)) {
            std::lock_guard lock(self->mutex);
            if (self->can_seek() && !self->preview) {
                auto position = std::min(self->position, self->duration - 1);
                auto target = LOWORD(w) == jump_back_id
                    ? position - std::min(position, jump_ms)
                    : std::min(position + jump_ms, self->duration - 1);
                if (target != position) self->submit_seek(target);
            }
            return 0;
        }
        if (msg == WM_HSCROLL && reinterpret_cast<HWND>(l) == self->timeline) {
            std::lock_guard lock(self->mutex);
            if (self->seekable && self->controllable && !self->seeking && !self->closing && !self->done) {
                auto value = static_cast<uint64_t>(SendMessageW(self->timeline, TBM_GETPOS, 0, 0));
                self->preview = std::min(value, self->duration - 1);
                const auto event = LOWORD(w);
                self->dragging = event == TB_THUMBTRACK;
                const bool release = event == TB_THUMBPOSITION;
                self->submit_after = std::chrono::steady_clock::now() + std::chrono::milliseconds(release ? 0 : 250);
            }
            return 0;
        }
        if (msg == WM_TIMER) { self->refresh(); return 0; }
        if (msg == WM_CTLCOLORSTATIC) {
            auto dc = reinterpret_cast<HDC>(w);
            SetBkColor(dc, GetSysColor(COLOR_WINDOW)); SetTextColor(dc, GetSysColor(COLOR_WINDOWTEXT));
            return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_WINDOW));
        }
        if (msg == WM_DESTROY) { PostQuitMessage(0); return 0; }
        return DefWindowProcW(hwnd, msg, w, l);
    }
    HWND child(const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int width, int height, int id = 0) {
        auto h = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, scale(x), scale(y), scale(width), scale(height), window,
                               reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
        if (!h) throw std::runtime_error("Cannot create playback window control");
        SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
        return h;
    }
    void decode_cover() {
        // Only bounded, already-prepared PNGs from open_media reach this path.
        HBITMAP next = nullptr;
        ComPtr<IWICImagingFactory> factory;
        ComPtr<IWICStream> stream;
        ComPtr<IWICBitmapDecoder> decoder;
        ComPtr<IWICBitmapFrameDecode> frame;
        ComPtr<IWICBitmapScaler> scaler;
        ComPtr<IWICFormatConverter> pixels;
        UINT width = 0, height = 0;
        if (!cover.empty() && cover.size() <= 512 * 1024 &&
            SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) &&
            SUCCEEDED(factory->CreateStream(&stream)) &&
            SUCCEEDED(stream->InitializeFromMemory(reinterpret_cast<BYTE*>(cover.data()), static_cast<DWORD>(cover.size()))) &&
            SUCCEEDED(factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad, &decoder)) &&
            SUCCEEDED(decoder->GetFrame(0, &frame)) && SUCCEEDED(frame->GetSize(&width, &height)) && width && height && width <= 320 && height <= 320 &&
            SUCCEEDED(factory->CreateBitmapScaler(&scaler))) {
            double ratio = static_cast<double>(scale(168)) / std::max(width, height);
            width = std::max(1u, static_cast<UINT>(width * ratio)); height = std::max(1u, static_cast<UINT>(height * ratio));
            if (SUCCEEDED(scaler->Initialize(frame.Get(), width, height, WICBitmapInterpolationModeFant)) &&
                SUCCEEDED(factory->CreateFormatConverter(&pixels)) &&
                SUCCEEDED(pixels->Initialize(scaler.Get(), GUID_WICPixelFormat32bppBGR, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom))) {
                BITMAPINFO info{}; info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                info.bmiHeader.biWidth = width; info.bmiHeader.biHeight = -static_cast<LONG>(height);
                info.bmiHeader.biPlanes = 1; info.bmiHeader.biBitCount = 32; info.bmiHeader.biCompression = BI_RGB;
                void* bits = nullptr;
                next = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
                if (next && FAILED(pixels->CopyPixels(nullptr, width * 4, width * height * 4, static_cast<BYTE*>(bits)))) { DeleteObject(next); next = nullptr; }
            }
        }
        SendMessageW(artwork, STM_SETIMAGE, IMAGE_BITMAP, reinterpret_cast<LPARAM>(next));
        if (bitmap) DeleteObject(bitmap);
        bitmap = next;
    }
    void refresh() {
        std::lock_guard lock(mutex);
        if (cover_revision != shown_cover) { decode_cover(); shown_cover = cover_revision; }
        SetWindowTextW(heading, title.c_str()); SetWindowTextW(artist_label, artist.c_str()); SetWindowTextW(album_label, album.c_str());
        if (preview && !dragging && can_seek() &&
            std::chrono::steady_clock::now() >= submit_after) {
            submit_seek(*preview);
        }
        SetWindowTextW(state_label, closing && !done ? L"Stopping… Waiting for the Touch" : seeking && !done ? L"Seeking…" : state.c_str());
        auto times = time_text(preview.value_or(position)) + L" / " + (duration ? time_text(duration) : L"duration unknown");
        SetWindowTextW(time_label, times.c_str());
        SendMessageW(progress, PBM_SETPOS, duration ? static_cast<WPARAM>(std::min(1.0, static_cast<double>(position) / duration) * 1000) : 0, 0);
        ShowWindow(progress, seekable ? SW_HIDE : SW_SHOWNA);
        ShowWindow(timeline, seekable ? SW_SHOWNA : SW_HIDE);
        if (seekable && (!preview || seeking)) {
            SendMessageW(timeline, TBM_SETRANGEMAX, FALSE, static_cast<LPARAM>(duration - 1));
            SendMessageW(timeline, TBM_SETPOS, TRUE, static_cast<LPARAM>(std::min(preview.value_or(position), duration - 1)));
        }
        SetWindowTextW(pause, paused ? L"Resume" : L"Pause");
        bool controls_enabled = controllable && !closing && !done && command.empty();
        EnableWindow(timeline, can_seek());
        const bool jump_enabled = can_seek() && !preview;
        EnableWindow(jump_back, jump_enabled && position > 0);
        EnableWindow(jump_forward, jump_enabled && position < duration - 1);
        EnableWindow(pause, controls_enabled && !seeking);
        EnableWindow(volume_down, controls_enabled);
        EnableWindow(volume_up, controls_enabled);
        EnableWindow(stop, !closing || done);
        SetWindowTextW(stop, done ? L"Close" : L"Stop");
        auto details = notice;
        if (!done && !volume_notice.empty()) {
            if (!details.empty()) details += L"\r\n";
            details += volume_notice;
        }
        SetWindowTextW(note, details.c_str());
        if (done && (result == 0 || closing)) DestroyWindow(window);
    }
    ~Impl() {
        if (window && IsWindow(window)) DestroyWindow(window);
        if (bitmap) DeleteObject(bitmap);
        if (font) DeleteObject(font);
        if (title_font) DeleteObject(title_font);
    }
};
PlayerWindow::PlayerWindow(const std::string& device) : impl_(std::make_unique<Impl>()) {
    auto& p = *impl_;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_SYSTEM_AWARE);
    p.dpi = GetDpiForSystem();
    INITCOMMONCONTROLSEX controls{sizeof controls, ICC_PROGRESS_CLASS | ICC_BAR_CLASSES}; InitCommonControlsEx(&controls);
    WNDCLASSEXW cls{};
    cls.cbSize = sizeof cls;
    cls.lpfnWndProc = Impl::proc;
    cls.hInstance = GetModuleHandleW(nullptr);
    cls.lpszClassName = L"TouchPlay.Player"; cls.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    cls.hIcon = LoadIconW(cls.hInstance, MAKEINTRESOURCEW(IDI_TOUCHPLAY));
    cls.hIconSm = static_cast<HICON>(LoadImageW(cls.hInstance, MAKEINTRESOURCEW(IDI_TOUCHPLAY),
        IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED));
    cls.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    if (!RegisterClassExW(&cls) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) throw std::runtime_error("Cannot register playback window");
    RECT bounds{0, 0, p.scale(580), p.scale(392)};
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRectExForDpi(&bounds, style, FALSE, 0, p.dpi);
    p.window = CreateWindowExW(0, cls.lpszClassName, wide("TouchPlay — " + device).c_str(), style,
        CW_USEDEFAULT, CW_USEDEFAULT, bounds.right - bounds.left, bounds.bottom - bounds.top, nullptr, nullptr, cls.hInstance, &p);
    if (!p.window) throw std::runtime_error("Cannot create playback window");
    p.font = CreateFontW(-p.scale(16), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    p.title_font = CreateFontW(-p.scale(23), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    p.artwork = p.child(L"STATIC", L"", SS_BITMAP | SS_CENTERIMAGE | SS_REALSIZECONTROL, 24, 24, 168, 168);
    p.heading = p.child(L"STATIC", L"Opening file…", SS_LEFT | SS_ENDELLIPSIS | SS_NOPREFIX, 216, 24, 340, 58);
    SendMessageW(p.heading, WM_SETFONT, reinterpret_cast<WPARAM>(p.title_font), TRUE);
    p.artist_label = p.child(L"STATIC", L"", SS_LEFT | SS_ENDELLIPSIS | SS_NOPREFIX, 216, 90, 340, 25);
    p.album_label = p.child(L"STATIC", L"", SS_LEFT | SS_ENDELLIPSIS | SS_NOPREFIX, 216, 120, 340, 25);
    p.state_label = p.child(L"STATIC", L"Connecting…", SS_LEFT | SS_NOPREFIX, 216, 158, 340, 45);
    p.progress = p.child(PROGRESS_CLASSW, L"", 0, 24, 210, 532, 8);
    SendMessageW(p.progress, PBM_SETRANGE32, 0, 1000);
    p.timeline = p.child(TRACKBAR_CLASSW, L"Playback position", WS_TABSTOP | TBS_NOTICKS, 20, 203, 540, 24);
    SendMessageW(p.timeline, TBM_SETLINESIZE, 0, 1000);
    SendMessageW(p.timeline, TBM_SETPAGESIZE, 0, 10000);
    ShowWindow(p.timeline, SW_HIDE);
    p.time_label = p.child(L"STATIC", L"0:00 / duration unknown", SS_LEFT, 24, 228, 300, 24);
    p.pause = p.child(L"BUTTON", L"Pause", WS_TABSTOP | BS_PUSHBUTTON, 352, 228, 96, 32, 101);
    p.stop = p.child(L"BUTTON", L"Stop", WS_TABSTOP | BS_PUSHBUTTON, 460, 228, 96, 32, 102);
    p.jump_back = p.child(L"BUTTON", L"−10 s", WS_TABSTOP | WS_DISABLED | BS_PUSHBUTTON, 24, 274, 96, 32, jump_back_id);
    p.jump_forward = p.child(L"BUTTON", L"+10 s", WS_TABSTOP | WS_DISABLED | BS_PUSHBUTTON, 132, 274, 96, 32, jump_forward_id);
    p.volume_down = p.child(L"BUTTON", L"Volume −", WS_TABSTOP | BS_PUSHBUTTON, 352, 274, 96, 32, 103);
    p.volume_up = p.child(L"BUTTON", L"Volume +", WS_TABSTOP | BS_PUSHBUTTON, 460, 274, 96, 32, 104);
    p.note = p.child(L"STATIC", L"", SS_LEFT | SS_NOPREFIX, 24, 330, 532, 52);
    EnableWindow(p.pause, FALSE);
    EnableWindow(p.volume_down, FALSE);
    EnableWindow(p.volume_up, FALSE);
    if (!SetTimer(p.window, 1, 100, nullptr)) throw std::runtime_error("Cannot start playback window updates");
}
PlayerWindow::~PlayerWindow() = default;
void PlayerWindow::media(const Media& m) {
    std::lock_guard lock(impl_->mutex);
    impl_->title = wide(m.title); impl_->artist = wide(m.artist); impl_->album = wide(m.album);
    impl_->cover = m.cover; ++impl_->cover_revision;
    impl_->duration = m.duration_ms; impl_->position = 0; impl_->state = L"Connecting…";
    impl_->paused = impl_->controllable = false; impl_->command.clear(); impl_->notice.clear();
    impl_->seekable = impl_->seeking = impl_->dragging = false;
    impl_->seek_target.reset();
    impl_->preview.reset();
    impl_->volume_notice.clear();
}
void PlayerWindow::status(const Json& s) {
    std::lock_guard lock(impl_->mutex);
    auto state = s.at("state").get<std::string>();
    impl_->paused = state == "paused"; impl_->controllable = state == "playing" || state == "paused";
    impl_->position = s.value("position_ms", uint64_t(0));
    impl_->state = wide(state);
    auto reason = s.value("terminal_reason", std::string());
    if (reason == "transfer_interrupted") impl_->notice = L"Audio transfer interrupted";
    else if (!reason.empty()) impl_->state += L" — " + wide(reason);
}
void PlayerWindow::report(const std::string& text) { std::lock_guard lock(impl_->mutex); impl_->notice = wide(text); }
void PlayerWindow::volume_report(const std::string& text) { std::lock_guard lock(impl_->mutex); impl_->volume_notice = wide(text); }
void PlayerWindow::seek_enabled(bool enabled) { std::lock_guard lock(impl_->mutex); impl_->seekable = enabled && impl_->duration != 0; }
void PlayerWindow::seek_finished(const std::string& error) {
    std::lock_guard lock(impl_->mutex);
    impl_->preview.reset();
    impl_->seeking = false;
    impl_->notice = wide(error);
}
std::optional<uint64_t> PlayerWindow::seek_action() {
    std::lock_guard lock(impl_->mutex);
    return std::exchange(impl_->seek_target, std::nullopt);
}
bool PlayerWindow::cancelled() const { return impl_->closing; }
std::string PlayerWindow::action() { std::lock_guard lock(impl_->mutex); return std::exchange(impl_->command, {}); }
void PlayerWindow::wait(unsigned ms) {
    std::unique_lock lock(impl_->mutex);
    impl_->input.wait_for(lock, std::chrono::milliseconds(ms), [&] { return impl_->wake_pending; });
    impl_->wake_pending = false;
}
int PlayerWindow::run(const std::function<int()>& worker) {
    ShowWindow(impl_->window, SW_SHOWNORMAL);
    std::thread session([&] {
        int result = 1;
        try { result = worker(); }
        catch (const std::exception& e) { report(e.what()); }
        std::lock_guard lock(impl_->mutex);
        impl_->result = result; impl_->done = true;
        if (result) {
            if (impl_->notice.empty()) impl_->notice = impl_->state;
            impl_->state = L"Playback ended — see details below";
        }
    });
    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(impl_->window, &message)) { TranslateMessage(&message); DispatchMessageW(&message); }
    }
    impl_->closing = true;
    session.join();
    return impl_->result;
}
}
