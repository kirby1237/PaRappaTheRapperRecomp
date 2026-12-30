/* PSP remixes: builds stage 1-5 music at boot from the player's own PSP game
 * image (voices) and DLC folder (remixes), and serves it in place of the
 * disc's XA audio. Nothing is written to disk and the disc image is untouched. */
#include "mod_plugins.h"
#include "mod_runtime.h"
#include "at3/at3_decoders.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

using Bytes = std::vector<uint8_t>;
using Pcm = std::vector<int16_t>;

constexpr int kDelay = 1093;   /* ATRAC3 start-up delay, samples at 44.1 kHz */
constexpr int kStages = 5;
/* SCUS-94183 XA files. The disc has no S4: DLC stages 4 and 5 are S5 and S6. */
constexpr uint32_t kStart[kStages] = {124122, 111055, 93968, 74117, 50206};
constexpr uint32_t kCount[kStages] = {12016, 9880, 11792, 11416, 14104};
/* XA channel -> PSP voice version. -1 keeps the disc's audio. */
constexpr int kVoiceForChannel[8] = {-1, 0, 1, 2, -1, -1, 1, 2};

Bytes g_track[kStages][3];     /* encoded XA sound groups, 2304 per sector */

uint32_t le32(const uint8_t* p) {
    return p[0] | (p[1] << 8) | (p[2] << 16) | (uint32_t(p[3]) << 24);
}

/* Part sizes from a PPST header; empty when it is not one. */
std::vector<uint32_t> part_sizes(const uint8_t* head) {
    std::vector<uint32_t> sizes;
    if (std::memcmp(head, "PPST", 4)) return sizes;
    for (size_t off = 0xA0; off < 0x7F8 && le32(head + off + 4); off += 8) {
        if (le32(head + off + 4) > 16u << 20 || sizes.size() == 16) return {};
        sizes.push_back(le32(head + off + 4));
    }
    return sizes;
}

size_t ppst_length(const std::vector<uint32_t>& sizes) {
    const uint32_t biggest = *std::max_element(sizes.begin(), sizes.end());
    return 0x800 + size_t(0x4000) * sizes.size() * ((biggest + 0x3FFF) / 0x4000);
}

/* Parts are interleaved in 0x4000 byte turns after the 0x800 byte header. */
Bytes ppst_part(const Bytes& data, const std::vector<uint32_t>& sizes, size_t index) {
    Bytes out;
    out.reserve(sizes[index]);
    const size_t stride = 0x4000 * sizes.size();
    for (size_t p = 0x800 + 0x4000 * index; p < data.size() && out.size() < sizes[index]; p += stride) {
        const size_t n = std::min({size_t(0x4000), data.size() - p, size_t(sizes[index]) - out.size()});
        out.insert(out.end(), data.begin() + p, data.begin() + p + n);
    }
    return out;
}

/* ATRAC3 in a RIFF wrapper -> mono float at 44.1 kHz. */
bool decode_at3(const Bytes& riff, std::vector<float>& mono) {
    if (riff.size() < 12 || std::memcmp(riff.data(), "RIFF", 4)) return false;
    const uint8_t* fmt = nullptr;
    const uint8_t* data = nullptr;
    size_t fmt_size = 0, data_size = 0;
    for (size_t p = 12; p + 8 <= riff.size();) {
        const size_t size = le32(&riff[p + 4]);
        const size_t have = std::min(size, riff.size() - p - 8);
        if (!std::memcmp(&riff[p], "fmt ", 4)) { fmt = &riff[p + 8]; fmt_size = have; }
        if (!std::memcmp(&riff[p], "data", 4)) { data = &riff[p + 8]; data_size = have; }
        p += 8 + size + (size & 1);
    }
    if (!fmt || !data || fmt_size < 32 || (fmt[0] | (fmt[1] << 8)) != 0x270) return false;
    const int channels = fmt[2];
    int align = fmt[12] | (fmt[13] << 8);
    if (channels < 1 || channels > 2 || align <= 0) return false;
    ATRAC3Context* ctx = atrac3_alloc(channels, &align, fmt + 18, 14);
    if (!ctx) return false;
    std::vector<float> left(4096), right(4096);
    float* out[2] = {left.data(), right.data()};
    for (size_t p = 0; p + align <= data_size; p += align) {
        int samples = 0;
        if (atrac3_decode_frame(ctx, out, &samples, data + p, align) < 0 || samples <= 0) {
            mono.insert(mono.end(), 1024, 0.0f);   /* keep time on a bad frame */
            continue;
        }
        for (int i = 0; i < samples; ++i)
            mono.push_back(channels == 2 ? (left[i] + right[i]) * 0.5f : left[i]);
    }
    atrac3_free(ctx);
    return mono.size() > kDelay;
}

