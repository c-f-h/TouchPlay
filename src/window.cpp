#include "window.hpp"
#include "resource.h"
#include <commctrl.h>
#include <dwmapi.h>
#include <gdiplus.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <stdexcept>
#include <utility>

namespace tp {
using Microsoft::WRL::ComPtr;
namespace {
constexpr int client_width = 406, client_height = 165, padding = 14, cover_size = 60;
constexpr int timeline_top = 84;
constexpr int pause_id = 101, stop_id = 102, quieter_id = 103, louder_id = 104;
constexpr int jump_back_id = 105, jump_forward_id = 106;
constexpr uint64_t jump_ms = 10000;
constexpr DWORD window_style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
constexpr wchar_t unknown_duration[] = L"Duration unknown";

std::wstring time_text(uint64_t ms) {
    const auto seconds = ms / 1000;
    const auto tail = seconds % 60;
    return std::to_wstring(seconds / 60) + L":" + (tail < 10 ? L"0" : L"") + std::to_wstring(tail);
}

struct Palette {
    COLORREF background, text, muted, surface, hover, pressed, line, accent, accent_hover, accent_pressed, on_accent, disabled;
    bool contrast = false;
};

constexpr Palette light{
    RGB(255,255,255), RGB(21,32,45), RGB(75,87,100), RGB(239,242,244), RGB(227,233,236), RGB(211,221,226),
    RGB(221,226,230), RGB(18,97,92), RGB(13,83,79), RGB(8,67,64), RGB(255,255,255), RGB(100,111,121)
};
constexpr Palette dark{
    RGB(29,31,34), RGB(244,246,248), RGB(187,198,207), RGB(49,54,59), RGB(62,70,77), RGB(73,85,93),
    RGB(78,87,94), RGB(107,221,206), RGB(141,235,220), RGB(82,198,183), RGB(14,44,41), RGB(162,173,181)
};

Gdiplus::Color color(COLORREF rgb) {
    return {GetRValue(rgb), GetGValue(rgb), GetBValue(rgb)};
}

void rounded(Gdiplus::Graphics& dc, const RECT& r, int radius, COLORREF rgb) {
    using namespace Gdiplus;
    const int left = r.left, top = r.top, right = r.right, bottom = r.bottom;
    const int diameter = std::min({2 * radius, right - left, bottom - top});
    if (diameter <= 0) return;
    GraphicsPath path;
    path.AddArc(left, top, diameter, diameter, 180, 90);
    path.AddArc(right - diameter, top, diameter, diameter, 270, 90);
    path.AddArc(right - diameter, bottom - diameter, diameter, diameter, 0, 90);
    path.AddArc(left, bottom - diameter, diameter, diameter, 90, 90);
    path.CloseFigure();
    SolidBrush brush(color(rgb));
    dc.FillPath(&brush, &path);
}

void set_text(HWND control, const std::wstring& text) {
    // Avoid repainting unchanged labels or resetting the diagnostic selection on each poll.
    const auto length = GetWindowTextLengthW(control);
    if (static_cast<size_t>(length) == text.size()) {
        std::wstring current(length + 1, L'\0');
        GetWindowTextW(control, current.data(), length + 1);
        current.resize(length);
        if (current == text) return;
    }
    SetWindowTextW(control, text.c_str());
}
}

struct PlayerWindow::Impl {
    std::mutex mutex;
    std::condition_variable input;
    std::atomic<bool> closing{false};
    std::wstring title = L"Opening file…", artist, album, state = L"Connecting…", notice, volume_notice, terminal_reason;
    std::deque<int> commands;
    std::vector<char> cover;
    uint64_t position = 0, duration = 0, cover_revision = 0, shown_cover = 0;
    std::optional<uint64_t> seek_target, preview;
    std::chrono::steady_clock::time_point submit_after{};
    bool seekable = false, seeking = false, dragging = false;
    bool paused = false, pause_pending = false, pause_submitted = false;
    bool controllable = false, recovering = false, done = false, wake_pending = false;
    int result = 1;

    HWND window = nullptr, heading = nullptr, metadata = nullptr, state_label = nullptr,
         elapsed = nullptr, total = nullptr, progress = nullptr,
         timeline = nullptr, pause = nullptr, stop = nullptr, volume_down = nullptr, volume_up = nullptr,
         jump_back = nullptr, jump_forward = nullptr, note = nullptr, artwork = nullptr, tooltip = nullptr,
         cast_icon = nullptr, volume_icon = nullptr;
    HFONT font = nullptr, title_font = nullptr;
    HBITMAP bitmap = nullptr;
    HBRUSH background = nullptr;
    ULONG_PTR graphics_token = 0;
    UINT dpi = USER_DEFAULT_SCREEN_DPI, cover_dpi = 0;
    Palette palette = light;
    HWND hovered = nullptr;
    int progress_value = 0, diagnostics_height = 0;
    bool shown_seekable = false, shown_paused = false, shown_done = false;
    std::wstring shown_details, tooltip_text;
    std::wstring shown_state = state;
    std::wstring shown_elapsed = L"0:00", shown_total = unknown_duration;

