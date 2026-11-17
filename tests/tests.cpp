#include "touchplay.hpp"
#include "httplib.h"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <chrono>
#include <array>
#include <psapi.h>
#include <wincodec.h>
#include <wrl/client.h>
#include "mpeg/mpegfile.h"
#include "mpeg/id3v2/id3v2tag.h"
#include "mpeg/id3v2/frames/attachedpictureframe.h"

using namespace tp;
static void expect(bool ok, const char* what) { if (!ok) throw std::runtime_error(what); }
template<class F> static void fails(F f, const char* what) { bool failed = false; try { f(); } catch (...) { failed = true; } expect(failed, what); }
static Json identity(const std::string& state = "accepted", uint64_t revision = 1) {
    return {{"api_version", 1}, {"boot_id", "aabb"}, {"session_id", "aabb-1"}, {"generation", uint64_t(1)}, {"revision", revision}, {"state", state}, {"terminal_reason", ""}};
}
struct Fake : Transport {
    std::vector<std::string> states{"buffering", "playing", "paused", "playing", "completed"};
    size_t poll = 0; int creates = 0, stops = 0, beats = 0;
    bool lose_create = false, lose_status = false, stale = false, unavailable = false;
    Json original; std::string stop_id;
    Response request(const std::string& method, const std::string& path, const Json& body) override {
        if (path.ends_with("capabilities")) return {200, {{"api_version", 1}, {"ready", true}, {"boot_id", "aabb"}}};
        if (path == "/api/local-playback/sessions") {
            ++creates;
            if (original.is_null()) original = body; else expect(original == body, "create retries changed payload");
            if (lose_create && creates == 1) throw std::runtime_error("lost create acknowledgement");
            return {202, identity()};
        }
        expect(path.rfind("/api/local-playback/sessions/aabb-1", 0) == 0, "wrong session path");
        if (method == "GET") {
            ++poll;
            if (unavailable || (lose_status && poll == 2)) throw std::runtime_error("network lost");
            auto status = identity(stops ? "stopped" : states[std::min(poll-1, states.size()-1)], poll + 1);
            if (stale) status["generation"] = uint64_t(2);
            return {200, status};
        }
        expect(body.at("boot_id") == "aabb" && body.at("generation") == 1, "unguarded control");
        if (path.ends_with("heartbeat")) { ++beats; return {202, identity()}; }
        if (body.at("action") == "stop") {
            ++stops;
            auto id = body.at("command_id").get<std::string>();
            if (stop_id.empty()) stop_id = id; else expect(stop_id == id, "stop retry id changed");
        }
        return {202, identity()};
    }
};
static SessionOptions quick() { SessionOptions o; o.poll_ms = 2; o.heartbeat_ms = 3; o.reconnect_ms = 25; return o; }
static size_t working_set() { PROCESS_MEMORY_COUNTERS m{}; GetProcessMemoryInfo(GetCurrentProcess(), &m, sizeof m); return m.WorkingSetSize; }
static void make_file(const std::filesystem::path& path, size_t length) {
    std::ofstream out(path, std::ios::binary);
    std::array<char, 65536> bytes{}; for (size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<char>(i % 251);
    while (length) { auto n = std::min(length, bytes.size()); out.write(bytes.data(), n); length -= n; }
}
static std::vector<char> image(UINT width, UINT height, unsigned short orientation = 0) {
    using Microsoft::WRL::ComPtr;
    auto ok = [](HRESULT hr) { expect(SUCCEEDED(hr), "WIC fixture failed"); };
    ComPtr<IWICImagingFactory> factory; ok(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)));
    ComPtr<IWICBitmap> bitmap; ok(factory->CreateBitmap(width, height, GUID_WICPixelFormat32bppBGRA, WICBitmapCacheOnLoad, &bitmap));
    ComPtr<IStream> stream; ok(CreateStreamOnHGlobal(nullptr, TRUE, &stream));
    ComPtr<IWICBitmapEncoder> encoder; ok(factory->CreateEncoder(orientation ? GUID_ContainerFormatJpeg : GUID_ContainerFormatPng, nullptr, &encoder)); ok(encoder->Initialize(stream.Get(),WICBitmapEncoderNoCache));
    ComPtr<IWICBitmapFrameEncode> frame; ok(encoder->CreateNewFrame(&frame,nullptr)); ok(frame->Initialize(nullptr));
    if (orientation) { ComPtr<IWICMetadataQueryWriter> metadata; ok(frame->GetMetadataQueryWriter(&metadata)); PROPVARIANT value{}; value.vt = VT_UI2; value.uiVal = orientation; ok(metadata->SetMetadataByName(L"/app1/ifd/{ushort=274}",&value)); }
    ok(frame->WriteSource(bitmap.Get(),nullptr)); ok(frame->Commit()); ok(encoder->Commit());
    STATSTG stat{}; ok(stream->Stat(&stat,STATFLAG_NONAME)); std::vector<char> out(static_cast<size_t>(stat.cbSize.QuadPart)); LARGE_INTEGER zero{}; ok(stream->Seek(zero,STREAM_SEEK_SET,nullptr)); ULONG got; ok(stream->Read(out.data(),static_cast<ULONG>(out.size()),&got)); return out;
}
static std::pair<UINT,UINT> dimensions(std::vector<char> bytes) {
    using Microsoft::WRL::ComPtr;
    ComPtr<IWICImagingFactory> factory; CoCreateInstance(CLSID_WICImagingFactory,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&factory));
    ComPtr<IWICStream> stream; factory->CreateStream(&stream); stream->InitializeFromMemory(reinterpret_cast<BYTE*>(bytes.data()),static_cast<DWORD>(bytes.size()));
    ComPtr<IWICBitmapDecoder> decoder; expect(SUCCEEDED(factory->CreateDecoderFromStream(stream.Get(),nullptr,WICDecodeMetadataCacheOnDemand,&decoder)),"cover not decodable");
    ComPtr<IWICBitmapFrameDecode> frame; decoder->GetFrame(0,&frame); UINT w=0,h=0; frame->GetSize(&w,&h); return {w,h};
}
int wmain(int argc, wchar_t** argv) {
    if (argc == 4 && std::wstring(argv[1]) == L"--forward-test") {
        try { Instance child(utf8(argv[2]), 80); if (child.primary()) return 2; child.forward(argv[3]); return 0; }
        catch (...) { return 3; }
    }
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    auto root = std::filesystem::temp_directory_path() / wide("TouchPlay-test-" + random_id()); std::filesystem::create_directories(root);
    int passed = 0, failed = 0;
    auto test = [&](const char* name, auto f) { try { f(); ++passed; std::cout << "PASS " << name << '\n'; } catch (const std::exception& e) { ++failed; std::cerr << "FAIL " << name << ": " << e.what() << '\n'; } };
    test("cross-process forwarding preserves Unicode and metacharacters, isolates devices and releases ownership", [] {
        auto key = "test-" + random_id();
        {
            Instance owner(key, 80), other(key, 81), device(key + "-other", 80);
            expect(owner.primary() && other.primary() && device.primary(), "device/port instances collided");
            wchar_t executable[32768]; expect(GetModuleFileNameW(nullptr, executable, 32768) != 0, "missing test executable");
            std::wstring file = L"C:\\Music with spaces\\Björk & 100% ^ (live) !.mp3";
            auto command = L"\"" + std::wstring(executable) + L"\" --forward-test " + wide(key) + L" \"" + file + L"\"";
            STARTUPINFOW startup{}; startup.cb = sizeof startup; PROCESS_INFORMATION process{};
            expect(CreateProcessW(executable, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process), "cannot launch forwarding process");
            auto result = WaitForSingleObject(process.hProcess, 10000); DWORD code = 99;
            GetExitCodeProcess(process.hProcess, &code);
            if (result != WAIT_OBJECT_0) TerminateProcess(process.hProcess, 99);
            CloseHandle(process.hThread); CloseHandle(process.hProcess);
            expect(result == WAIT_OBJECT_0 && code == 0 && owner.take() == file && owner.take().empty(), "forwarded filename changed or duplicated");
            expect(other.take().empty() && device.take().empty(), "forward crossed device boundary");
            Instance client(key, 80); expect(!client.primary(), "second instance became owner");
            fails([&] { client.forward(std::wstring(32768, L'x')); }, "oversized filename accepted");
            for (int i = 0; i < 8; ++i) client.forward(L"queued.mp3");
            fails([&] { client.forward(L"overflow.mp3"); }, "unbounded launch queue");
        }
        Instance restarted(key, 80); expect(restarted.primary(), "ownership survived shutdown");
    });
    test("replacement retains serving until acceptance and switches every control to successor", [] {
        struct Replacement : Transport {
            int creates = 0, polls = 0, commands = 0, releases = 0;
            bool rejected = false;
            Json payload;
            Response request(const std::string& method, const std::string& path, const Json& body) override {
                auto id = identity("playing", uint64_t(polls+2));
                if (path.ends_with("capabilities")) return {200, {{"api_version",1},{"ready",true},{"boot_id","aabb"}}};
                if (path == "/api/local-playback/sessions") {
                    ++creates;
                    if (creates == 1) return {202, identity()};
                    expect(releases == 0, "old listener released before acceptance");
                    if (creates == 2) return {422, {{"error","bad replacement"}}};
                    if (creates == 3) { payload = body; throw std::runtime_error("lost accepted response"); }
                    expect(payload == body, "replacement retry changed request");
                    id["session_id"] = "aabb-2"; id["generation"] = uint64_t(2); id["revision"] = 1;
                    return {202, id};
                }
                if (path.find("aabb-2") != std::string::npos) {
                    expect(releases == 1, "new session used before listener switch");
                    id["session_id"] = "aabb-2"; id["generation"] = uint64_t(2);
                    if (method == "POST") { expect(body.at("generation") == 2, "old guard used on successor"); ++commands; }
                    if (commands) id["state"] = "stopped";
                } else if (method == "GET") {
                    ++polls;
                    if (creates >= 3) id["state"] = "preempted";
                }
                return {method == "GET" ? 200 : 202, id};
            }
        } f;
        auto o = quick();
        o.replacement = [&]() -> Json { return f.creates < 4 ? Json{{"track", "candidate"}} : Json(); };
        o.replacement_rejected = [&](auto) { f.rejected = true; };
        o.replacement_accepted = [&] { ++f.releases; };
        o.action = [&] { return f.releases ? "stop" : ""; };
        expect(run_session(f, Json::object(), o) == 0 && f.rejected && f.releases == 1 && f.creates == 4 && f.commands == 1, "safe replacement failed");
    });
    test("lifecycle waits through buffering, playing and paused to decoder completion", [] {
        Fake f; auto o = quick(); std::vector<std::string> reported; o.report = [&](auto s) { reported.push_back(s); };
        expect(run_session(f, Json::object(), o) == 0 && f.poll == 5 && f.beats >= 2, "lifecycle ended too soon");
        expect(reported.size() == 5, "state reports missing");
    });
    test("presentation receives confirmed progress on unchanged paused polls and rejects stale identity", [] {
        Fake f; f.states = {"paused", "paused", "completed"};
        auto o = quick(); std::vector<Json> statuses;
        o.status = [&](const Json& s) { statuses.push_back(s); };
        expect(run_session(f, Json::object(), o) == 0 && statuses.size() == 3, "unchanged paused status not delivered");
        expect(statuses[0].at("state") == "paused" && statuses[1].at("revision") > statuses[0].at("revision"), "confirmed status lost");
        Fake stale; stale.stale = true; statuses.clear();
        fails([&] { run_session(stale, Json::object(), o); }, "stale status accepted");
        expect(statuses.empty(), "stale identity reached presentation");
    });
    test("cancel after lost replacement response resolves successor before guarded Stop", [] {
        struct Lost : Transport {
            int creates = 0, stops = 0;
            Json payload;
            Response request(const std::string& method, const std::string& path, const Json& body) override {
                if (path.ends_with("capabilities")) return {200, {{"api_version",1},{"ready",true},{"boot_id","aabb"}}};
                auto id = identity("playing", 3);
                if (path == "/api/local-playback/sessions") {
                    ++creates;
                    if (creates == 1) return {202, id};
                    if (creates == 2) { payload = body; throw std::runtime_error("lost response"); }
                    expect(body == payload, "lost response retry changed payload");
                }
                if (creates >= 3) { id["session_id"] = "aabb-2"; id["generation"] = uint64_t(2); }
                if (path.ends_with("commands")) {
                    expect(path.find("aabb-2") != std::string::npos && body.at("generation") == 2 && body.at("action") == "stop", "cancel targeted old session");
                    ++stops;
                }
                if (stops) id["state"] = "stopped";
                else if (creates == 2) id["state"] = "preempted";
                return {method == "GET" ? 200 : 202, id};
            }
        } f;
        auto o = quick();
        o.replacement = [] { return Json::object(); };
        o.cancelled = [&] { return f.creates >= 2; };
        o.action = []() -> std::string { throw std::runtime_error("old controls ran while replacement unresolved"); };
        expect(run_session(f, Json::object(), o) == 0 && f.creates == 3 && f.stops == 1, "cancel did not resolve successor");
    });
    test("lost create acknowledgement retries exact request", [] { Fake f; f.lose_create = true; expect(run_session(f, {}, quick()) == 0 && f.creates == 2, "create retry failed"); });
    test("status loss stops owned session and exits with error", [] { Fake f; f.lose_status = true; expect(run_session(f, {}, quick()) == 1 && f.stops == 1, "loss did not stop"); });
    test("stale generation never controls successor", [] { Fake f; f.stale = true; fails([&] { run_session(f, {}, quick()); }, "stale identity accepted"); expect(f.stops > 0, "no owner guarded cleanup"); });
    test("unreachable control has bounded reconnect and stable Stop id", [] { Fake f; f.unavailable = true; auto start = std::chrono::steady_clock::now(); fails([&] { run_session(f, {}, quick()); }, "unavailable did not fail"); expect(std::chrono::steady_clock::now()-start < std::chrono::seconds(1) && f.stops > 1, "unbounded recovery"); });
    test("cancel waits for terminal Stop acknowledgement", [] { Fake f; auto o = quick(); o.cancelled = [] { return true; }; expect(run_session(f, {}, o) == 0 && f.stops == 1, "cancel cleanup failed"); });
    test("pause resume and explicit Stop use guarded commands", [] { Fake f; auto o = quick(); int n = 0; o.action = [&] { return ++n == 1 ? "pause" : n == 2 ? "play" : "stop"; }; expect(run_session(f, {}, o) == 0 && f.stops == 1 && f.poll == 3, "controls failed"); });
    test("relative volume uses the remote lease and a rejected step leaves playback running", [] {
        struct Remote : Fake {
            std::string client;
            unsigned leases = 0;
            std::vector<std::string> steps;
            Response request(const std::string& method, const std::string& path, const Json& body) override {
                if (path == "/api/remote/session") {
                    expect(method == "POST" && body.at("source") == "fb0", "incorrect remote lease request");
                    if (client.empty()) client = body.at("client").get<std::string>();
                    expect(body.at("client") == client && !client.empty(), "remote lease client changed");
                    ++leases;
                    return {200, {{"readonly", false}}};
                }
                if (path == "/api/remote/input") {
                    steps.push_back(body.at("control").get<std::string>());
                    expect(method == "POST" && body.at("client") == client && body.at("phase") == "short" &&
                           body.at("sequence") == steps.size() && leases == steps.size(), "incorrect volume input");
                    if (steps.size() == 1) return {423, {{"error", "Remote controls locked"}}};
                    return {202, Json::object()};
                }
                return Fake::request(method, path, body);
            }
        } f;
        auto o = quick();
        std::vector<std::string> notices;
        o.volume_report = [&](const auto& message) { notices.push_back(message); };
        o.action = [&]() -> std::string {
            if (f.poll == 2) return "volume_up";    // Playing.
            if (f.poll == 3) return "volume_down";  // Paused.
            return {};
        };
        expect(run_session(f, {}, o) == 0 && f.stops == 0 && f.poll == 5, "volume failure disrupted playback");
        expect(f.steps == std::vector<std::string>{"volume_up", "volume_down"}, "volume steps were missing or repeated");
        expect(notices.size() == 2 && notices[0].find("Remote controls locked") != std::string::npos && notices[1].empty(), "volume result not reported");

        Remote closing;
        o = quick();
        o.action = [&]() -> std::string { return closing.poll == 2 ? "volume_up" : ""; };
        o.cancelled = [&] { return closing.leases > 0; };
        expect(run_session(closing, {}, o) == 0 && closing.stops == 1 && closing.leases == 1 && closing.steps.empty(),
               "volume input dispatched after closing during lease setup");
    });
    test("terminal failure exits without resurrecting playback", [] { Fake f; f.states = {"failed"}; expect(run_session(f, {}, quick()) == 1 && f.poll == 1 && f.beats == 0, "failed terminal not honored"); });
    test("bounded WIC generic, malformed and oversized covers", [] {
        auto cover = prepare_cover({}); expect(!cover.empty() && cover.size() <= 512*1024, "generic cover invalid");
        expect(!prepare_cover(cover).empty(), "cover roundtrip failed");
        fails([] { prepare_cover({'b','a','d'}); }, "malformed image accepted");
        fails([] { prepare_cover(std::vector<char>(8*1024*1024+1)); }, "oversized image accepted");
        expect(dimensions(prepare_cover(image(1000,500))) == std::pair<UINT,UINT>{320,160}, "cover aspect/size wrong");
        expect(dimensions(prepare_cover(image(600,300,6))) == std::pair<UINT,UINT>{160,320}, "EXIF orientation not applied");
        fails([] { prepare_cover(image(8193,1)); }, "oversized dimensions accepted");
        fails([] { prepare_cover(image(4097,4096)); }, "oversized pixel count accepted");
    });
    test("Unicode long path and stable read-only file handle", [&] {
        auto dir = std::filesystem::path(L"\\\\?\\" + root.wstring()); for (int i = 0; i < 7; ++i) dir /= L"a long directory with spaces 123456789";
        std::filesystem::create_directories(dir); auto path = dir / L"音楽 Grüße & %!.mp3"; make_file(path, 65536);
        File f(path.wstring()); char bytes[8]{}; expect(f.read(251, bytes, sizeof bytes) == 8 && bytes[1] == 1, "Unicode/long path read failed");
        HANDLE writer = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        expect(writer == INVALID_HANDLE_VALUE, "selected file writable during session");
    });
    test("TagLib MP3 FLAC tags/properties and corrupt metadata budget", [&] {
        auto source = std::filesystem::path(TOUCHPLAY_SOURCE) / ".cache/taglib-2.1.1/tests/data";
        for (auto name : {"lame_cbr.mp3", "lame_vbr.mp3", "no-tags.flac"}) {
            auto path = source / name;
            expect(std::filesystem::exists(path), "missing locked fixture");
            auto media = open_media(path.wstring()); expect(!media.title.empty() && !media.cover.empty(), "metadata fallback failed");
        }
        auto bad = root / "bad.mp3"; make_file(bad, 100); fails([&] { open_media(bad.wstring()); }, "corrupt audio accepted");
        auto excessive = source / "excessive_alloc.mp3";
        fails([&] { open_media(excessive.wstring()); }, "oversized tag accepted");
    });
    test("read-only tags and embedded front cover precede bounded adjacent and generic cover", [&] {
        auto source = std::filesystem::path(TOUCHPLAY_SOURCE) / ".cache/taglib-2.1.1/tests/data/lame_cbr.mp3";
        auto dir = root / "metadata"; std::filesystem::create_directory(dir); auto path = dir / L"音楽.mp3";
        std::filesystem::copy_file(source,path);
        auto encoded = image(600,300);
        { TagLib::MPEG::File tagged(path.c_str()); auto tags = tagged.ID3v2Tag(true);
          tags->setTitle(TagLib::String("Grüße 音楽",TagLib::String::UTF8)); tags->setArtist("Distinct artist"); tags->setAlbum("Distinct album");
          auto picture = new TagLib::ID3v2::AttachedPictureFrame; picture->setType(TagLib::ID3v2::AttachedPictureFrame::FrontCover); picture->setMimeType("image/png"); picture->setPicture(TagLib::ByteVector(encoded.data(),static_cast<unsigned int>(encoded.size()))); tags->addFrame(picture); expect(tagged.save(),"tag fixture save failed"); }
        auto original_size = std::filesystem::file_size(path);
        { auto media = open_media(path.wstring()); expect(media.title == "Grüße 音楽" && media.artist == "Distinct artist" && media.album == "Distinct album", "tag fields mixed"); expect(dimensions(media.cover) == std::pair<UINT,UINT>{320,160},"embedded front not chosen"); }
        expect(std::filesystem::file_size(path) == original_size,"tags modified");
        std::filesystem::copy_file(source,dir / "untagged.mp3");
        { auto cover = image(100,200); std::ofstream out(dir / "cover.png",std::ios::binary); out.write(cover.data(),cover.size()); }
        { auto media = open_media((dir / "untagged.mp3").wstring()); expect(dimensions(media.cover) == std::pair<UINT,UINT>{100,200},"adjacent cover not chosen"); }
        { std::ofstream out(dir / "cover.png",std::ios::binary | std::ios::trunc); out << "broken"; }
        { auto media = open_media((dir / "untagged.mp3").wstring()); expect(dimensions(media.cover) == std::pair<UINT,UINT>{64,64},"generic fallback failed"); }
    });
    test("MP3 seek responses use indexed frame starts and exact lengths", [&] {
        auto source = std::filesystem::path(TOUCHPLAY_SOURCE) / ".cache/taglib-2.1.1/tests/data";
        struct Clip { const char* name; size_t start, end; };
        for (auto clip : {Clip{"lame_cbr.mp3", 416, 3968}, Clip{"lame_vbr.mp3", 2293, 4037}}) {
            // TagLib's metadata fixtures end mid-frame and retain the original
            // full-file Xing/Info duration. Playable test input uses complete frames.
            std::ifstream input(source / clip.name, std::ios::binary);
            input.seekg(clip.start);
            std::string frames(clip.end - clip.start, '\0');
            input.read(frames.data(), frames.size());
            auto fixture = root / clip.name;
            { std::ofstream out(fixture, std::ios::binary); out.write(frames.data(), frames.size()); }
            auto media = open_media(fixture.wstring());
            expect(media.seek_points && !media.seek_points->empty(), "MP3 seek index unavailable");
            FileServer server(media, "127.0.0.1", "127.0.0.1");
            auto url = server.audio_url();
            auto route = url.substr(url.find('/', 7));
            httplib::Client client("127.0.0.1", server.port());
            auto full = client.Get(route);
            auto zero = client.Get(route + "?seek_ms=0");
            expect(full && zero && zero->status == 200 && zero->body == full->body &&
                zero->get_header_value("X-TouchPlay-Start-Ms") == "0", "seek to zero differed from original");
            auto target = media.duration_ms - 1;
            auto suffix = client.Get(route + "?seek_ms=" + std::to_string(target));
            expect(suffix && suffix->status == 200 && !suffix->body.empty(), "near-end seek failed");
            auto start = suffix->get_header_value("X-TouchPlay-Start-Ms");
            auto frame = std::find_if(media.seek_points->begin(), media.seek_points->end(),
                [&](const Media::SeekPoint& point) { return std::to_string(point.time_ms) == start; });
            expect(frame != media.seek_points->end() && frame->time_ms <= target &&
                suffix->body == full->body.substr(frame->offset) &&
                suffix->get_header_value("Content-Length") == std::to_string(suffix->body.size()),
                "seek body did not match advertised frame");
            auto end = client.Get(route + "?seek_ms=" + std::to_string(media.duration_ms));
            expect(end && end->status == 400, "out of bounds seek accepted");
            auto duplicate = client.Get(route + "?seek_ms=1&seek_ms=2");
            expect(duplicate && duplicate->status == 404, "ambiguous seek target accepted");
        }
    });
    test("FLAC seek responds with STREAMINFO and verified frames with or without seek table", [&] {
        auto source = std::filesystem::path(TOUCHPLAY_SOURCE) / ".cache/taglib-2.1.1/tests/data";
        auto original = source / "sinewave.flac";
        std::ifstream input(original, std::ios::binary);
        std::string bytes((std::istreambuf_iterator<char>(input)), {});
        auto with_table = root / "with-seektable.flac";
        // Insert a seek table containing the first 4096-sample frame.
        std::array<char, 22> table{3, 0, 0, 18};
        table[20] = 16;
        bytes.insert(42, table.data(), table.size());
        { std::ofstream out(with_table, std::ios::binary); out.write(bytes.data(), bytes.size()); }
        for (auto file : {original, with_table}) {
            auto media = open_media(file.wstring());
            expect(media.seek_points && !media.seek_points->empty() && media.seek_header.size() == 42 + 4 + 4096,
                "FLAC seek index unavailable");
            FileServer server(media, "127.0.0.1", "127.0.0.1");
            auto url = server.audio_url();
            auto route = url.substr(url.find('/', 7));
            httplib::Client client("127.0.0.1", server.port());
            auto full = client.Get(route);
            auto seek = client.Get(route + "?seek_ms=" + std::to_string(media.duration_ms - 1));
            expect(full && seek && seek->status == 200 && seek->body.starts_with("fLaC") &&
                seek->body[4] == 0 && static_cast<unsigned char>(seek->body[42]) == 0x81,
                "seek lacks STREAMINFO or startup padding");
            auto position = seek->get_header_value("X-TouchPlay-Start-Ms");
            auto frame = std::find_if(media.seek_points->begin(), media.seek_points->end(),
                [&](const Media::SeekPoint& point) { return std::to_string(point.time_ms) == position; });
            expect(frame != media.seek_points->end() &&
                seek->body.substr(media.seek_header.size()) == full->body.substr(frame->offset),
                "seek did not serve the selected FLAC frames unchanged");
        }
    });
    test("HTTP byte identity HEAD range suffix 416 token and peer restrictions", [&] {
        auto path = root / "audio.bin"; make_file(path, 2*1024*1024);
        Media media; media.file = std::make_shared<File>(path.wstring()); media.format = "mp3"; media.cover = prepare_cover({});
        int port;
        { FileServer server(media, "127.0.0.1", "127.0.0.1"); port = server.port(); auto url = server.audio_url(); auto route = url.substr(url.find('/', 7));
          httplib::Client client("127.0.0.1", port); client.set_read_timeout(5);
          auto get = client.Get(route); expect(get && get->status == 200 && get->body.size() == media.file->size, "GET failed");
          auto compressed = client.Head(route, {{"Accept-Encoding","gzip, br"}}); expect(compressed && !compressed->has_header("Content-Encoding"),"HTTP compression enabled");
          SOCKET rival = socket(AF_INET,SOCK_STREAM,IPPROTO_TCP); int reuse = 1; setsockopt(rival,SOL_SOCKET,SO_REUSEADDR,reinterpret_cast<const char*>(&reuse),sizeof reuse);
          sockaddr_in address{}; address.sin_family=AF_INET; address.sin_port=htons(static_cast<u_short>(port)); InetPtonA(AF_INET,"127.0.0.1",&address.sin_addr);
          expect(bind(rival,reinterpret_cast<sockaddr*>(&address),sizeof address) == SOCKET_ERROR,"listener shared its port"); closesocket(rival);
          SOCKET legacy = socket(AF_INET,SOCK_STREAM,IPPROTO_TCP); expect(connect(legacy,reinterpret_cast<sockaddr*>(&address),sizeof address) == 0,"HTTP/1.0 connect failed");
          auto request = "GET " + route + " HTTP/1.0\r\nRange: bytes=11-30\r\n\r\n"; send(legacy,request.data(),static_cast<int>(request.size()),0);
          DWORD timeout=5000; setsockopt(legacy,SOL_SOCKET,SO_RCVTIMEO,reinterpret_cast<const char*>(&timeout),sizeof timeout);
          std::string response; char bytes[4096]; int n; while ((n=recv(legacy,bytes,sizeof bytes,0))>0) response.append(bytes,n); closesocket(legacy);
          auto boundary=response.find("\r\n\r\n"); expect(boundary!=std::string::npos && response.find("206") < boundary && response.substr(boundary+4)==get->body.substr(11,20),"HTTP/1.0 range bytes mismatch");
          for (size_t i = 0; i < get->body.size(); ++i) expect(static_cast<unsigned char>(get->body[i]) == (i % 65536) % 251, "audio bytes changed");
          auto head = client.Head(route); expect(head && head->status == 200 && head->body.empty() && head->get_header_value("Content-Length") == std::to_string(media.file->size), "HEAD mismatch");
          auto range = client.Get(route, {{"Range", "bytes=11-30"}}); expect(range && range->status == 206 && range->body == get->body.substr(11, 20), "206 bytes mismatch");
          auto suffix = client.Get(route, {{"Range", "bytes=-17"}}); expect(suffix && suffix->status == 206 && suffix->body == get->body.substr(get->body.size()-17), "suffix range mismatch");
          auto invalid = client.Get(route, {{"Range", "bytes=999999999-"}}); expect(invalid && invalid->status == 416 && invalid->get_header_value("Content-Range") == "bytes */2097152", "missing 416 length");
          auto malformed = client.Get(route, {{"Range", "bytes=invalid"}}); expect(malformed && malformed->status == 416, "malformed range accepted");
          auto head_range = client.Head(route, {{"Range", "bytes=11-30"}}); expect(head_range && head_range->status == 206 && head_range->body.empty() && head_range->get_header_value("Content-Length") == "20", "ranged HEAD mismatch");
          auto multi = client.Get(route, {{"Range", "bytes=0-1,4-5"}}); expect(multi && multi->status == 416, "multiple ranges accepted");
          auto missing = client.Get("/audio.mp3"); expect(missing && missing->status == 404, "directory exposed");
          auto traversal = client.Get(route + "?x=1"); expect(traversal && traversal->status == 404, "query accepted");
        }
        httplib::Client closed("127.0.0.1", port); closed.set_connection_timeout(1); expect(!closed.Get("/"), "listener leaked");
        FileServer denied(media, "127.0.0.1", "127.0.0.2"); httplib::Client other("127.0.0.1", denied.port()); auto url = denied.audio_url(); auto r = other.Get(url.substr(url.find('/', 7))); expect(r && r->status == 403, "wrong peer accepted");
    });
    test("large paused non-reading audio leaves capacity for cover and HEAD with bounded memory", [&] {
        auto path = root / "large.bin";
        { std::ofstream out(path, std::ios::binary); out.seekp(512ull * 1024 * 1024 - 1); out.put(0); }
        Media media; media.file = std::make_shared<File>(path.wstring()); media.format = "mp3"; media.cover = prepare_cover({});
        auto before = working_set();
        auto server = std::make_unique<FileServer>(media, "127.0.0.1", "127.0.0.1"); auto url = server->audio_url(); auto route = url.substr(url.find('/', 7));
        httplib::Client resumed("127.0.0.1", server->port());
        resumed.set_read_timeout(10);
        size_t resumed_bytes = 0;
        auto response = resumed.Get(route, {{"Range", "bytes=0-16777215"}}, [&](const char*, size_t size) {
            if (!resumed_bytes) std::this_thread::sleep_for(std::chrono::seconds(5));
            resumed_bytes += size;
            return true;
        });
        expect(response && response->status == 206 && resumed_bytes == 16777216,
               "audio transfer truncated when the reader briefly stopped");
        SOCKET slow = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP); sockaddr_in addr{}; addr.sin_family = AF_INET; addr.sin_port = htons(static_cast<u_short>(server->port())); InetPtonA(AF_INET,"127.0.0.1", &addr.sin_addr);
        expect(connect(slow, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0, "slow client failed");
        auto request = "GET " + route + " HTTP/1.1\r\nHost: localhost\r\n\r\n"; send(slow, request.data(), static_cast<int>(request.size()), 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        httplib::Client client("127.0.0.1", server->port()); client.set_read_timeout(2);
        auto head = client.Head(route); expect(head && head->status == 200, "paused audio blocked HEAD");
        auto coverurl = server->cover_url(); auto cover = client.Get(coverurl.substr(coverurl.find('/',7))); expect(cover && cover->status == 200, "paused audio blocked cover");
        auto after = working_set(); auto delta = after - std::min(before, after); std::cout << "  512 MiB file: working-set growth " << delta << " bytes\n";
        expect(delta < 24*1024*1024, "memory scaled with large file");
        auto stopping = std::chrono::steady_clock::now(); server.reset();
        expect(std::chrono::steady_clock::now()-stopping < std::chrono::seconds(2),"stalled client prevented prompt shutdown");
        closesocket(slow); media.file.reset();
        HANDLE writable = CreateFileW(path.c_str(),GENERIC_WRITE,FILE_SHARE_READ,nullptr,OPEN_EXISTING,0,nullptr);
        expect(writable != INVALID_HANDLE_VALUE,"selected file handle leaked after shutdown"); CloseHandle(writable);
    });
    test("a seek interrupts a stalled audio response and serves the new suffix", [&] {
        auto path = root / "stalled.bin";
        constexpr size_t size = 32 * 1024 * 1024;
        { std::ofstream out(path, std::ios::binary); out.seekp(size - 1); out.put(0); }
        Media media;
        media.file = std::make_shared<File>(path.wstring());
        media.format = "mp3";
        media.duration_ms = 2000;
        media.seek_points = std::make_shared<const std::vector<Media::SeekPoint>>(
            std::vector<Media::SeekPoint>{{0, 0}, {900, size - 4096}});
        FileServer server(media, "127.0.0.1", "127.0.0.1");
        auto url = server.audio_url();
        auto route = url.substr(url.find('/', 7));
        SOCKET slow = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        struct Close { SOCKET value; ~Close() { closesocket(value); } } close{slow};
        sockaddr_in address{}; address.sin_family = AF_INET; address.sin_port = htons(static_cast<u_short>(server.port()));
        InetPtonA(AF_INET, "127.0.0.1", &address.sin_addr);
        expect(connect(slow, reinterpret_cast<sockaddr*>(&address), sizeof address) == 0, "slow client failed");
        auto request = "GET " + route + " HTTP/1.0\r\n\r\n";
        send(slow, request.data(), static_cast<int>(request.size()), 0);
        DWORD timeout = 2000;
        setsockopt(slow, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof timeout);
        char bytes[65536];
        expect(recv(slow, bytes, sizeof bytes, 0) > 0, "old transfer did not start");
        httplib::Client client("127.0.0.1", server.port());
        client.set_read_timeout(2);
        auto busy = client.Get(route);
        expect(busy && busy->status == 429, "ordinary request interrupted the transfer");
        auto seek = client.Get(route + "?seek_ms=1100");
        expect(seek && seek->status == 200 && seek->body.size() == 4096, "seek could not replace the stalled transfer");
        size_t remaining = 0;
        int received;
        while ((received = recv(slow, bytes, sizeof bytes, 0)) > 0) remaining += received;
        expect((received == 0 || WSAGetLastError() == WSAECONNRESET) && remaining < size / 2,
            "old transfer was not cancelled");
    });
    test("seek uses a stable command ID after a lost reply and reports decoder confirmation", [] {
        struct SeekTouch : Fake {
            Json seek;
            int attempts = 0;
            Response request(const std::string& method, const std::string& path, const Json& body) override {
                if (path.ends_with("capabilities")) {
                    auto result = Fake::request(method, path, body);
                    result.body["controls"] = Json::array({"seek"});
                    return result;
                }
                if (path.ends_with("/commands") && body.at("action") == "seek") {
                    if (++attempts == 1) {
                        seek = body;
                        throw std::runtime_error("lost seek request");
                    }
                    expect(body == seek, "seek retry changed the command ID or target");
                    return {202, identity()};
                }
                auto result = Fake::request(method, path, body);
                if (method == "GET" && attempts > 1) {
                    result.body["seek_id"] = seek.at("command_id");
                    result.body["seek_state"] = "applied";
                    result.body["position_ms"] = 100;
                }
                return result;
            }
        } touch;
        touch.states = {"playing", "playing", "playing", "completed"};
        auto options = quick();
        bool submitted = false, confirmed = false;
        options.seek_enabled = [](bool enabled) { expect(enabled, "seek capability was ignored"); };
        options.seek_action = [&]() -> std::optional<uint64_t> {
            if (touch.poll != 1 || submitted) return {};
            submitted = true;
            return 250;
        };
        options.seek_finished = [&](const std::string& error) { expect(error.empty(), "seek failed"); confirmed = true; };
        expect(run_session(touch, {{"seekable", true}, {"track", {{"duration_ms", 1000}}}}, options) == 0 &&
            submitted && confirmed && touch.attempts == 2 && touch.stops == 0 &&
            touch.seek.at("target_ms") == 250, "seek did not finish in the owning session");
    });
    test("WinHTTP PIN-free private-LAN fake Touch wire lifecycle", [] {
        httplib::Server fake; std::atomic<int> polls = 0;
        fake.Post("/api/auth/pair", [](const httplib::Request&, httplib::Response&) { throw std::runtime_error("Playback must not pair"); });
        fake.Get("/api/local-playback/capabilities", [](const httplib::Request& req, httplib::Response& res) {
            expect(!req.has_header("Cookie") && !req.has_header("Authorization"), "playback unexpectedly sent credentials");
            res.set_content("{\"api_version\":1,\"boot_id\":\"aabb\",\"ready\":true}", "application/json");
        });
        fake.Post("/api/local-playback/sessions", [](const httplib::Request&, httplib::Response& res) { res.status=202; res.set_content(identity().dump(),"application/json"); });
        fake.Get("/api/local-playback/sessions/aabb-1", [&](const httplib::Request&, httplib::Response& res) { res.set_content(identity(++polls == 3 ? "completed" : "playing", polls+1).dump(),"application/json"); });
        fake.Post("/api/local-playback/sessions/aabb-1/heartbeat", [](const httplib::Request&, httplib::Response& res) { res.status=202; res.set_content(identity().dump(),"application/json"); });
        fake.Get("/redirect", [](const httplib::Request&, httplib::Response& res) { res.set_redirect("/must-not-follow"); });
        fake.Get("/must-not-follow", [](const httplib::Request&, httplib::Response& res) { res.status=500; });
        fake.Get("/large", [](const httplib::Request&, httplib::Response& res) { res.set_content(std::string(9000,'x'),"application/json"); });
        auto port = fake.bind_to_any_port("127.0.0.1"); std::thread thread([&] { fake.listen_after_bind(); });
        try { WinHttpTransport http("127.0.0.1", static_cast<unsigned short>(port)); expect(run_session(http, Json::object(), quick()) == 0 && polls == 3, "wire lifecycle failed"); expect(http.request("GET","/redirect").status == 302,"redirect followed"); fails([&] { http.request("GET","/large"); },"oversized API response accepted"); }
        catch (...) { fake.stop(); thread.join(); throw; }
        fake.stop(); thread.join();
    });
    std::filesystem::remove_all(std::filesystem::path(L"\\\\?\\" + root.wstring())); CoUninitialize();
    std::cout << passed << " groups passed, " << failed << " failed\n";
    return failed ? 1 : 0;
}
