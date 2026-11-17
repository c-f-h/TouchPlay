#include "touchplay.hpp"
#include <wincodec.h>
#include <wrl/client.h>
#include <bcrypt.h>
#include <filesystem>
#include <stdexcept>
#include <array>
#include <algorithm>
#include <chrono>
#include "mpeg/mpegfile.h"
#include "mpeg/mpegheader.h"
#include "mpeg/id3v2/id3v2tag.h"
#include "mpeg/id3v2/frames/attachedpictureframe.h"
#include "flac/flacfile.h"
#include "flac/flacpicture.h"
#include "tiostream.h"

namespace tp {
using Microsoft::WRL::ComPtr;
static constexpr size_t image_limit = 8 * 1024 * 1024;
static void check(HRESULT result) { if (FAILED(result)) throw std::runtime_error("Windows image operation failed"); }
std::string utf8(const std::wstring& s) {
    if (s.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
    if (!n) throw std::runtime_error("Invalid Unicode filename");
    std::string out(n, 0);
    WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), out.data(), n, nullptr, nullptr);
    return out;
}
std::wstring wide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (!n) throw std::runtime_error("Invalid UTF-8");
    std::wstring out(n, 0);
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}
std::string random_id() {
    std::array<unsigned char, 24> bytes{};
    if (BCryptGenRandom(nullptr, bytes.data(), static_cast<ULONG>(bytes.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
        throw std::runtime_error("Secure random source unavailable");
    std::string out;
    for (auto b : bytes) { out += "0123456789abcdef"[b >> 4]; out += "0123456789abcdef"[b & 15]; }
    return out;
}
File::File(const std::wstring& path) {
    auto full = std::filesystem::absolute(path).lexically_normal().wstring();
    if (full.rfind(L"\\\\?\\", 0) != 0) full = full.rfind(L"\\\\", 0) == 0 ? L"\\\\?\\UNC\\" + full.substr(2) : L"\\\\?\\" + full;
    handle_ = CreateFileW(full.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle_ == INVALID_HANDLE_VALUE) throw std::runtime_error("Cannot open selected file read-only");
    LARGE_INTEGER n{};
    if (GetFileType(handle_) != FILE_TYPE_DISK || !GetFileSizeEx(handle_, &n) || n.QuadPart <= 0) {
        CloseHandle(handle_); handle_ = INVALID_HANDLE_VALUE;
        throw std::runtime_error("Selected file must be a nonempty regular file");
    }
    size = static_cast<uint64_t>(n.QuadPart);
}
File::~File() { if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_); }
size_t File::read(uint64_t offset, char* data, size_t count) {
    std::lock_guard lock(mutex_);
    if (offset >= size) return 0;
    LARGE_INTEGER at{}; at.QuadPart = static_cast<LONGLONG>(offset);
    DWORD got = 0;
    count = std::min<size_t>({count, static_cast<size_t>(size - offset), 65536});
    if (!SetFilePointerEx(handle_, at, nullptr, FILE_BEGIN) || !ReadFile(handle_, data, static_cast<DWORD>(count), &got, nullptr))
        throw std::runtime_error("File read failed");
    return got;
}
// TagLib sees only this stable read-only handle. A corrupt tag cannot request an
// unbounded block or cause a duration scan proportional to the audio file size.
class TagStream final : public TagLib::IOStream {
    std::shared_ptr<File> f_; TagLib::offset_t pos_ = 0; size_t budget_ = 32 * 1024 * 1024;
    std::array<char, 65536> cache_{};
    uint64_t cache_offset_ = 0;
    size_t cached_ = 0;
public:
    explicit TagStream(std::shared_ptr<File> f) : f_(std::move(f)) {}
    TagLib::FileName name() const override { return L"selected audio"; }
    TagLib::ByteVector readBlock(size_t n) override {
        if (n > image_limit || n > budget_) throw std::runtime_error("Metadata exceeds read budget");
        budget_ -= n;
        n = std::min<uint64_t>(n, f_->size - static_cast<uint64_t>(pos_));
        TagLib::ByteVector bytes(static_cast<unsigned int>(n), 0);
        size_t done = 0;
        if (n && n <= 16) {
            const auto offset = static_cast<uint64_t>(pos_);
            if (offset < cache_offset_ || offset - cache_offset_ > cached_ ||
                n > cached_ - (offset - cache_offset_)) {
                cache_offset_ = offset;
                cached_ = f_->read(offset, cache_.data(), cache_.size());
            }
            done = std::min(n, cached_ - (offset - cache_offset_));
            std::copy_n(cache_.data() + (offset - cache_offset_), done, bytes.data());
        }
        while (done < n) { auto got = f_->read(pos_ + done, bytes.data() + done, n - done); if (!got) break; done += got; }
        pos_ += static_cast<TagLib::offset_t>(done); bytes.resize(static_cast<unsigned int>(done)); return bytes;
    }
    void writeBlock(const TagLib::ByteVector&) override { throw std::runtime_error("Read-only metadata"); }
    void insert(const TagLib::ByteVector&, TagLib::offset_t, size_t) override { throw std::runtime_error("Read-only metadata"); }
    void removeBlock(TagLib::offset_t, size_t) override { throw std::runtime_error("Read-only metadata"); }
    void truncate(TagLib::offset_t) override { throw std::runtime_error("Read-only metadata"); }
    bool readOnly() const override { return true; }
    bool isOpen() const override { return true; }
    void seek(TagLib::offset_t off, Position p) override {
        auto base = p == Beginning ? 0 : p == Current ? pos_ : static_cast<TagLib::offset_t>(f_->size);
        if (off < -base || off > static_cast<TagLib::offset_t>(f_->size) - base) throw std::runtime_error("Invalid metadata offset");
        pos_ = base + off;
    }
    TagLib::offset_t tell() const override { return pos_; }
    TagLib::offset_t length() override { return static_cast<TagLib::offset_t>(f_->size); }
};

std::vector<char> prepare_cover(const std::vector<char>& input) {
    if (input.size() > image_limit) throw std::runtime_error("Cover exceeds 8 MiB");
    ComPtr<IWICImagingFactory> factory;
    check(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)));
    ComPtr<IWICBitmapSource> source;
    if (input.empty()) {
        std::vector<BYTE> pixels(64 * 64 * 4);
        for (size_t i = 0; i < pixels.size(); i += 4) { pixels[i] = 88; pixels[i+1] = 65; pixels[i+2] = 42; pixels[i+3] = 255; }
        ComPtr<IWICBitmap> bitmap;
        check(factory->CreateBitmapFromMemory(64, 64, GUID_WICPixelFormat32bppBGRA, 256, static_cast<UINT>(pixels.size()), pixels.data(), &bitmap));
        check(bitmap.As(&source));
    } else {
        ComPtr<IWICStream> stream; check(factory->CreateStream(&stream));
        check(stream->InitializeFromMemory(reinterpret_cast<BYTE*>(const_cast<char*>(input.data())), static_cast<DWORD>(input.size())));
        ComPtr<IWICBitmapDecoder> decoder; check(factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder));
        ComPtr<IWICBitmapFrameDecode> frame; check(decoder->GetFrame(0, &frame));
        UINT w = 0, h = 0; check(frame->GetSize(&w, &h));
        if (!w || !h || w > 8192 || h > 8192 || uint64_t(w) * h > 16 * 1024 * 1024) throw std::runtime_error("Cover dimensions exceed limit");
        check(frame.As(&source));
        ComPtr<IWICMetadataQueryReader> metadata;
        if (SUCCEEDED(frame->GetMetadataQueryReader(&metadata))) {
            PROPVARIANT value{};
            if (SUCCEEDED(metadata->GetMetadataByName(L"/app1/ifd/{ushort=274}", &value)) && value.vt == VT_UI2) {
                static const WICBitmapTransformOptions transforms[] = {WICBitmapTransformRotate0, WICBitmapTransformRotate0,
                    WICBitmapTransformFlipHorizontal, WICBitmapTransformRotate180, WICBitmapTransformFlipVertical,
                    static_cast<WICBitmapTransformOptions>(WICBitmapTransformRotate90 | WICBitmapTransformFlipHorizontal),
                    WICBitmapTransformRotate90, static_cast<WICBitmapTransformOptions>(WICBitmapTransformRotate270 | WICBitmapTransformFlipHorizontal), WICBitmapTransformRotate270};
                if (value.uiVal >= 2 && value.uiVal <= 8) {
                    ComPtr<IWICBitmapFlipRotator> rotation; check(factory->CreateBitmapFlipRotator(&rotation));
                    check(rotation->Initialize(source.Get(), transforms[value.uiVal])); check(rotation.As(&source));
                }
            }
            PropVariantClear(&value);
        }
        // Source retains the decoder/stream graph until pixels are encoded below.
    }
    UINT w = 0, h = 0; check(source->GetSize(&w, &h));
    double scale = std::min(1.0, 320.0 / std::max(w, h));
    ComPtr<IWICBitmapScaler> scaler; check(factory->CreateBitmapScaler(&scaler));
    check(scaler->Initialize(source.Get(), std::max(1u, static_cast<UINT>(w * scale)), std::max(1u, static_cast<UINT>(h * scale)), WICBitmapInterpolationModeFant));
    ComPtr<IStream> output; check(CreateStreamOnHGlobal(nullptr, TRUE, &output));
    ComPtr<IWICBitmapEncoder> encoder; check(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder));
    check(encoder->Initialize(output.Get(), WICBitmapEncoderNoCache));
    ComPtr<IWICBitmapFrameEncode> frame; check(encoder->CreateNewFrame(&frame, nullptr)); check(frame->Initialize(nullptr));
    check(frame->WriteSource(scaler.Get(), nullptr)); check(frame->Commit()); check(encoder->Commit());
    STATSTG stat{}; check(output->Stat(&stat, STATFLAG_NONAME));
    if (stat.cbSize.QuadPart > 512 * 1024) throw std::runtime_error("Prepared cover exceeds 512 KiB");
    LARGE_INTEGER zero{}; check(output->Seek(zero, STREAM_SEEK_SET, nullptr));
    std::vector<char> result(static_cast<size_t>(stat.cbSize.QuadPart)); ULONG got = 0;
    check(output->Read(result.data(), static_cast<ULONG>(result.size()), &got));
    if (got != result.size()) throw std::runtime_error("Cover encoding incomplete");
    return result;
}
static std::string bounded_text(const TagLib::String& text) {
    auto s = text.to8Bit(true);
    if (s.size() > 255) { s.resize(255); while (!s.empty() && (static_cast<unsigned char>(s.back()) & 0xc0) == 0x80) s.pop_back(); if (!s.empty() && static_cast<unsigned char>(s.back()) >= 0xc0) s.pop_back(); }
    for (char& c : s) if (static_cast<unsigned char>(c) < 32) c = ' ';
    return s;
}