    int scale(int n) const { return MulDiv(n, dpi, USER_DEFAULT_SCREEN_DPI); }

    void wake_worker() {
        wake_pending = true;
        input.notify_one();
    }

    bool can_seek() const {
        return seekable && controllable && !seeking && !closing && !recovering && !done && commands.empty();
    }

    void submit_seek(uint64_t target) {
        preview = seek_target = target;
        seeking = true;
        wake_worker();
    }

    void close() {
        std::lock_guard lock(mutex);
        if (done) DestroyWindow(window);
        else {
            closing = true;
            commands.clear();
            wake_worker();
        }
    }

    void button(int id) {
        std::lock_guard lock(mutex);
        if (id == jump_back_id || id == jump_forward_id) {
            if (can_seek() && !preview) {
                const auto current = std::min(position, duration - 1);
                const auto target = id == jump_back_id ? current - std::min(current, jump_ms)
                                                       : std::min(current + jump_ms, duration - 1);
                if (target != current) submit_seek(target);
            }
            return;
        }
        if (!controllable || closing || recovering || done) return;
        if (id == pause_id) {
            if (pause_pending || seeking) return;
            pause_pending = true;
        }
        commands.push_back(id);
        wake_worker();
    }

    void scroll(WPARAM w) {
        std::lock_guard lock(mutex);
        // The native trackbar can invalidate just the old and new thumb bounds.
        InvalidateRect(timeline, nullptr, FALSE);
        if (!seekable || !controllable || seeking || closing || recovering || done) return;
        const auto value = static_cast<uint64_t>(SendMessageW(timeline, TBM_GETPOS, 0, 0));
        preview = std::min(value, duration - 1);
        const auto event = LOWORD(w);
        dragging = event == TB_THUMBTRACK;
        submit_after = std::chrono::steady_clock::now() + std::chrono::milliseconds(event == TB_THUMBPOSITION ? 0 : 250);
    }

    static LRESULT CALLBACK proc(HWND hwnd, UINT msg, WPARAM w, LPARAM l) {
        auto self = reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            self = static_cast<Impl*>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);
            self->window = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (!self) return DefWindowProcW(hwnd, msg, w, l);
        switch (msg) {
        case WM_CLOSE:
            self->close();
            return 0;
        case WM_COMMAND:
            if (HIWORD(w) == BN_CLICKED && LOWORD(w) >= pause_id && LOWORD(w) <= jump_forward_id) {
                if (LOWORD(w) == stop_id) self->close();
                else self->button(LOWORD(w));
                return 0;
            }
            break;
        case WM_HSCROLL:
            if (reinterpret_cast<HWND>(l) == self->timeline) { self->scroll(w); return 0; }
            break;
        case WM_TIMER:
            self->refresh();
            return 0;
        case WM_DPICHANGED:
            self->change_dpi(HIWORD(w), *reinterpret_cast<RECT*>(l));
            return 0;
        case WM_SETTINGCHANGE:
        case WM_THEMECHANGED:
        case WM_SYSCOLORCHANGE:
            if (self->background) self->apply_theme();
            break;
        case WM_ERASEBKGND:
            self->fill(reinterpret_cast<HDC>(w), hwnd);
            return 1;
        case WM_CTLCOLORSTATIC: {
            const auto control = reinterpret_cast<HWND>(l);
            const auto dc = reinterpret_cast<HDC>(w);
            const bool muted = control == self->metadata || control == self->state_label ||
                               control == self->elapsed || control == self->total;
            SetBkColor(dc, self->palette.background);
            SetTextColor(dc, muted ? self->palette.muted : self->palette.text);
            return reinterpret_cast<LRESULT>(self->background);
        }
        case WM_DRAWITEM:
            self->draw(*reinterpret_cast<DRAWITEMSTRUCT*>(l));
            return TRUE;
        case WM_NOTIFY:
            return self->notify(reinterpret_cast<NMHDR*>(l));
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(hwnd, msg, w, l);
    }

    void fill(HDC dc, HWND control) const {
        RECT r{};
        GetClientRect(control, &r);
        FillRect(dc, &r, background);
    }

    void apply_theme() {
        HIGHCONTRASTW settings{sizeof settings};
        const bool contrast = SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof settings, &settings, 0) &&
                              (settings.dwFlags & HCF_HIGHCONTRASTON);
        DWORD apps_light = 1, size = sizeof apps_light;
        RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &apps_light, &size);
        BOOL dark_caption = !contrast && !apps_light;
        palette = dark_caption ? dark : light;
        if (contrast) {
            const auto bg = GetSysColor(COLOR_WINDOW), fg = GetSysColor(COLOR_WINDOWTEXT);
            const auto face = GetSysColor(COLOR_BTNFACE), selected = GetSysColor(COLOR_HIGHLIGHT);
            palette = {bg, fg, fg, face, face, selected, fg, selected, selected, selected,
                       GetSysColor(COLOR_HIGHLIGHTTEXT), GetSysColor(COLOR_GRAYTEXT), true};
        }
        auto next = CreateSolidBrush(palette.background);
        if (next) {
            if (background) DeleteObject(background);
            background = next;
        }
        // Use the documented value with SDKs that predate DWMWA_USE_IMMERSIVE_DARK_MODE.
        constexpr DWORD immersive_dark_mode = 20;
        if (FAILED(DwmSetWindowAttribute(window, immersive_dark_mode, &dark_caption, sizeof dark_caption)))
            DwmSetWindowAttribute(window, 19, &dark_caption, sizeof dark_caption);
        if (tooltip) {
            SendMessageW(tooltip, TTM_SETTIPBKCOLOR, palette.surface, 0);
            SendMessageW(tooltip, TTM_SETTIPTEXTCOLOR, palette.text, 0);
        }
        RedrawWindow(window, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
    }

