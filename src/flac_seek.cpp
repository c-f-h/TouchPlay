#include "touchplay.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>

namespace tp {
namespace {
// FLAC metadata and frame layout, RFC 9639 sections 8, 9.1 and 9.3.
using Byte = unsigned char;
struct Frame {
    uint64_t number;
    unsigned samples;
    bool variable;
};

std::optional<Frame> frame_header(const Byte* data, size_t size) {
    if (size < 6 || data[0] != 0xff || (data[1] & 0xfe) != 0xf8) return {};
    unsigned block = data[2] >> 4, rate = data[2] & 15;
    if (!block || rate == 15 || (data[3] >> 4) > 10 || (data[3] & 1)) return {};
    const Byte lead = data[4];
    unsigned count = 1;
    uint64_t number = lead;
    if (lead & 0x80) {
        Byte mask = 0x40;
        while (mask && (lead & mask)) { ++count; mask >>= 1; }
        if (count < 2 || count > 7 || size < 5 + count) return {};
        number = lead & (mask - 1);
        for (unsigned i = 1; i < count; ++i) {
            if ((data[4 + i] & 0xc0) != 0x80) return {};
            number = (number << 6) | (data[4 + i] & 63);
        }
        constexpr uint64_t minimum[] = {0, 0, 128, 2048, 65536, 2097152, 67108864, 2147483648};
        if (number < minimum[count]) return {};
    }
    unsigned header = 4 + count, samples = 0;
    unsigned extra = block == 6 ? 1 : block == 7 ? 2 : 0;
    unsigned rate_extra = rate == 12 ? 1 : (rate == 13 || rate == 14) ? 2 : 0;
    if (size <= header + extra + rate_extra) return {};
    if (block == 1) samples = 192;
    else if (block <= 5) samples = 576u << (block - 2);
    else if (block == 6) samples = data[header] + 1;
    else if (block == 7) samples = (data[header] << 8) + data[header + 1] + 1;
    else samples = 256u << (block - 8);
    header += extra + rate_extra;
    unsigned crc = 0;
    for (unsigned i = 0; i <= header; ++i) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; ++bit) crc = ((crc << 1) ^ ((crc & 0x80) ? 7 : 0)) & 0xff;
    }
    if (crc || samples > 65535) return {};
    return Frame{number, samples, (data[1] & 1) != 0};
}

constexpr auto crc_table = [] {
    std::array<uint16_t, 256> table{};
    for (unsigned i = 0; i < table.size(); ++i) {
        unsigned crc = i << 8;
        for (int bit = 0; bit < 8; ++bit) crc = ((crc << 1) ^ ((crc & 0x8000) ? 0x8005 : 0)) & 0xffff;
        table[i] = static_cast<uint16_t>(crc);
    }
    return table;
}();
}

void index_flac(Media& media) {
    using Clock = std::chrono::steady_clock;
    const auto deadline = Clock::now() + std::chrono::milliseconds(600);
    auto& file = *media.file;
    std::array<Byte, 42> info{};
    if (file.read(0, reinterpret_cast<char*>(info.data()), info.size()) != info.size() ||
        std::memcmp(info.data(), "fLaC", 4) || (info[4] & 127) != 0 ||
        info[5] != 0 || info[6] != 0 || info[7] != 34) return;
    const unsigned rate = (info[18] << 12) | (info[19] << 4) | (info[20] >> 4);
    uint64_t total = info[21] & 15;
    for (unsigned i = 22; i < 26; ++i) total = (total << 8) | info[i];
    if (!rate || !total || (total * 1000 + rate / 2) / rate != media.duration_ms) return;

    auto offset = static_cast<uint64_t>(info.size());
    bool last = (info[4] & 128) != 0;
    for (unsigned blocks = 0; !last; ++blocks) {
        std::array<Byte, 4> header{};
        if (blocks == 256 || file.read(offset, reinterpret_cast<char*>(header.data()), header.size()) != header.size()) return;
        auto length = (header[1] << 16) | (header[2] << 8) | header[3];
        last = (header[0] & 128) != 0;
        offset += header.size() + length;
    }
    if (offset >= file.size) return;

    auto points = std::make_shared<std::vector<Media::SeekPoint>>();
    std::array<Byte, 65536> bytes{};
    constexpr size_t lookahead = 16;
    std::optional<Frame> previous;
    uint64_t samples = 0, frames = 0, previous_offset = 0;
    uint16_t crc = 0;
    while (offset < file.size) {
        if (Clock::now() >= deadline) return;
        const auto got = file.read(offset, reinterpret_cast<char*>(bytes.data()), bytes.size());
        if (!got || (offset + got < file.size && got <= lookahead)) return;
        const auto count = offset + got == file.size ? got : got - lookahead;
        for (size_t i = 0; i < count; ++i) {
            if (bytes[i] == 0xff && (!previous || (crc == 0 && offset + i - previous_offset >= 8))) {
                auto next = frame_header(bytes.data() + i, got - i);
                if (next && (!previous || next->variable == previous->variable) &&
                    (next->variable ? samples : frames) == next->number) {
                    auto time = samples * 1000 / rate;
                    if (points->empty() || time - points->back().time_ms >= 100) points->push_back({time, offset + i});
                    previous = next;
                    previous_offset = offset + i;
                    samples += next->samples;
                    ++frames;
                    if (samples > total) return;
                }
            }
            if (!previous) return;
            crc = static_cast<uint16_t>((crc << 8) ^ crc_table[(crc >> 8) ^ bytes[i]]);
        }
        offset += count;
    }
    if (crc != 0 || samples != total || points->empty()) return;

    // Send STREAMINFO before the selected frames. The full-file sample count
    // and MD5 do not describe this suffix. A metadata padding block keeps even
    // highly compressed tails above the Touch's decoder input threshold.
    info[4] = 0;
    info[21] &= 0xf0;
    std::fill(info.begin() + 22, info.end(), Byte{0});
    auto header = reinterpret_cast<const char*>(info.data());
    media.seek_header.assign(header, header + info.size());
    media.seek_header.insert(media.seek_header.end(), {static_cast<char>(0x81), 0, 16, 0});
    media.seek_header.resize(media.seek_header.size() + 4096, 0);
    media.seek_points = std::move(points);
}
}