/* Voice over remix, 44.1 kHz -> 37.8 kHz (ratio 6/7) with a windowed sinc. */
Pcm mix(const std::vector<float>& voice, const std::vector<float>& music) {
    constexpr int kHalf = 16;
    const double pi = 3.14159265358979323846;
    float taps[6][kHalf * 2];
    for (int phase = 0; phase < 6; ++phase) {
        double sum = 0;
        for (int t = 0; t < kHalf * 2; ++t) {
            const double x = t - (kHalf - 1) - phase / 6.0;
            const double sinc = x == 0 ? 1.0 : std::sin(pi * x * 6 / 7) / (pi * x * 6 / 7);
            taps[phase][t] = float(sinc * (0.5 + 0.5 * std::cos(pi * x / kHalf)));
            sum += taps[phase][t];
        }
        for (int t = 0; t < kHalf * 2; ++t) taps[phase][t] = float(taps[phase][t] / sum);
    }
    const size_t length = std::max(voice.size(), music.size()) - kDelay;
    std::vector<float> in(length + kHalf * 2, 0.0f);
    for (size_t i = 0; i < length; ++i) {
        const float v = i + kDelay < voice.size() ? voice[i + kDelay] : 0.0f;
        const float m = i + kDelay < music.size() ? music[i + kDelay] : 0.0f;
        in[i + kHalf - 1] = -(v + m) * 0.8f;   /* this decoder inverts polarity */
    }
    Pcm out(length * 6 / 7);
    for (size_t i = 0; i < out.size(); ++i) {
        const size_t pos = i * 7 / 6;
        const float* f = taps[(i * 7) % 6];
        float s = 0;
        for (int t = 0; t < kHalf * 2; ++t) s += in[pos + t] * f[t];
        out[i] = int16_t(std::max(-32768.0f, std::min(32767.0f, s * 32768.0f)));
    }
    return out;
}

/* One 4-bit XA sound unit of 28 samples; returns its parameter byte. */
uint8_t encode_unit(const int16_t* in, int hist[2], uint8_t nibbles[28]) {
    static const int f0[4] = {0, 60, 115, 98}, f1[4] = {0, 0, -52, -55};
    int filter = 0, peak = 1 << 30;
    for (int f = 0; f < 4; ++f) {
        int p1 = hist[0], p2 = hist[1], worst = 0;
        for (int i = 0; i < 28; ++i) {
            worst = std::max(worst, std::abs(in[i] - ((p1 * f0[f] + p2 * f1[f] + 32) >> 6)));
            p2 = p1;
            p1 = in[i];
        }
        if (worst < peak) { peak = worst; filter = f; }
    }
    int shift = 12;
    while (shift > 0 && (7 << (12 - shift)) < peak) --shift;
    int64_t best = -1;
    int best_shift = shift, best_h1 = 0, best_h2 = 0;
    for (int sh = shift; sh <= std::min(shift + 1, 12); ++sh) {
        const int step = 1 << (12 - sh);
        int h1 = hist[0], h2 = hist[1];
        int64_t error = 0;
        uint8_t trial[28];
        for (int i = 0; i < 28; ++i) {
            const int pred = (h1 * f0[filter] + h2 * f1[filter] + 32) >> 6;
            const int d = in[i] - pred + (step >> 1);
            int n = d >= 0 ? d / step : -((step - 1 - d) / step);
            n = std::max(-8, std::min(7, n));
            const int out = std::max(-32768, std::min(32767, n * step + pred));
            error += int64_t(in[i] - out) * (in[i] - out);
            trial[i] = uint8_t(n & 15);
            h2 = h1;
            h1 = out;
        }
        if (best < 0 || error < best) {
            best = error; best_shift = sh; best_h1 = h1; best_h2 = h2;
            std::memcpy(nibbles, trial, 28);
        }
    }
    hist[0] = best_h1;
    hist[1] = best_h2;
    return uint8_t(best_shift | (filter << 4));
}