    HWND child(const wchar_t* cls, const wchar_t* text, DWORD style, int id = 0) const {
        const auto h = CreateWindowExW(0, cls, text, WS_CHILD | style, 0, 0, 0, 0, window,
                                       reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
        if (!h) throw std::runtime_error("Cannot create playback window control");
        return h;
    }

    static LRESULT CALLBACK button_proc(HWND hwnd, UINT msg, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR data) {
        auto& self = *reinterpret_cast<Impl*>(data);
        // Route the second volume click through the usual press and release.
        if (msg == WM_LBUTTONDBLCLK && (hwnd == self.volume_down || hwnd == self.volume_up))
            msg = WM_LBUTTONDOWN;
        if (msg == WM_MOUSEMOVE && self.hovered != hwnd) {
            if (self.hovered) InvalidateRect(self.hovered, nullptr, FALSE);
            self.hovered = hwnd;
            TRACKMOUSEEVENT track{sizeof track, TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&track);
            InvalidateRect(hwnd, nullptr, FALSE);
        } else if (msg == WM_MOUSELEAVE && self.hovered == hwnd) {
            self.hovered = nullptr;
            InvalidateRect(hwnd, nullptr, FALSE);
        } else if (msg == WM_UPDATEUISTATE || msg == WM_ENABLE) {
            InvalidateRect(hwnd, nullptr, FALSE);
        } else if (msg == WM_GETDLGCODE && l) {
            const auto* key = reinterpret_cast<MSG*>(l);
            if (key->message == WM_KEYDOWN && key->wParam == VK_RETURN) return DLGC_WANTMESSAGE;
        } else if (msg == WM_KEYDOWN && w == VK_RETURN) {
            if (!(l & (1L << 30))) SendMessageW(hwnd, BM_CLICK, 0, 0);
            return 0;
        }
        return DefSubclassProc(hwnd, msg, w, l);
    }

    void fonts() {
        const auto make = [&](int height, int weight) {
            return CreateFontW(-scale(height), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                               0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        };
        const auto update = [](HWND control, HFONT face) {
            SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(face), TRUE);
        };
        auto next = make(12, FW_NORMAL), next_title = make(17, FW_SEMIBOLD);
        for (auto h : {metadata, state_label, elapsed, total, note, tooltip}) update(h, next);
        update(heading, next_title);
        for (auto f : {font, title_font}) if (f) DeleteObject(f);
        font = next; title_font = next_title;
        SendMessageW(tooltip, TTM_SETMAXTIPWIDTH, 0, scale(client_width - 2 * padding));
    }

    void place(HWND h, int x, int y, int width, int height) const {
        SetWindowPos(h, nullptr, scale(x), scale(y), scale(x + width) - scale(x), scale(y + height) - scale(y),
                     SWP_NOZORDER | SWP_NOACTIVATE);
    }

    void layout() {
        constexpr int text_x = padding + cover_size + 11;
        constexpr int text_width = client_width - padding - text_x;
        place(artwork, padding, padding, cover_size, cover_size);
        place(heading, text_x, 22, text_width, 23);
        place(metadata, text_x, 46, text_width, 18);
        layout_status();
        constexpr int transport_width = 44, button_gap = 4, group_gap = 8;
        constexpr int stop_x = padding + transport_width + button_gap;
        constexpr int jump_x = stop_x + transport_width + group_gap;
        place(pause, padding, 116, transport_width, 34);
        place(stop, stop_x, 116, transport_width, 34);
        place(jump_back, jump_x, 116, transport_width, 34);
        place(jump_forward, jump_x + transport_width + button_gap, 116, transport_width, 34);
        place(volume_icon, 304, 125, 20, 16);
        place(volume_down, 326, 116, 33, 34);
        place(volume_up, 359, 116, 33, 34);
        layout_progress();
        place(note, padding, client_height, client_width - 2 * padding, 20);
    }

    void layout_status() {
        const auto dc = GetDC(window);
        const auto old = SelectObject(dc, font);
        SIZE size{};
        GetTextExtentPoint32W(dc, shown_state.c_str(), static_cast<int>(shown_state.size()), &size);
        SelectObject(dc, old);
        ReleaseDC(window, dc);

        const int width = std::min(180, MulDiv(size.cx, USER_DEFAULT_SCREEN_DPI, dpi) + 2);
        const int text_x = client_width - padding - width;
        place(state_label, text_x, timeline_top - 16, width, 16);
        place(cast_icon, text_x - 18, timeline_top - 15, 14, 14);
    }

    void layout_progress() {
        const auto dc = GetDC(window);
        const auto old = SelectObject(dc, font);
        const auto width = [&](std::wstring text) {
            for (auto& ch : text) if (ch >= L'0' && ch <= L'9') ch = L'8';
            SIZE size{};
            GetTextExtentPoint32W(dc, text.c_str(), static_cast<int>(text.size()), &size);
            return std::clamp(MulDiv(size.cx, USER_DEFAULT_SCREEN_DPI, dpi) + 2, 22, 102);
        };
        // Reserve the full duration's width so the timeline stays put during a drag.
        const auto left = width(shown_total == unknown_duration ? shown_elapsed : shown_total);
        const auto right = width(shown_total);
        SelectObject(dc, old);
        ReleaseDC(window, dc);
        place(elapsed, padding, 86, left, 19);
        place(total, client_width - padding - right, 86, right, 19);
        const int start = padding + left + 7, end = client_width - padding - right - 7;
        place(progress, start, 93, end - start, 5);
        // The trackbar needs space around its channel for the native click and drag target.
        place(timeline, start - 7, timeline_top, end - start + 14, 23);
    }

    void size_diagnostics() {
        diagnostics_height = 0;
        if (shown_details.empty()) return;
        ShowScrollBar(note, SB_VERT, FALSE);
        const auto dc = GetDC(note);
        const auto old = SelectObject(dc, font);
        TEXTMETRICW metrics{};
        GetTextMetricsW(dc, &metrics);
        SelectObject(dc, old);
        ReleaseDC(note, dc);
        const auto lines = static_cast<int>(SendMessageW(note, EM_GETLINECOUNT, 0, 0));
        MONITORINFO monitor{sizeof monitor};
        GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor);
        const int limit = std::max<int>(scale(40), (monitor.rcWork.bottom - monitor.rcWork.top) / 2);
        const int height = lines * metrics.tmHeight + scale(5);
        const int visible_height = std::min(height, limit);
        SetWindowPos(note, nullptr, 0, 0, scale(client_width - 2 * padding), visible_height,
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        ShowScrollBar(note, SB_VERT, height > limit);
        diagnostics_height = visible_height + scale(padding);
    }

    void resize(const RECT* suggested = nullptr) {
        if (IsIconic(window)) return;
        RECT bounds{0, 0, scale(client_width), scale(client_height) + diagnostics_height};
        AdjustWindowRectExForDpi(&bounds, window_style, FALSE, 0, dpi);
        RECT outer{};
        GetWindowRect(window, &outer);
        const auto width = bounds.right - bounds.left, height = bounds.bottom - bounds.top;
        if (suggested || outer.right - outer.left != width || outer.bottom - outer.top != height) {
            SetWindowPos(window, nullptr, suggested ? suggested->left : 0, suggested ? suggested->top : 0, width, height,
                         SWP_NOZORDER | SWP_NOACTIVATE | (suggested ? 0 : SWP_NOMOVE));
        }
    }

    void change_dpi(UINT next, const RECT& suggested) {
        dpi = next;
        if (!note) return;
        fonts();
        layout();
        size_diagnostics();
        resize(&suggested);
    }

    void add_tool(HWND control) const {
        TTTOOLINFOW tool{sizeof tool};
        tool.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
        tool.hwnd = window;
        tool.uId = reinterpret_cast<UINT_PTR>(control);
        tool.lpszText = LPSTR_TEXTCALLBACKW;
        SendMessageW(tooltip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&tool));
    }

