// Minimal pure-C RFC 1950 (zlib) / RFC 1951 (DEFLATE) inflater for -nostdlib++ builds.
// Zero external dependencies. Supports stored, fixed-Huffman, and dynamic-Huffman blocks.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>

namespace asvc_zlib {

struct BitReader {
    const uint8_t* src;
    size_t len, pos;
    uint32_t buf;
    int bits;

    bool ensure(int n) {
        while (bits < n) {
            if (pos >= len) return false;
            buf |= uint32_t(src[pos++]) << bits;
            bits += 8;
        }
        return true;
    }
    uint32_t take(int n) {
        uint32_t v = buf & ((1u << n) - 1u);
        buf >>= n;
        bits -= n;
        return v;
    }
    bool readBits(int n, uint32_t& out) {
        if (!n) { out = 0; return true; }
        if (!ensure(n)) return false;
        out = take(n);
        return true;
    }
    void alignByte() {
        int drop = bits & 7;
        buf >>= drop;
        bits -= drop;
    }
};

struct Huffman {
    static constexpr int MAX_BITS = 15;
    int counts[MAX_BITS + 1];
    int symbols[288];

    bool build(const int* lengths, int num) {
        memset(counts, 0, sizeof counts);
        for (int i = 0; i < num; ++i) {
            if (lengths[i] < 0 || lengths[i] > MAX_BITS) return false;
            counts[lengths[i]]++;
        }
        if (counts[0] == num) return true;
        int left = 1;
        for (int len = 1; len <= MAX_BITS; ++len) {
            left <<= 1;
            left -= counts[len];
            if (left < 0) return false;
        }
        int offsets[MAX_BITS + 1];
        offsets[1] = 0;
        for (int len = 1; len < MAX_BITS; ++len)
            offsets[len + 1] = offsets[len] + counts[len];
        for (int sym = 0; sym < num; ++sym) {
            int l = lengths[sym];
            if (l != 0) symbols[offsets[l]++] = sym;
        }
        return true;
    }

