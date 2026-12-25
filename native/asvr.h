// Seekable hybrid-resolution ERA5 replay container (`ASVR` v2) reader for -nostdlib++.
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "inflate.h"

static constexpr int ASVR_MAP_LAYERS = 0; // RGBA8: low, mid, high, sqrt(lwp)
static constexpr int ASVR_MAP_STATE  = 1; // RGBA8: sqrt(iwp), sqrt(cape/4000), u_low, v_low
static constexpr int ASVR_MAP_SEM    = 2; // RGBA8: closed, open, streets, conv_mid
static constexpr int ASVR_MAP_VERT   = 3; // RGBA8: lowBase/3km, lowTop/4.5km, conn, cirrus
static constexpr int ASVR_MAP_AUX    = 4; // RGBA8: u_high, v_high, surface_rh, sqrt(rain)
static constexpr int ASVR_MAP_THERMO = 5; // RGBA8: t2m, rh_upper, t_upper, mslp_anom
static constexpr int ASVR_MAP_FLOW   = 6; // Reserved for offline optical flow vectors
static constexpr int ASVR_MAX_MAPS   = 8;

#pragma pack(push, 1)
struct AsvrHeader {
    char magic[4];         // "ASVR"
    uint32_t version;      // 2
    uint32_t flags;        // bit0: periodic loop
    uint32_t codec;        // 0 = raw, 1 = zlib (RFC 1950), 2 = channel-planar Paeth + zlib
    uint32_t frameCount;   // >= 1
    uint32_t dtSeconds;    // e.g. 21600 (6h), 10800 (3h), 3600 (1h)
    uint32_t mapCount;     // 4..8
    uint32_t reserved0;
    double epochStartUT;   // UT seconds corresponding to frame 0
    double periodSeconds;  // total loop duration in seconds (frameCount * dtSeconds if periodic)
    uint64_t indexOffset;  // file byte offset of AsvrFrameEntry[frameCount]
    uint64_t reserved1;
};

struct AsvrMapDesc {
    uint32_t mapId;        // ASVR_MAP_*
    uint16_t width;
    uint16_t height;
    uint32_t format;       // 0 = RGBA8_UNORM
    uint32_t reserved;
};

struct AsvrFrameEntry {
    uint64_t dataOffset;
    uint32_t compressedBytes;
    uint32_t rawBytes;
    uint32_t stormCount;
    uint32_t stormFlags;
    uint32_t reserved[2];
    float storms[8][8];    // [0..2]=geo center, [3]=peak wind, [4..6]=shear axis, [7]=eye radius km
};
#pragma pack(pop)

static_assert(sizeof(AsvrHeader) == 64, "AsvrHeader must be 64 bytes");
static_assert(sizeof(AsvrMapDesc) == 16, "AsvrMapDesc must be 16 bytes");
static_assert(sizeof(AsvrFrameEntry) == 288, "AsvrFrameEntry must be 288 bytes");

struct AsvrStream {
    FILE* file = nullptr;
    AsvrHeader header = {};
    AsvrMapDesc maps[ASVR_MAX_MAPS] = {};
    size_t mapOffsets[ASVR_MAX_MAPS] = {};
    int mapIndexById[ASVR_MAX_MAPS] = {};
    size_t frameRawBytes = 0;
    AsvrFrameEntry* index = nullptr;
    uint8_t* compScratch = nullptr;
    size_t compScratchCap = 0;
    uint8_t* planarScratch = nullptr;
    size_t planarScratchCap = 0;

    void close() {
        if (file) { fclose(file); file = nullptr; }
        if (index) { free(index); index = nullptr; }
        if (compScratch) { free(compScratch); compScratch = nullptr; }
        compScratchCap = 0;
        if (planarScratch) { free(planarScratch); planarScratch = nullptr; }
        planarScratchCap = 0;
        header = {};
        frameRawBytes = 0;
        for (int i = 0; i < ASVR_MAX_MAPS; ++i) mapIndexById[i] = -1;
    }
    ~AsvrStream() { close(); }