/* Mono PCM -> the 18 sound groups (2304 bytes) of each XA sector. */
Bytes encode_xa(const Pcm& pcm, size_t sectors) {
    Bytes out(sectors * 2304, 0);
    int hist[2] = {0, 0};
    size_t pos = 0;
    for (size_t g = 0; g < sectors * 18; ++g) {
        uint8_t* group = &out[g * 128];
        for (int unit = 0; unit < 8; ++unit, pos += 28) {
            int16_t in[28] = {};
            if (pos < pcm.size())
                std::memcpy(in, &pcm[pos], std::min<size_t>(28, pcm.size() - pos) * 2);
            uint8_t nibbles[28];
            const uint8_t param = encode_unit(in, hist, nibbles);
            group[unit < 4 ? unit : unit + 4] = param;
            group[unit < 4 ? unit + 4 : unit + 8] = param;
            for (int i = 0; i < 28; ++i)
                group[16 + i * 4 + unit / 2] |= uint8_t(nibbles[i] << (4 * (unit & 1)));
        }
    }
    return out;
}

Bytes read_file(const std::filesystem::path& path) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) return {};
    const std::streamoff size = f.tellg();
    if (size <= 0 || size > (64 << 20)) return {};
    Bytes data(static_cast<size_t>(size));
    f.seekg(0);
    f.read(reinterpret_cast<char*>(data.data()), size);
    return f ? data : Bytes{};
}

struct Stream { uint64_t offset; std::vector<uint32_t> sizes; };

/* Voice streams (three or more parts) on the sector boundaries of the image. */
std::vector<Stream> find_streams(std::ifstream& iso) {
    std::vector<Stream> found;
    Bytes chunk(1 << 20);
    for (uint64_t base = 0;; base += chunk.size()) {
        iso.clear();
        iso.seekg(static_cast<std::streamoff>(base));
        iso.read(reinterpret_cast<char*>(chunk.data()), chunk.size());
        const size_t got = static_cast<size_t>(iso.gcount());
        for (size_t p = 0; p + 2048 <= got; p += 2048) {
            if (std::memcmp(&chunk[p], "PPST", 4)) continue;
            uint8_t head[0x800];
            iso.clear();
            iso.seekg(static_cast<std::streamoff>(base + p));
            if (!iso.read(reinterpret_cast<char*>(head), sizeof head)) continue;
            auto sizes = part_sizes(head);
            if (sizes.size() >= 3) found.push_back({base + p, sizes});
        }
        if (got < chunk.size()) return found;
    }
}