static std::shared_ptr<const std::vector<Media::SeekPoint>> index_mp3(TagLib::MPEG::File& file, uint64_t duration_ms) {
    using Clock = std::chrono::steady_clock;
    const auto deadline = Clock::now() + std::chrono::milliseconds(500);
    const auto first = file.firstFrameOffset();
    const auto last = file.lastFrameOffset();
    if (first < 0 || last <= first) return {};
    const auto rate = file.audioProperties()->sampleRate();
    auto points = std::make_shared<std::vector<Media::SeekPoint>>();
    uint64_t samples = 0;
    for (auto offset = first; offset <= last;) {
        if (Clock::now() >= deadline) return {};
        TagLib::MPEG::Header frame(&file, offset, false);
        if (!frame.isValid() || frame.layer() != 3 || frame.sampleRate() != rate ||
            frame.frameLength() < 4 || frame.samplesPerFrame() <= 0)
            return {};
        auto time_ms = samples * 1000 / rate;
        if (points->empty() || time_ms - points->back().time_ms >= 100)
            points->push_back({time_ms, static_cast<uint64_t>(offset)});
        if (offset == last) {
            const auto duration = (samples + frame.samplesPerFrame()) * 1000 / rate;
            if (frame.frameLength() > file.length() - offset ||
                duration_ms > duration + 250 || duration > duration_ms + 250) return {};
            return points;
        }
        if (frame.frameLength() > last - offset) return {};
        offset += frame.frameLength();
        samples += frame.samplesPerFrame();
    }
    return {};
}