    LRESULT notify(NMHDR* message) {
        if (message->code == TTN_GETDISPINFOW && message->hwndFrom == tooltip) {
            const auto control = reinterpret_cast<HWND>(message->idFrom);
            const auto length = GetWindowTextLengthW(control);
            tooltip_text.resize(length + 1);
            GetWindowTextW(control, tooltip_text.data(), length + 1);
            tooltip_text.resize(length);
            reinterpret_cast<NMTTDISPINFOW*>(message)->lpszText = tooltip_text.data();
        }
        if (message->code == NM_CUSTOMDRAW && message->hwndFrom == timeline) {
            const auto& item = *reinterpret_cast<NMCUSTOMDRAW*>(message);
            if (item.dwDrawStage != CDDS_PREPAINT) return CDRF_DODEFAULT;
            paint_timeline(item.hdc);
            return CDRF_SKIPDEFAULT;
        }
        return 0;
    }

    void bar(HDC dc, RECT r, int end, COLORREF active) const {
        Gdiplus::Graphics graphics(dc);
        graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        rounded(graphics, r, scale(3), palette.line);
        r.right = end;
        rounded(graphics, r, scale(3), active);
    }

    void paint_timeline(HDC dc) const {
        fill(dc, timeline);
        RECT area{}, channel{}, thumb{};
        GetClientRect(timeline, &area);
        SendMessageW(timeline, TBM_GETCHANNELRECT, 0, reinterpret_cast<LPARAM>(&channel));
        SendMessageW(timeline, TBM_GETTHUMBRECT, 0, reinterpret_cast<LPARAM>(&thumb));
        const auto center = (thumb.left + thumb.right) / 2;
        const auto middle = (thumb.top + thumb.bottom) / 2;
        const auto active = IsWindowEnabled(timeline) ? palette.accent : palette.disabled;
        bar(dc, {channel.left, middle - scale(2), channel.right, middle + scale(3)}, center, active);
        {
            Gdiplus::Graphics graphics(dc);
            graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
            rounded(graphics, {center - scale(5), middle - scale(5), center + scale(5), middle + scale(5)}, scale(5), active);
        }
        if (GetFocus() == timeline && !(SendMessageW(timeline, WM_QUERYUISTATE, 0, 0) & UISF_HIDEFOCUS))
            DrawFocusRect(dc, &area);
    }