    int decode(BitReader& br) const {
        int code = 0, first = 0, index = 0;
        for (int len = 1; len <= MAX_BITS; ++len) {
            uint32_t bit = 0;
            if (!br.readBits(1, bit)) return -1;
            code |= int(bit);
            int c = counts[len];
            if (code - c < first) return symbols[index + (code - first)];
            index += c;
            first += c;
            first <<= 1;
            code <<= 1;
        }
        return -1;
    }
};

inline bool decodeCodes(BitReader& br, const Huffman& litlen, const Huffman& dist,
                        uint8_t* dst, size_t dstCap, size_t& outPos) {
    static const uint16_t lenBase[29] = {
        3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258
    };
    static const uint8_t lenExtra[29] = {
        0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0
    };
    static const uint16_t distBase[30] = {
        1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,
        1025,1537,2049,3073,4097,6145,8193,12289,16385,24577
    };
    static const uint8_t distExtra[30] = {
        0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13
    };
    for (;;) {
        int sym = litlen.decode(br);
        if (sym < 0) return false;
        if (sym < 256) {
            if (outPos >= dstCap) return false;
            dst[outPos++] = uint8_t(sym);
        } else if (sym == 256) {
            return true;
        } else {
            int li = sym - 257;
            if (li < 0 || li >= 29) return false;
            uint32_t ex = 0;
            if (!br.readBits(lenExtra[li], ex)) return false;
            size_t matchLen = size_t(lenBase[li]) + ex;
            int ds = dist.decode(br);
            if (ds < 0 || ds >= 30) return false;
            uint32_t dex = 0;
            if (!br.readBits(distExtra[ds], dex)) return false;
            size_t distance = size_t(distBase[ds]) + dex;
            if (distance == 0 || distance > outPos || outPos + matchLen > dstCap) return false;
            for (size_t i = 0; i < matchLen; ++i) {
                dst[outPos] = dst[outPos - distance];
                ++outPos;
            }
        }
    }
}

inline uint32_t adler32(const uint8_t* data, size_t len) {
    uint32_t s1 = 1, s2 = 0;
    const uint32_t MOD = 65521;
    size_t i = 0;
    while (i < len) {
        size_t chunk = len - i;
        if (chunk > 5552) chunk = 5552;
        for (size_t j = 0; j < chunk; ++j) {
            s1 += data[i + j];
            s2 += s1;
        }
        s1 %= MOD;
        s2 %= MOD;
        i += chunk;
    }
    return (s2 << 16) | s1;
}

inline bool inflateZlib(const uint8_t* src, size_t srcLen, uint8_t* dst, size_t dstCap, size_t* outLen=nullptr) {
    if (!src || !dst || srcLen < 6) return false;
    uint8_t cmf = src[0], flg = src[1];
    if ((cmf & 0x0F) != 8) return false;            // DEFLATE method
    if (((uint16_t(cmf) << 8) | flg) % 31 != 0) return false;
    if (flg & 0x20) return false;                   // preset dictionary unsupported

    BitReader br = { src + 2, srcLen - 2, 0, 0, 0 };
    size_t outPos = 0;
    uint32_t bfinal = 0;

    static const uint8_t codeOrder[19] = { 16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15 };
    do {
        uint32_t btype = 0;
        if (!br.readBits(1, bfinal) || !br.readBits(2, btype)) return false;
        if (btype == 0) {
            br.alignByte();
            uint32_t slen = 0, nlen = 0;
            if (!br.readBits(16, slen) || !br.readBits(16, nlen)) return false;
            if ((slen ^ 0xFFFFu) != nlen) return false;
            if (outPos + slen > dstCap || br.pos + slen > br.len) return false;
            memcpy(dst + outPos, br.src + br.pos, slen);
            br.pos += slen;
            outPos += slen;
        } else if (btype == 1) {
            int lenc[288], distc[30];
            for (int i = 0; i < 144; ++i) lenc[i] = 8;
            for (int i = 144; i < 256; ++i) lenc[i] = 9;
            for (int i = 256; i < 280; ++i) lenc[i] = 7;
            for (int i = 280; i < 288; ++i) lenc[i] = 8;
            for (int i = 0; i < 30; ++i) distc[i] = 5;
            Huffman hl, hd;
            if (!hl.build(lenc, 288) || !hd.build(distc, 30)) return false;
            if (!decodeCodes(br, hl, hd, dst, dstCap, outPos)) return false;
        } else if (btype == 2) {
            uint32_t hlit = 0, hdist = 0, hclen = 0;
            if (!br.readBits(5, hlit) || !br.readBits(5, hdist) || !br.readBits(4, hclen)) return false;
            int nlit = int(hlit) + 257, ndist = int(hdist) + 1, ncode = int(hclen) + 4;
            if (nlit > 286 || ndist > 30) return false;
            int clen[19] = {};
            for (int i = 0; i < ncode; ++i) {
                uint32_t v = 0;
                if (!br.readBits(3, v)) return false;
                clen[codeOrder[i]] = int(v);
            }
            Huffman hc;
            if (!hc.build(clen, 19)) return false;
            int lengths[320] = {};
            int idx = 0, total = nlit + ndist;
            while (idx < total) {
                int sym = hc.decode(br);
                if (sym < 0) return false;
                if (sym < 16) {
                    lengths[idx++] = sym;
                } else {
                    int repVal = 0;
                    uint32_t rep = 0;
                    if (sym == 16) {
                        if (idx == 0 || !br.readBits(2, rep)) return false;
                        repVal = lengths[idx - 1];
                        rep += 3;
                    } else if (sym == 17) {
                        if (!br.readBits(3, rep)) return false;
                        repVal = 0;
                        rep += 3;
                    } else if (sym == 18) {
                        if (!br.readBits(7, rep)) return false;
                        repVal = 0;
                        rep += 11;
                    } else {
                        return false;
                    }
                    if (idx + int(rep) > total) return false;
                    for (uint32_t k = 0; k < rep; ++k) lengths[idx++] = repVal;
                }
            }
            Huffman hl, hd;
            if (!hl.build(lengths, nlit) || !hd.build(lengths + nlit, ndist)) return false;
            if (!decodeCodes(br, hl, hd, dst, dstCap, outPos)) return false;
        } else {
            return false;
        }
    } while (!bfinal);

    br.alignByte();
    if (br.pos + 4 > br.len) return false;
    uint32_t expect = (uint32_t(br.src[br.pos]) << 24) |
                      (uint32_t(br.src[br.pos + 1]) << 16) |
                      (uint32_t(br.src[br.pos + 2]) << 8) |
                      uint32_t(br.src[br.pos + 3]);
    if (adler32(dst, outPos) != expect) return false;
    if (outLen) *outLen = outPos;
    return true;
}

} // namespace asvc_zlib