    static bool isV2File(const char* utf8Path) {
        if (!utf8Path || !utf8Path[0]) return false;
        wchar_t wpath[1024] = {};
        int n = MultiByteToWideChar(CP_UTF8, 0, utf8Path, -1, wpath, 1024);
        if (n <= 0) n = MultiByteToWideChar(CP_ACP, 0, utf8Path, -1, wpath, 1024);
        if (n <= 0) return false;
        FILE* f = _wfopen(wpath, L"rb");
        if (!f) return false;
        char hdr[8] = {};
        size_t got = fread(hdr, 1, 8, f);
        fclose(f);
        if (got < 8) return false;
        uint32_t ver = 0;
        memcpy(&ver, hdr + 4, 4);
        return memcmp(hdr, "ASVR", 4) == 0 && ver == 2;
    }

    bool open(const char* utf8Path) {
        close();
        if (!utf8Path || !utf8Path[0]) return false;
        wchar_t wpath[1024] = {};
        int wn = MultiByteToWideChar(CP_UTF8, 0, utf8Path, -1, wpath, 1024);
        if (wn <= 0) wn = MultiByteToWideChar(CP_ACP, 0, utf8Path, -1, wpath, 1024);
        if (wn <= 0) return false;
        FILE* f = _wfopen(wpath, L"rb");
        if (!f) return false;

        if (fread(&header, sizeof header, 1, f) != 1) { fclose(f); return false; }
        if (memcmp(header.magic, "ASVR", 4) != 0 || header.version != 2 ||
            header.codec > 2 || header.frameCount == 0 || header.frameCount > 200000 ||
            header.dtSeconds == 0 || header.mapCount < 4 || header.mapCount > ASVR_MAX_MAPS) {
            fclose(f);
            return false;
        }
        for (int i = 0; i < ASVR_MAX_MAPS; ++i) mapIndexById[i] = -1;
        size_t off = 0;
        for (uint32_t i = 0; i < header.mapCount; ++i) {
            if (fread(&maps[i], sizeof(AsvrMapDesc), 1, f) != 1) { fclose(f); return false; }
            if (maps[i].mapId >= ASVR_MAX_MAPS || maps[i].format != 0 ||
                maps[i].width < 8 || maps[i].height < 4 ||
                maps[i].width > 4096 || maps[i].height > 2048) {
                fclose(f);
                return false;
            }
            if (mapIndexById[maps[i].mapId] >= 0) { fclose(f); return false; }
            mapIndexById[maps[i].mapId] = (int)i;
            mapOffsets[i] = off;
            off += size_t(maps[i].width) * size_t(maps[i].height) * 4;
        }
        if (mapIndexById[ASVR_MAP_LAYERS] < 0 || mapIndexById[ASVR_MAP_STATE] < 0 ||
            mapIndexById[ASVR_MAP_SEM] < 0 || mapIndexById[ASVR_MAP_VERT] < 0) {
            fclose(f);
            return false;
        }
        frameRawBytes = off;

        index = (AsvrFrameEntry*)malloc(sizeof(AsvrFrameEntry) * header.frameCount);
        if (!index) { fclose(f); return false; }
        if (_fseeki64(f, (int64_t)header.indexOffset, SEEK_SET) != 0) { close(); fclose(f); return false; }
        if (fread(index, sizeof(AsvrFrameEntry), header.frameCount, f) != header.frameCount) {
            fclose(f);
            file = nullptr;
            close();
            return false;
        }
        size_t maxComp = 0;
        for (uint32_t i = 0; i < header.frameCount; ++i) {
            if (index[i].rawBytes != frameRawBytes || index[i].stormCount > 8) {
                fclose(f);
                file = nullptr;
                close();
                return false;
            }
            if (index[i].compressedBytes > maxComp) maxComp = index[i].compressedBytes;
        }
        if ((header.codec == 1 || header.codec == 2) && maxComp > 0) {
            compScratch = (uint8_t*)malloc(maxComp);
            if (!compScratch) { fclose(f); file = nullptr; close(); return false; }
            compScratchCap = maxComp;
        }
        if (header.codec == 2 && frameRawBytes > 0) {
            planarScratch = (uint8_t*)malloc(frameRawBytes);
            if (!planarScratch) { fclose(f); file = nullptr; close(); return false; }
            planarScratchCap = frameRawBytes;
        }
        file = f;
        return true;
    }

    const AsvrMapDesc* findMap(int mapId) const {
        if (mapId < 0 || mapId >= ASVR_MAX_MAPS) return nullptr;
        int idx = mapIndexById[mapId];
        return idx >= 0 ? &maps[idx] : nullptr;
    }