    void draw(const DRAWITEMSTRUCT& item) const {
        if (item.CtlType == ODT_BUTTON) {
            draw_button(item);
            return;
        }
        FillRect(item.hDC, &item.rcItem, background);
        if (item.hwndItem == progress) {
            const auto end = item.rcItem.left + MulDiv(item.rcItem.right - item.rcItem.left, progress_value, 1000);
            bar(item.hDC, item.rcItem, end, palette.accent);
        } else if (item.hwndItem == artwork) {
            const auto& r = item.rcItem;
            const auto radius = scale(14);
            const auto region = CreateRoundRectRgn(r.left, r.top, r.right + 1, r.bottom + 1, radius, radius);
            const auto old = SaveDC(item.hDC);
            ExtSelectClipRgn(item.hDC, region, RGN_AND);
            const auto brush = CreateSolidBrush(palette.surface);
            FillRect(item.hDC, &r, brush);
            DeleteObject(brush);
            if (bitmap) {
                BITMAP image{};
                GetObjectW(bitmap, sizeof image, &image);
                const auto dc = CreateCompatibleDC(item.hDC);
                const auto selected = SelectObject(dc, bitmap);
                BitBlt(item.hDC, (r.left + r.right - image.bmWidth) / 2, (r.top + r.bottom - image.bmHeight) / 2,
                       image.bmWidth, image.bmHeight, dc, 0, 0, SRCCOPY);
                SelectObject(dc, selected);
                DeleteDC(dc);
            }
            RestoreDC(item.hDC, old);
            DeleteObject(region);
        } else if (item.hwndItem == cast_icon || item.hwndItem == volume_icon) {
            draw_icon(item.hDC, item.hwndItem == cast_icon);
        }
    }

    void draw_icon(HDC dc, bool cast) const {
        using namespace Gdiplus;
        Graphics graphics(dc);
        graphics.SetSmoothingMode(SmoothingModeAntiAlias);
        const auto factor = (cast ? 0.875f : 1.0f) * dpi / USER_DEFAULT_SCREEN_DPI;
        graphics.ScaleTransform(factor, factor);
        Pen pen(color(palette.muted), 1.25f);
        if (cast) {
            Point screen[]{{1, 6}, {1, 2}, {14, 2}, {14, 13}, {8, 13}};
            graphics.DrawLines(&pen, screen, ARRAYSIZE(screen));
            graphics.DrawArc(&pen, -5, 7, 12, 12, 270, 90);
            graphics.DrawArc(&pen, -2, 10, 6, 6, 270, 90);
        } else {
            Point speaker[]{{1, 6}, {4, 6}, {8, 2}, {8, 14}, {4, 10}, {1, 10}};
            graphics.DrawPolygon(&pen, speaker, ARRAYSIZE(speaker));
            graphics.DrawArc(&pen, 6, 5, 6, 6, -55, 110);
            graphics.DrawArc(&pen, 5, 2, 12, 12, -55, 110);
        }
    }