Media open_media(const std::wstring& path) {
    Media m; m.file = std::make_shared<File>(path);
    auto ext = std::filesystem::path(path).extension().wstring(); for (auto& c : ext) c = towlower(c);
    if (ext != L".mp3" && ext != L".flac") throw std::runtime_error("Only MP3 and FLAC are supported");
    m.format = ext == L".mp3" ? "mp3" : "flac";
    m.title = bounded_text(TagLib::String(utf8(std::filesystem::path(path).stem().wstring()), TagLib::String::UTF8));
    std::vector<char> embedded;
    try {
        TagStream stream(m.file);
        std::unique_ptr<TagLib::File> file;
        if (m.format == "mp3") file = std::make_unique<TagLib::MPEG::File>(&stream, true, TagLib::AudioProperties::Fast);
        else file = std::make_unique<TagLib::FLAC::File>(&stream, true, TagLib::AudioProperties::Fast);
        if (!file->isValid() || !file->audioProperties() || file->audioProperties()->sampleRate() <= 0)
            throw std::runtime_error("Invalid audio container");
        if (auto mp3 = dynamic_cast<TagLib::MPEG::File*>(file.get()); mp3 && mp3->audioProperties()->layer() != 3)
            throw std::runtime_error("Selected container is not MP3 Layer III");
        if (auto tag = file->tag()) {
            auto title = bounded_text(tag->title()); if (!title.empty()) m.title = title;
            m.artist = bounded_text(tag->artist()); m.album = bounded_text(tag->album());
        }
        m.duration_ms = std::max(0, file->audioProperties()->lengthInMilliseconds());
        TagLib::ByteVector data;
        if (auto mp3 = dynamic_cast<TagLib::MPEG::File*>(file.get())) {
            if (auto tag = mp3->ID3v2Tag()) {
                for (auto f : tag->frameList("APIC")) {
                    auto picture = dynamic_cast<TagLib::ID3v2::AttachedPictureFrame*>(f);
                    if (picture && picture->type() == TagLib::ID3v2::AttachedPictureFrame::FrontCover) { data = picture->picture(); break; }
                }
            }
            if (m.duration_ms > 0) {
                // Seek indexing is optional for playback and runs on the existing playback worker.
                try { m.seek_points = index_mp3(*mp3, m.duration_ms); } catch (const std::exception&) {}
            }
        } else if (auto flac = dynamic_cast<TagLib::FLAC::File*>(file.get())) {
            for (auto picture : flac->pictureList()) if (picture->type() == TagLib::FLAC::Picture::FrontCover) { data = picture->data(); break; }
        }
        if (m.format == "flac" && m.duration_ms > 0) {
            try { index_flac(m); } catch (const std::exception&) {}
        }
        if (data.size() <= image_limit) embedded.assign(data.data(), data.data() + data.size());
    } catch (const std::exception& e) {
        // Bounded/corrupt metadata is rejected, never retried with a scanning parser.
        throw std::runtime_error(std::string("Cannot read audio metadata safely: ") + e.what());
    }
    if (!embedded.empty()) { try { m.cover = prepare_cover(embedded); } catch (...) {} }
    if (m.cover.empty()) {
        for (auto name : {L"cover.jpg", L"cover.png", L"folder.jpg", L"folder.png"}) {
            try {
                File cover((std::filesystem::path(path).parent_path() / name).wstring());
                if (cover.size > image_limit) continue;
                std::vector<char> bytes(static_cast<size_t>(cover.size)); size_t done = 0;
                while (done < bytes.size()) { auto n = cover.read(done, bytes.data()+done, bytes.size()-done); if (!n) throw std::runtime_error("Short image"); done += n; }
                m.cover = prepare_cover(bytes); break;
            } catch (...) {}
        }
    }
    if (m.cover.empty()) m.cover = prepare_cover({});
    return m;
}
}
