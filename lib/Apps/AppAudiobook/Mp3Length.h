#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// What an MP3's first frame says about the whole file. Plain C++, no Arduino,
// so it can be tested on a computer.
namespace Mp3Length {
struct Info {
    uint32_t kbps = 0;  // of the first frame (0: no frame found)
    uint32_t ms = 0;    // length of the whole file, from its Xing/Info or VBRI header; 0 when it has none
};

inline uint32_t be32(const uint8_t* p) {
    return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}

// `d`: the first `n` bytes after any ID3v2 tag. `audioBytes`: from there to
// the end of the file. Layer III only.
inline Info read(const uint8_t* d, size_t n, uint32_t audioBytes) {
    static const uint16_t KBPS_1[16] = {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0};
    static const uint16_t KBPS_2[16] = {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0};
    static const uint16_t HZ_1[3] = {44100, 48000, 32000};
    Info info;
    for (size_t i = 0; i + 4 <= n; ++i) {
        const uint8_t* h = d + i;
        if (h[0] != 0xFF || (h[1] & 0xE0) != 0xE0) continue;
        const int version = h[1] >> 3 & 3;  // 3: MPEG-1, 2: MPEG-2, 0: MPEG-2.5
        if (version == 1 || (h[1] >> 1 & 3) != 1) continue;
        const uint32_t kbps = (version == 3 ? KBPS_1 : KBPS_2)[h[2] >> 4];
        if (!kbps || (h[2] >> 2 & 3) == 3) continue;
        const uint32_t hz = HZ_1[h[2] >> 2 & 3] >> (version == 3 ? 0 : version == 2 ? 1 : 2);
        const uint32_t samples = version == 3 ? 1152 : 576;
        const size_t frame = samples / 8 * kbps * 1000 / hz + (h[2] >> 1 & 1);
        // Another frame must follow, or this was only a lookalike.
        if (i + frame + 2 <= n && (h[frame] != 0xFF || (h[frame + 1] & 0xE0) != 0xE0)) continue;
        info.kbps = kbps;

        const bool mono = (h[3] >> 6) == 3;
        const size_t side = version == 3 ? (mono ? 17 : 32) : (mono ? 9 : 17);
        const size_t left = n - i;
        uint32_t frames = 0, bytes = 0;
        const uint8_t* x = h + 4 + side;
        const uint8_t* v = h + 4 + 32;
        if (left >= 4 + side + 16 && (!memcmp(x, "Xing", 4) || !memcmp(x, "Info", 4))) {
            const uint32_t flags = be32(x + 4);
            if (flags & 1) frames = be32(x + 8);
            if (flags & 2) bytes = be32(x + (flags & 1 ? 12 : 8));
        } else if (left >= 4 + 32 + 18 && !memcmp(v, "VBRI", 4)) {
            bytes = be32(v + 10);
            frames = be32(v + 14);
        }
        if (!frames) return info;
        // Joined or cut files keep the header of their first piece: only
        // believe one that describes about this many bytes.
        if (bytes && (bytes > audioBytes + audioBytes / 20 || audioBytes > bytes + bytes / 20 + 200000)) return info;
        const uint64_t ms = uint64_t(frames) * samples * 1000 / hz;
        if (!ms || ms > UINT32_MAX) return info;
        const uint64_t average = uint64_t(audioBytes) * 8 / ms;  // kbps
        if (average >= 6 && average <= 330) info.ms = uint32_t(ms);
        return info;
    }
    return info;
}
}  // namespace Mp3Length