    void draw_button(const DRAWITEMSTRUCT& item) const {
        using namespace Gdiplus;
        const bool down = item.itemState & ODS_SELECTED, enabled = !(item.itemState & ODS_DISABLED);
        const bool hot = enabled && item.hwndItem == hovered;
        const bool primary = item.CtlID == pause_id && enabled;
        const bool volume = item.CtlID == quieter_id || item.CtlID == louder_id;
        const bool jump = item.CtlID == jump_back_id || item.CtlID == jump_forward_id;
        const auto face = primary ? (down ? palette.accent_pressed : hot ? palette.accent_hover : palette.accent)
                                  : down ? palette.pressed : hot ? palette.hover : palette.surface;
        const auto fg = !enabled ? palette.disabled : primary || (down && palette.contrast) ? palette.on_accent : palette.text;
        const auto& r = item.rcItem;
        FillRect(item.hDC, &r, background);
        {
            Graphics graphics(item.hDC);
            graphics.SetSmoothingMode(SmoothingModeAntiAlias);
            auto shape = r;
            if (item.CtlID == quieter_id) shape.right += scale(33);
            if (item.CtlID == louder_id) shape.left -= scale(33);
            graphics.SetClip(Rect(r.left, r.top, r.right - r.left, r.bottom - r.top));
            rounded(graphics, shape, scale(8), face);
            Pen pen(color(fg), 1.6f * dpi / USER_DEFAULT_SCREEN_DPI);
            if (item.CtlID == louder_id && !palette.contrast) {
                Pen divider(color(palette.line));
                graphics.DrawLine(&divider, Point(r.left, r.top + scale(1)), Point(r.left, r.bottom - scale(1)));
            }

            const int mid_x = (r.left + r.right) / 2, mid_y = (r.top + r.bottom) / 2;
            if (volume) {
                pen.SetWidth(static_cast<REAL>(scale(2)));
                graphics.DrawLine(&pen, mid_x - scale(5), mid_y, mid_x + scale(5), mid_y);
                if (item.CtlID == louder_id) graphics.DrawLine(&pen, mid_x, mid_y - scale(5), mid_x, mid_y + scale(5));
            } else if (jump) {
                const int direction = item.CtlID == jump_back_id ? -1 : 1;
                const int tip = direction * scale(3), rise = scale(5);
                pen.SetLineJoin(LineJoinRound);
                for (const int offset : {-4, 4}) {
                    const int x = mid_x + scale(offset);
                    Point chevron[]{{x - tip, mid_y - rise}, {x + tip, mid_y}, {x - tip, mid_y + rise}};
                    graphics.DrawLines(&pen, chevron, ARRAYSIZE(chevron));
                }
            } else {
                SolidBrush glyph(color(fg));
                const int half = scale(6), top = mid_y - half, size = 2 * half;
                if (item.CtlID == pause_id) {
                    if (shown_paused) {
                        const int left = mid_x - scale(4);
                        Point triangle[]{{left, top}, {mid_x + half, mid_y}, {left, mid_y + half}};
                        graphics.FillPolygon(&glyph, triangle, ARRAYSIZE(triangle));
                    } else {
                        graphics.FillRectangle(&glyph, mid_x - half, top, scale(4), size);
                        graphics.FillRectangle(&glyph, mid_x + half - scale(4), top, scale(4), size);
                    }
                } else if (shown_done) {
                    graphics.DrawLine(&pen, mid_x - half, top, mid_x + half, mid_y + half);
                    graphics.DrawLine(&pen, mid_x + half, top, mid_x - half, mid_y + half);
                } else {
                    graphics.FillRectangle(&glyph, mid_x - half, top, size, size);
                }
            }
        }
        if (palette.contrast) {
            const auto edge = CreateSolidBrush(hot && !down ? palette.accent : fg);
            FrameRect(item.hDC, &item.rcItem, edge);
            DeleteObject(edge);
        }
        if ((item.itemState & ODS_FOCUS) && !(item.itemState & ODS_NOFOCUSRECT)) {
            auto focus = r;
            InflateRect(&focus, -scale(4), -scale(4));
            DrawFocusRect(item.hDC, &focus);
        }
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
            const auto edge = std::max(width, height);
            width = std::max(1, MulDiv(width, scale(cover_size), edge));
            height = std::max(1, MulDiv(height, scale(cover_size), edge));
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
        if (bitmap) DeleteObject(bitmap);
        bitmap = next;
        InvalidateRect(artwork, nullptr, FALSE);
    }

    void refresh() {
        std::lock_guard lock(mutex);
        if (done && (result == 0 || closing)) { DestroyWindow(window); return; }
        if (cover_revision != shown_cover || dpi != cover_dpi) {
            decode_cover();
            shown_cover = cover_revision;
            cover_dpi = dpi;
        }
        set_text(heading, title);
        set_text(metadata, artist.empty() ? album : album.empty() ? artist : artist + L" · " + album);
        if (preview && !dragging && can_seek() && std::chrono::steady_clock::now() >= submit_after)
            submit_seek(*preview);
        const auto* playback_state = !done && (closing || recovering) ? L"Stopping…"
                                   : !done && seeking ? L"Seeking…" : state.c_str();
        if (shown_state != playback_state) {
            shown_state = playback_state;
            layout_status();
            SetWindowTextW(state_label, shown_state.c_str());
        }
        const auto next_elapsed = time_text(preview.value_or(position));
        const auto next_total = duration ? time_text(duration) : unknown_duration;
        if (next_elapsed != shown_elapsed || next_total != shown_total) {
            const bool resize_progress = next_total != shown_total ||
                (next_total == unknown_duration && next_elapsed.size() != shown_elapsed.size());
            shown_elapsed = next_elapsed;
            shown_total = next_total;
            if (resize_progress) layout_progress();
            set_text(elapsed, shown_elapsed);
            set_text(total, shown_total);
        }
        const auto next_progress = duration ? static_cast<int>(1000 * std::min(1.0, static_cast<double>(position) / duration)) : 0;
        if (progress_value != next_progress) {
            progress_value = next_progress;
            InvalidateRect(progress, nullptr, FALSE);
        }
        if (shown_seekable != seekable) {
            shown_seekable = seekable;
            ShowWindow(progress, seekable ? SW_HIDE : SW_SHOWNA);
            for (auto h : {timeline, jump_back, jump_forward}) ShowWindow(h, seekable ? SW_SHOWNA : SW_HIDE);
        }
        if (seekable) {
            const auto max = static_cast<LPARAM>(duration - 1);
            if (SendMessageW(timeline, TBM_GETRANGEMAX, 0, 0) != max) {
                SendMessageW(timeline, TBM_SETRANGEMAX, TRUE, max);
                InvalidateRect(timeline, nullptr, FALSE);
            }
            const auto value = static_cast<LPARAM>(std::min(preview.value_or(position), duration - 1));
            if (SendMessageW(timeline, TBM_GETPOS, 0, 0) != value) {
                SendMessageW(timeline, TBM_SETPOS, TRUE, value);
                InvalidateRect(timeline, nullptr, FALSE);
            }
        }
        shown_paused = paused;
        shown_done = done;
        set_text(pause, paused ? L"Resume" : L"Pause");
        const bool interactive = controllable && !closing && !recovering && !done;
        EnableWindow(timeline, seekable && interactive);
        const bool jump_enabled = seekable && interactive && !preview;
        EnableWindow(jump_back, jump_enabled && position > 0);
        EnableWindow(jump_forward, jump_enabled && position < duration - 1);
        EnableWindow(pause, interactive && !seeking);
        EnableWindow(volume_down, interactive);
        EnableWindow(volume_up, interactive);
        EnableWindow(stop, !closing || done);
        set_text(stop, done ? L"Close" : L"Stop");

        auto details = notice;
        const auto append = [&](const std::wstring& line) {
            if (line.empty()) return;
            if (!details.empty()) details += L"\r\n";
            details += line;
        };
        append(terminal_reason);
        if (!done) append(volume_notice);
        if (details != shown_details) {
            shown_details = std::move(details);
            set_text(note, shown_details);
            if (shown_details.empty() && GetFocus() == note) SetFocus(stop);
            size_diagnostics();
            ShowWindow(note, shown_details.empty() ? SW_HIDE : SW_SHOWNA);
        }
        resize();
    }