void build_stage(int stage, int version, const std::filesystem::path& dlc,
                 std::ifstream& iso, const std::vector<Stream>& streams) {
    char name[32];
    std::snprintf(name, sizeof name, "ST%dVER0%d.BIN", stage + 1, version);
    Bytes remix = read_file(dlc / name);
    if (remix.empty()) remix = read_file(dlc / "UCUS98702MUSIC" / name);
    const auto remix_sizes = remix.size() > 0x800 ? part_sizes(remix.data()) : std::vector<uint32_t>{};
    if (remix_sizes.empty()) {
        std::printf("parappa remixes: %s not found or not a remix file; stage %d unchanged\n", name, stage + 1);
        return;
    }
    /* A stage's voice stream is as long as its remixes. */
    const Stream* voice = nullptr;
    for (const Stream& s : streams) {
        const int64_t diff = int64_t(s.sizes[0]) - int64_t(remix_sizes[0]);
        if (std::llabs(diff) * 200 <= remix_sizes[0]) { voice = &s; break; }
    }
    std::vector<float> music;
    if (!voice || !decode_at3(ppst_part(remix, remix_sizes, 0), music)) {
        std::printf("parappa remixes: no usable audio for stage %d; unchanged\n", stage + 1);
        return;
    }
    Bytes packed(ppst_length(voice->sizes));
    iso.clear();
    iso.seekg(static_cast<std::streamoff>(voice->offset));
    iso.read(reinterpret_cast<char*>(packed.data()), packed.size());
    packed.resize(static_cast<size_t>(iso.gcount()));
    Bytes tracks[3];
    for (int v = 0; v < 3; ++v) {
        std::vector<float> spoken;
        if (!decode_at3(ppst_part(packed, voice->sizes, v), spoken)) {
            std::printf("parappa remixes: could not decode the voices for stage %d; unchanged\n", stage + 1);
            return;
        }
        tracks[v] = encode_xa(mix(spoken, music), kCount[stage] / 8);
    }
    for (int v = 0; v < 3; ++v) g_track[stage][v] = std::move(tracks[v]);
    std::printf("parappa remixes: stage %d ready (remix %d)\n", stage + 1, version);
}

void activate_remixes(void) {
    for (auto& stage : g_track)
        for (auto& track : stage) track.clear();
    char game[4096] = {}, folder[4096] = {}, choice[8] = "1";
    if (!psx_mod_current_resource_path("psp_game", game, sizeof game) ||
        !psx_mod_current_resource_path("psp_dlc", folder, sizeof folder)) {
        std::printf("parappa remixes: choose your PSP game and DLC folder in the Mods menu\n");
        return;
    }
    (void)psx_mod_option_value("parappa.music.psp-dlc", "remixes", "stage1", choice, sizeof choice);
    try {
        std::ifstream iso(std::filesystem::u8path(game), std::ios::binary);
        const auto streams = iso ? find_streams(iso) : std::vector<Stream>{};
        if (streams.empty()) {
            std::printf("parappa remixes: no PSP PaRappa voices found in the chosen .iso\n");
            return;
        }
        const auto dlc = std::filesystem::u8path(folder);
        for (int stage = 0; stage < kStages; ++stage) {
            const int version = stage == 0 && choice[0] >= '1' && choice[0] <= '4' ? choice[0] - '0' : 1;
            build_stage(stage, version, dlc, iso, streams);
        }
    } catch (const std::exception& e) {
        std::printf("parappa remixes: %s\n", e.what());
    }
    std::fflush(stdout);
}

PSX_MOD_CONSTRUCTOR(parappa_register_remixes) {
    (void)psx_mod_register_activation_plugin("parappa.psp-remixes", activate_remixes);
}

}  // namespace

/* Stands in for the runtime's sector patch in iso_reader_c.cpp (see
 * CMakeLists.txt): normal mod patches first, then the converted audio. */
extern "C" void parappa_patch_disc_sector(uint32_t lba, int raw_sector,
                                          uint8_t* bytes, uint32_t size) {
    mod_runtime_patch_disc_sector(lba, raw_sector, bytes, size);
    if (!raw_sector || size < 2352 || !(bytes[18] & 0x04) || bytes[16] != 1) return;
    for (int stage = 0; stage < kStages; ++stage) {
        if (lba < kStart[stage] || lba >= kStart[stage] + kCount[stage]) continue;
        const uint32_t rel = lba - kStart[stage];
        const uint32_t channel = rel % 8;
        const int voice = kVoiceForChannel[channel];
        if (voice < 0 || bytes[17] != channel) return;
        const Bytes& track = g_track[stage][voice];
        const size_t at = size_t(rel / 8) * 2304;
        if (at + 2304 <= track.size()) std::memcpy(bytes + 24, &track[at], 2304);
        return;
    }
}