    size_t mapOffset(int mapId) const {
        if (mapId < 0 || mapId >= ASVR_MAX_MAPS) return 0;
        int idx = mapIndexById[mapId];
        return idx >= 0 ? mapOffsets[idx] : 0;
    }

    bool readFrame(uint32_t idx, uint8_t* dst, size_t dstCap) {
        if (!file || !index || idx >= header.frameCount || dstCap < frameRawBytes) return false;
        const AsvrFrameEntry& e = index[idx];
        if (_fseeki64(file, (int64_t)e.dataOffset, SEEK_SET) != 0) return false;
        if (header.codec == 0) {
            return e.compressedBytes == frameRawBytes && fread(dst, 1, frameRawBytes, file) == frameRawBytes;
        }
        if (e.compressedBytes > compScratchCap) return false;
        if (fread(compScratch, 1, e.compressedBytes, file) != e.compressedBytes) return false;
        size_t decoded = 0;
        if (header.codec == 1) {
            return asvc_zlib::inflateZlib(compScratch, e.compressedBytes, dst, frameRawBytes, &decoded) &&
                   decoded == frameRawBytes;
        }
        // codec == 2: channel-planar PNG Paeth filter + RFC-1950 zlib
        if (!planarScratch || planarScratchCap < frameRawBytes) return false;
        if (!asvc_zlib::inflateZlib(compScratch, e.compressedBytes, planarScratch, frameRawBytes, &decoded) ||
            decoded != frameRawBytes)
            return false;
        for (uint32_t m = 0; m < header.mapCount; ++m) {
            const uint32_t w = maps[m].width;
            const uint32_t h = maps[m].height;
            const size_t nPx = size_t(w) * size_t(h);
            const size_t mOff = mapOffsets[m];
            uint8_t* out = dst + mOff;
            for (int c = 0; c < 4; ++c) {
                const uint8_t* src = planarScratch + mOff + size_t(c) * nPx;
                for (uint32_t y = 0; y < h; ++y) {
                    const size_t row = size_t(y) * w;
                    for (uint32_t x = 0; x < w; ++x) {
                        const int a = (x > 0) ? (int)out[(row + x - 1) * 4 + c] : 0;
                        const int b = (y > 0) ? (int)out[(row - w + x) * 4 + c] : 0;
                        const int ul = (x > 0 && y > 0) ? (int)out[(row - w + x - 1) * 4 + c] : 0;
                        const int p = a + b - ul;
                        const int pa = p > a ? p - a : a - p;
                        const int pb = p > b ? p - b : b - p;
                        const int pc = p > ul ? p - ul : ul - p;
                        const int pred = (pa <= pb && pa <= pc) ? a : ((pb <= pc) ? b : ul);
                        out[(row + x) * 4 + c] = (uint8_t)((src[row + x] + pred) & 0xFF);
                    }
                }
            }
        }
        return true;
    }

    void resolveTime(double ut, uint32_t& k0, uint32_t& k1, float& blend) const {
        if (header.frameCount <= 1 || header.dtSeconds == 0) {
            k0 = k1 = 0;
            blend = 0.f;
            return;
        }
        double rel = ut - header.epochStartUT;
        double dt = (double)header.dtSeconds;
        bool periodic = (header.flags & 1u) != 0;
        if (periodic) {
            double period = header.periodSeconds > 0.0 ? header.periodSeconds : dt * (double)header.frameCount;
            double m = fmod(rel, period);
            if (m < 0.0) m += period;
            double f = m / dt;
            uint32_t i0 = uint32_t(floor(f)) % header.frameCount;
            uint32_t i1 = (i0 + 1u) % header.frameCount;
            k0 = i0;
            k1 = i1;
            blend = float(f - floor(f));
        } else {
            double maxT = dt * (double)(header.frameCount - 1u);
            if (rel <= 0.0) { k0 = k1 = 0; blend = 0.f; return; }
            if (rel >= maxT) { k0 = k1 = header.frameCount - 1u; blend = 0.f; return; }
            double f = rel / dt;
            k0 = uint32_t(floor(f));
            k1 = k0 + 1u;
            blend = float(f - floor(f));
        }
    }
};