    ~Impl() {
        if (window && IsWindow(window)) DestroyWindow(window);
        if (bitmap) DeleteObject(bitmap);
        if (background) DeleteObject(background);
        for (auto f : {font, title_font}) if (f) DeleteObject(f);
        if (graphics_token) Gdiplus::GdiplusShutdown(graphics_token);
    }
};

PlayerWindow::PlayerWindow(const std::string& device) : impl_(std::make_unique<Impl>()) {
    auto& p = *impl_;
    Gdiplus::GdiplusStartupInput startup;
    if (Gdiplus::GdiplusStartup(&p.graphics_token, &startup, nullptr) != Gdiplus::Ok)
        throw std::runtime_error("Cannot initialize playback window graphics");
    p.dpi = GetDpiForSystem();
    INITCOMMONCONTROLSEX controls{sizeof controls, ICC_BAR_CLASSES};
    InitCommonControlsEx(&controls);
    WNDCLASSEXW cls{};
    cls.cbSize = sizeof cls;
    cls.lpfnWndProc = Impl::proc;
    cls.hInstance = GetModuleHandleW(nullptr);
    cls.lpszClassName = L"TouchPlay.Player";
    cls.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    cls.hIcon = LoadIconW(cls.hInstance, MAKEINTRESOURCEW(IDI_TOUCHPLAY));
    cls.hIconSm = static_cast<HICON>(LoadImageW(cls.hInstance, MAKEINTRESOURCEW(IDI_TOUCHPLAY),
        IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED));
    if (!RegisterClassExW(&cls) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        throw std::runtime_error("Cannot register playback window");
    RECT bounds{0, 0, p.scale(client_width), p.scale(client_height)};
    AdjustWindowRectExForDpi(&bounds, window_style, FALSE, 0, p.dpi);
    const auto caption = wide("TouchPlay — " + device);
    p.window = CreateWindowExW(0, cls.lpszClassName, caption.c_str(), window_style,
        CW_USEDEFAULT, CW_USEDEFAULT, bounds.right - bounds.left, bounds.bottom - bounds.top, nullptr, nullptr, cls.hInstance, &p);
    if (!p.window) throw std::runtime_error("Cannot create playback window");
    p.dpi = GetDpiForWindow(p.window);

    constexpr DWORD label = WS_VISIBLE | SS_CENTERIMAGE | SS_ENDELLIPSIS | SS_NOPREFIX;
    p.artwork = p.child(L"STATIC", L"Cover art", WS_VISIBLE | SS_OWNERDRAW);
    p.heading = p.child(L"STATIC", p.title.c_str(), label | SS_NOTIFY);
    p.metadata = p.child(L"STATIC", L"", label | SS_NOTIFY);
    p.cast_icon = p.child(L"STATIC", L"", WS_VISIBLE | SS_OWNERDRAW);
    p.state_label = p.child(L"STATIC", p.shown_state.c_str(), label | SS_RIGHT);
    p.elapsed = p.child(L"STATIC", p.shown_elapsed.c_str(), label);
    p.total = p.child(L"STATIC", p.shown_total.c_str(), label | SS_RIGHT);
    p.progress = p.child(L"STATIC", L"Playback progress", WS_VISIBLE | SS_OWNERDRAW);
    p.timeline = p.child(TRACKBAR_CLASSW, L"Playback position", WS_TABSTOP | TBS_NOTICKS | WS_DISABLED);
    SendMessageW(p.timeline, TBM_SETLINESIZE, 0, 1000);
    SendMessageW(p.timeline, TBM_SETPAGESIZE, 0, 10000);
    constexpr DWORD button = WS_TABSTOP | BS_OWNERDRAW;
    p.pause = p.child(L"BUTTON", L"Pause", button | WS_VISIBLE | WS_DISABLED, pause_id);
    p.stop = p.child(L"BUTTON", L"Stop", button | WS_VISIBLE, stop_id);
    p.jump_back = p.child(L"BUTTON", L"Jump back 10 seconds", button | WS_DISABLED, jump_back_id);
    p.jump_forward = p.child(L"BUTTON", L"Jump forward 10 seconds", button | WS_DISABLED, jump_forward_id);
    p.volume_icon = p.child(L"STATIC", L"", WS_VISIBLE | SS_OWNERDRAW);
    p.volume_down = p.child(L"BUTTON", L"Volume −", button | WS_VISIBLE | WS_DISABLED, quieter_id);
    p.volume_up = p.child(L"BUTTON", L"Volume +", button | WS_VISIBLE | WS_DISABLED, louder_id);
    for (auto h : {p.pause, p.stop, p.jump_back, p.jump_forward, p.volume_down, p.volume_up})
        SetWindowSubclass(h, Impl::button_proc, 1, reinterpret_cast<DWORD_PTR>(&p));
    p.note = p.child(L"EDIT", L"", WS_TABSTOP | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL);
    SendMessageW(p.note, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, 0);
    p.tooltip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_NOPREFIX,
                                CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
                                p.window, nullptr, cls.hInstance, nullptr);
    if (p.tooltip) {
        p.add_tool(p.heading);
        p.add_tool(p.metadata);
    }
    p.apply_theme();
    p.fonts();
    p.layout();
    p.resize();
    if (!SetTimer(p.window, 1, 100, nullptr)) throw std::runtime_error("Cannot start playback window updates");
}

PlayerWindow::~PlayerWindow() = default;

void PlayerWindow::media(const Media& m) {
    std::lock_guard lock(impl_->mutex);
    auto& p = *impl_;
    p.title = wide(m.title);
    p.artist = wide(m.artist);
    p.album = wide(m.album);
    p.cover = m.cover;
    ++p.cover_revision;
    p.duration = m.duration_ms;
    p.position = 0;
    p.state = L"Connecting…";
    p.paused = p.pause_pending = p.pause_submitted = p.controllable = false;
    p.commands.clear();
    p.notice.clear();
    p.terminal_reason.clear();
    p.seekable = p.seeking = p.dragging = false;
    p.seek_target.reset();
    p.preview.reset();
    p.volume_notice.clear();
}

void PlayerWindow::status(const Json& s) {
    std::lock_guard lock(impl_->mutex);
    auto& p = *impl_;
    const auto state = s.at("state").get<std::string>();
    p.paused = state == "paused";
    p.controllable = state == "playing" || state == "paused";
    if (p.pause_submitted) p.pause_submitted = p.pause_pending = false;
    p.position = s.value("position_ms", uint64_t(0));
    p.state = wide(state);
    if (!p.state.empty() && p.state.front() >= L'a' && p.state.front() <= L'z')
        p.state.front() -= L'a' - L'A';
    const auto reason = s.value("terminal_reason", std::string());
    p.terminal_reason = reason == "transfer_interrupted" ? L"Audio transfer interrupted" : wide(reason);
}

void PlayerWindow::report(const std::string& text) {
    std::lock_guard lock(impl_->mutex);
    auto& p = *impl_;
    if (text.starts_with("Control unavailable")) {
        p.recovering = true;
        p.commands.clear();
    }
    if (p.recovering && p.notice.starts_with(L"Control unavailable")) p.notice += L"\r\n" + wide(text);
    else p.notice = wide(text);
}

void PlayerWindow::volume_report(const std::string& text) {
    std::lock_guard lock(impl_->mutex);
    impl_->volume_notice = wide(text);
}

void PlayerWindow::seek_enabled(bool enabled) {
    std::lock_guard lock(impl_->mutex);
    impl_->seekable = enabled && impl_->duration != 0;
}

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

std::string PlayerWindow::action() {
    std::lock_guard lock(impl_->mutex);
    auto& p = *impl_;
    if (p.commands.empty()) return {};
    const auto id = p.commands.front();
    p.commands.pop_front();
    if (!p.commands.empty() || p.seek_target) p.wake_worker();
    if (id == pause_id) {
        p.pause_submitted = true;
        return p.paused ? "play" : "pause";
    }
    return id == quieter_id ? "volume_down" : "volume_up";
}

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
        impl_->result = result;
        impl_->done = true;
        if (result) {
            if (impl_->notice.empty() && impl_->terminal_reason.empty()) impl_->notice = impl_->state;
            impl_->state = L"Playback ended";
        }
    });
    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(impl_->window, &message)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
    impl_->closing = true;
    session.join();
    return impl_->result;
}
}
