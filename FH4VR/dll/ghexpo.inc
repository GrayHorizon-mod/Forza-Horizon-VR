// ghexpo.inc - shader patch behind max exposure and per-car exposure (GitHub issue #11; FH3 first, 2026-11-04).
//
// FH3's adapted brightness ("lumAverage", read by the tone map) is written by one small pixel shader (exe image
// 0x3d6ea10, 5084 bytes):
//     r0.xy = load(t0, 0,0)             x = this frame's measured luma (15-point shader), y = last frame's value
//     r0.xy = min(max(r0.xy, 0), 1000)  <- the game's own clamp
//     o0    = r0.y + cb1[7].x * (r0.x - r0.y)
// Exposure is about key / lumAverage, so a floor on lumAverage is a ceiling on exposure. This file changes the two
// clamp constants in a copy of that shader: "cap" raises the 0 to F (exposure never above the level of F), "fixed" sets
// both to V (lumAverage = V always: the clean test of whether this chain is what sets the picture's brightness).
// The copy's DXBC checksum is recomputed (D3D12 refuses a shader whose checksum is wrong).
// Kept free of other mod code so it can be checked on its own (tools: scratchpad expo\patchtest.cpp).

#pragma once
#include <cstdint>
#include <cstring>
#include <vector>
#include <cmath>

namespace ghexpo {

// --- the DXBC checksum: MD5 over the blob after the 20-byte header, with DXBC's own padding ----------------------
inline uint32_t Rol(uint32_t x, int c) { return (x << c) | (x >> (32 - c)); }

inline void Md5Block(uint32_t st[4], const uint32_t m[16])
{
    static const uint32_t K[64] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
        0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
        0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
        0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
        0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
        0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
        0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
    static const int R[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
                              5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
                              4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
                              6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
    uint32_t a = st[0], b = st[1], c = st[2], d = st[3];
    for (int i = 0; i < 64; i++) {
        uint32_t f;
        int g;
        if (i < 16) f = (b & c) | (~b & d), g = i;
        else if (i < 32) f = (d & b) | (~d & c), g = (5 * i + 1) & 15;
        else if (i < 48) f = b ^ c ^ d, g = (3 * i + 5) & 15;
        else f = c ^ (b | ~d), g = (7 * i) & 15;
        uint32_t t = d;
        d = c;
        c = b;
        b = b + Rol(a + f + K[i] + m[g], R[i]);
        a = t;
    }
    st[0] += a, st[1] += b, st[2] += c, st[3] += d;
}

// The checksum as fxc writes it at bytes 4..19 of the blob.
inline void DxbcChecksum(const uint8_t* blob, size_t size, uint32_t out[4])
{
    const uint8_t* p = blob + 20;
    uint32_t len = uint32_t(size - 20);
    uint32_t bits = len * 8, bits2 = (bits >> 2) | 1;
    uint32_t st[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
    uint32_t full = len & ~63u, left = len & 63u;
    uint32_t m[16];
    for (uint32_t o = 0; o < full; o += 64) {
        memcpy(m, p + o, 64);
        Md5Block(st, m);
    }
    uint8_t* mb = reinterpret_cast<uint8_t*>(m);
    if (left >= 56) {
        memset(m, 0, 64);
        memcpy(mb, p + full, left);
        mb[left] = 0x80;
        Md5Block(st, m);
        memset(m, 0, 64);
        m[0] = bits;
        m[15] = bits2;
        Md5Block(st, m);
    } else {
        memset(m, 0, 64);
        m[0] = bits;
        memcpy(mb + 4, p + full, left);
        mb[4 + left] = 0x80;
        m[15] = bits2;
        Md5Block(st, m);
    }
    memcpy(out, st, 16);
}

inline bool ChecksumOk(const uint8_t* blob, size_t size)
{
    if (size < 32 || memcmp(blob, "DXBC", 4)) return false;
    uint32_t h[4];
    DxbcChecksum(blob, size, h);
    return !memcmp(h, blob + 4, 16);
}

// The game's blend shader, recognised by its size and its stored checksum (FH3 1.0.125.3 image 0x3d6ea10).
constexpr size_t kBlendSize = 5084;
inline bool IsBlendShader(const void* code, size_t size)
{
    static const uint8_t kSum[16] = {0x34, 0x7b, 0x83, 0xee, 0xd1, 0x26, 0xfb, 0x1f,
                                     0x81, 0x3a, 0x3a, 0x4b, 0x7c, 0x34, 0xe6, 0x3e};
    if (size != kBlendSize || !code) return false;
    const uint8_t* b = static_cast<const uint8_t*>(code);
    return !memcmp(b, "DXBC", 4) && !memcmp(b + 4, kSum, 16);
}

// Find the SHDR/SHEX chunk's token stream. Returns the dword index of the first instruction and the stream end.
inline bool ShaderTokens(const uint8_t* blob, size_t size, const uint32_t*& tok, uint32_t& n)
{
    if (size < 32 || memcmp(blob, "DXBC", 4)) return false;
    uint32_t chunks;
    memcpy(&chunks, blob + 28, 4);
    for (uint32_t i = 0; i < chunks && 32 + 4 * i + 4 <= size; i++) {
        uint32_t off;
        memcpy(&off, blob + 32 + 4 * i, 4);
        if (off + 8 > size) return false;
        if (!memcmp(blob + off, "SHDR", 4) || !memcmp(blob + off, "SHEX", 4)) {
            uint32_t clen;
            memcpy(&clen, blob + off + 4, 4);
            if (off + 8 + clen > size || clen < 8) return false;
            tok = reinterpret_cast<const uint32_t*>(blob + off + 8);
            n = clen / 4;
            return true;
        }
    }
    return false;
}

// Where a shader's clamp is: a "max rX, rX, l(lo)" directly followed by a "min rX, rX, l(hi)" (both by an immediate, the
// game's 0 .. 1000 on last frame's brightness). Byte offsets (from the blob start) of max's l(x) and min's l(x), and
// whether each immediate has 4 components (then .y follows .x) or 1. Exactly one such pair, or false. (FH4's pass has
// two more lone max-by-immediate guards, 2026-11-04: hence the pair.)
struct ClampAt { size_t maxImm, minImm; bool max4, min4; };
inline bool FindClamp(const uint8_t* blob, size_t size, ClampAt& at)
{
    const uint32_t* t;
    uint32_t n;
    if (!ShaderTokens(blob, size, t, n) || n < 2) return false;
    size_t base = reinterpret_cast<const uint8_t*>(t) - blob;
    at = {0, 0, false, false};
    int pairs = 0;
    bool prevMax = false;
    size_t pmAt = 0;
    bool pm4 = false;
    for (uint32_t i = 2; i < n;) {   // (0: version, 1: length)
        uint32_t op = t[i] & 0x7ff;
        uint32_t len = (t[i] >> 24) & 0x7f;
        if (op == 0x35) {   // customdata (immediate constant buffer etc.): its length is the next dword
            if (i + 1 >= n) return false;
            len = t[i + 1];
        }
        if (!len || i + len > n) return false;
        bool imm4 = false, imm1 = false;
        size_t v = 0;
        if ((op == 0x34 || op == 0x33) && len >= 5) {   // max / min: the immediate is the last operand
            uint32_t tok4 = t[i + len - 5], tok1 = t[i + len - 2];
            imm4 = ((tok4 >> 12) & 0xff) == 4 && (tok4 & 3) == 2;          // type IMMEDIATE32, 4 components
            imm1 = !imm4 && ((tok1 >> 12) & 0xff) == 4 && (tok1 & 3) == 1;  // 1 component
            v = base + 4 * size_t(i + len - (imm4 ? 4 : 1));
        }
        if (op == 0x33 && (imm4 || imm1) && prevMax) {
            at = {pmAt, v, pm4, imm4};
            pairs++;
        }
        prevMax = op == 0x34 && (imm4 || imm1);
        pmAt = v, pm4 = imm4;
        i += len;
    }
    return pairs == 1;
}

inline void PutClamp(std::vector<uint8_t>& out, size_t at, bool four, float v)
{
    memcpy(&out[at], &v, 4);
    if (four) memcpy(&out[at + 4], &v, 4);
}

inline void Resum(std::vector<uint8_t>& out)
{
    uint32_t h[4];
    DxbcChecksum(out.data(), out.size(), h);
    memcpy(&out[4], h, 16);
}

// The blob with the clamp set to [lo, hi] (x and y of a 4-component immediate), checksum recomputed. False if the
// pattern isn't there.
inline bool PatchClamp(const uint8_t* blob, size_t size, float lo, float hi, std::vector<uint8_t>& out)
{
    ClampAt at;
    if (!ChecksumOk(blob, size) || !FindClamp(blob, size, at)) return false;
    out.assign(blob, blob + size);
    PutClamp(out, at.maxImm, at.max4, lo);
    PutClamp(out, at.minImm, at.min4, hi);
    Resum(out);
    return true;
}

// The game's clamp values in this blob (for recognising the shader: 0 and 1000).
inline bool ReadClamp(const uint8_t* blob, size_t size, float& lo, float& hi)
{
    ClampAt at;
    if (!FindClamp(blob, size, at)) return false;
    memcpy(&lo, blob + at.maxImm, 4);
    memcpy(&hi, blob + at.minImm, 4);
    return true;
}

// --- the real exposure pass (v5, found 11-04 in FH3's pipeline library): compute shader c1553c90, 6600 bytes ------
// (FH4: the same pass with a weighted average; its range is cb1[569].z/.w - 17)
//     avg  = (sum of txLumTemp) * cb1[573].z                 average log2 brightness of the eye picture
//     avg  = min(max(avg, cb1[568].z - 17), cb1[568].w - 17)  the game's own measuring range (log2)
//     cur  = exp2(avg)
//     prev = min(max(g_LumBuffer[0], 0), 1000)                last frame's adapted brightness
//     lum  = prev + cb1[7].x * (cur - prev)  -> g_LumBuffer[0], txLum[0,0]
//     txLum[1,0] = exposure = exp2(cb1[568].x - log2(lum) - 2.4739)   (cb1[567].w: automatic; else exp2(cb1[568].x))
// Floor F on lum = ceiling on exposure. Patched in place, same length: prev's clamp immediates (as PatchClamp) and, for
// cur, the "max r0.x, r0.y, r0.x" lower bound's register r0.y becomes the immediate log2(F) (and, fixed only, the
// "min r0.x, r0.z, r0.x" upper bound's r0.z becomes log2(V)). A register operand (token + index) and a 1-component
// immediate (token + value) are both 2 dwords.
inline bool IsLumCS(const void* code, size_t size)
{
    // FH3 1.0.125.3 (6600 bytes, from its pipeline library) and FH4 Steam (9440 bytes, exe+0x5a002d0 in the file: a
    // weighted average, the same clamps and blend)
    static const uint8_t kSum3[16] = {0x90, 0x3c, 0x55, 0xc1, 0x5a, 0x91, 0x7d, 0x90,
                                      0x52, 0xd2, 0x77, 0xc9, 0xf7, 0x15, 0x60, 0x88};
    static const uint8_t kSum4[16] = {0x8e, 0x3b, 0xc4, 0xcd, 0x87, 0x9e, 0x17, 0x37,
                                      0x23, 0x1e, 0xfa, 0x0a, 0x16, 0xd5, 0x37, 0xcc};
    if (!code || memcmp(code, "DXBC", 4)) return false;
    const uint8_t* s = static_cast<const uint8_t*>(code) + 4;
    static const uint8_t kSum4h[16] = {0x54, 0x60, 0x4a, 0x88, 0x28, 0x83, 0xa4, 0x0a,   // FH4 histogram, 12000 bytes,
                                       0x3f, 0xb3, 0x2b, 0x57, 0x5e, 0xdc, 0x39, 0x2e};  // exe file +0x5a63050: the one it runs
    // FH5 1.688 ImageProcessor_CalculateLuminanceFromHistogram (media Shaders12.zip / ShadersDXIL.zip, 2026-11-06)
    static const uint8_t kSum5b[16] = {0x28, 0x5d, 0x0e, 0xae, 0x47, 0x66, 0xe3, 0xee,
                                       0x78, 0xec, 0x33, 0xd7, 0x1a, 0x62, 0x20, 0x8e};
    static const uint8_t kSum5i[16] = {0xeb, 0x47, 0x2d, 0xc5, 0xd9, 0x85, 0x2d, 0xc2,
                                       0xd3, 0x5b, 0x62, 0xcd, 0x97, 0x3e, 0x73, 0x8c};
    return (size == 6600 && !memcmp(s, kSum3, 16)) || (size == 9440 && !memcmp(s, kSum4, 16)) ||
           (size == 12000 && !memcmp(s, kSum4h, 16)) || (size == 5432 && !memcmp(s, kSum5b, 16)) ||
           (size == 5472 && !memcmp(s, kSum5i, 16));
}

// Byte offsets of the bound operands (token, then index) of the measuring range: a "max" then a "min", each between
// two temp registers (7 dwords), followed directly by "exp". In each, the bound is the source that is not the
// destination's own register and component: FH3 / FH4 average "max r0.x, r0.y, r0.x", FH4 histogram
// "max r0.z, r0.z, r1.x" (2026-11-04). Exactly one such pair, or false.
inline bool FindCurClamp(const uint8_t* blob, size_t size, size_t& maxSrc, size_t& minSrc)
{
    const uint32_t* t;
    uint32_t n;
    if (!ShaderTokens(blob, size, t, n) || n < 2) return false;
    size_t base = reinterpret_cast<const uint8_t*>(t) - blob;
    // a temp register, 4-component, select-1 mode, one immediate index: type 0, dim 1, mode 2 (its component, or -1)
    auto sel = [](uint32_t tok) -> int {
        bool ok = (tok & 3) == 2 && ((tok >> 2) & 3) == 2 && ((tok >> 12) & 0xff) == 0 && ((tok >> 20) & 3) == 1 && !(tok >> 31);
        return ok ? int((tok >> 4) & 3) : -1;
    };
    // a temp destination with a one-component mask (its component, or -1)
    auto dmask = [](uint32_t tok) -> int {
        if ((tok & 3) != 2 || ((tok >> 2) & 3) != 0 || ((tok >> 12) & 0xff) != 0 || ((tok >> 20) & 3) != 1 || (tok >> 31)) return -1;
        uint32_t m = (tok >> 4) & 15;
        return m == 1 ? 0 : m == 2 ? 1 : m == 4 ? 2 : m == 8 ? 3 : -1;
    };
    // the bound in a 7-dword max/min at i: dst (i+1, i+2), src0 (i+3, i+4), src1 (i+5, i+6); 0 = none
    auto bound = [&](uint32_t i) -> uint32_t {
        int dc = dmask(t[i + 1]);
        if (dc < 0) return 0;
        int c0 = sel(t[i + 3]), c1 = sel(t[i + 5]);
        if (c0 < 0 || c1 < 0) return 0;
        bool s0 = t[i + 4] == t[i + 2] && c0 == dc, s1 = t[i + 6] == t[i + 2] && c1 == dc;
        if (s0 == s1) return 0;   // (exactly one of them is the value being limited)
        return s0 ? i + 5 : i + 3;
    };
    int found = 0;
    uint32_t i0 = 0, op0 = 0, len0 = 0, i1 = 0, op1 = 0, len1 = 0;   // the two instructions before this one
    for (uint32_t i = 2; i < n;) {
        uint32_t op = t[i] & 0x7ff, len = (t[i] >> 24) & 0x7f;
        if (op == 0x35) len = i + 1 < n ? t[i + 1] : 0;
        if (!len || i + len > n) return false;
        if (op == 0x19 && op0 == 0x34 && len0 == 7 && op1 == 0x33 && len1 == 7) {   // max, min, exp
            uint32_t bm = bound(i0), bn = bound(i1);
            if (bm && bn && t[i0 + 2] == t[i1 + 2]) {   // (the same register limited by both)
                maxSrc = base + 4 * size_t(bm);
                minSrc = base + 4 * size_t(bn);
                found++;
            }
        }
        i0 = i1, op0 = op1, len0 = len1;
        i1 = i, op1 = op, len1 = len;
        i += len;
    }
    return found == 1;
}

// mode 1 cap: lum >= F (exposure never above F's); mode 2 fixed: lum = F
inline bool PatchLumCS(const uint8_t* blob, size_t size, int mode, float f, std::vector<uint8_t>& out)
{
    ClampAt at;
    size_t maxSrc, minSrc;
    if (!(f > 0.f) || !ChecksumOk(blob, size) || !FindClamp(blob, size, at) || !FindCurClamp(blob, size, maxSrc, minSrc))
        return false;
    out.assign(blob, blob + size);
    PutClamp(out, at.maxImm, at.max4, f);
    if (mode == 2) PutClamp(out, at.minImm, at.min4, f);
    float lg = log2f(f);
    uint32_t imm = 0x00004001;   // IMMEDIATE32, 1 component
    memcpy(&out[maxSrc], &imm, 4), memcpy(&out[maxSrc + 4], &lg, 4);
    if (mode == 2) memcpy(&out[minSrc], &imm, 4), memcpy(&out[minSrc + 4], &lg, 4);
    Resum(out);
    return true;
}

// mode 3, exposure only (2026-11-05): the floor on the exposure's input alone. The pass writes the adapted brightness
// (state buffer + txLum[0,0]) and then takes the exposure from "log rX, rX" of it; a "max rX, rX, l(F)" is inserted
// between the txLum[0,0] store and that log. The game's adaptation and the brightness read back stay its own (the
// follower needs the real scene brightness: a capped one only drifts to the game's level). Found as: store_uav_typed
// (0xa4) directly followed by a 5-dword log (0x2f) whose source is its destination's register and component; exactly
// one. Insertion: the SHEX length token and chunk size, the container size and the later chunks' offsets grow by 28.
// v3 steady (11-05, GrayHorizon: the whole picture swings with the head, not just the sky): also, after that log (rX = log2 of
// the adapted brightness, which only the exposure reads from there on), "mad rX, rX, l(s), l(c)": the exposure sees
// s * log2(lum) + c, where c = (1 - s) * A - offset, A = the follower's slow average (log2). s = 1: the game's own
// swing; 0: none (the slow average alone); the offset in stops, + brighter. f <= 0: no floor; s = 1, c = 0: no mad.
inline bool PatchLumExpo(const uint8_t* blob, size_t size, float f, std::vector<uint8_t>& out, float sw = 1.f, float c = 0.f)
{
    const uint32_t* t;
    uint32_t n;
    bool fl = f > 0.f, st = sw != 1.f || c != 0.f;
    if (!(fl || st) || !ChecksumOk(blob, size) || !ShaderTokens(blob, size, t, n) || n < 4) return false;
    size_t base = reinterpret_cast<const uint8_t*>(t) - blob;
    int found = 0;
    uint32_t at = 0, prevOp = 0;
    for (uint32_t i = 2; i < n;) {
        uint32_t op = t[i] & 0x7ff, len = (t[i] >> 24) & 0x7f;
        if (op == 0x35) len = i + 1 < n ? t[i + 1] : 0;
        if (!len || i + len > n) return false;
        if (op == 0x2f && len == 5 && prevOp == 0xa4 && t[i + 2] == t[i + 4]) {
            uint32_t d = t[i + 1], sv = t[i + 3];
            uint32_t m = (d >> 4) & 15;
            int dc = m == 1 ? 0 : m == 2 ? 1 : m == 4 ? 2 : m == 8 ? 3 : -1;
            bool dOk = (d & 3) == 2 && ((d >> 2) & 3) == 0 && ((d >> 12) & 0xff) == 0 && !(d >> 31);
            bool sOk = (sv & 3) == 2 && ((sv >> 2) & 3) == 2 && ((sv >> 12) & 0xff) == 0 && !(sv >> 31);
            if (dOk && sOk && dc == int((sv >> 4) & 3)) at = i, found++;
        }
        prevOp = op;
        i += len;
    }
    if (found != 1) return false;
    uint32_t ins[7] = {0x34u | (7u << 24), t[at + 1], t[at + 2], t[at + 3], t[at + 4], 0x00004001u, 0};   // max rX, rX, F
    memcpy(&ins[6], &f, 4);
    uint32_t mad[9] = {0x32u | (9u << 24), t[at + 1], t[at + 2], t[at + 3], t[at + 4], 0x00004001u, 0, 0x00004001u, 0};
    memcpy(&mad[6], &sw, 4), memcpy(&mad[8], &c, 4);   // mad rX, rX, s, c
    size_t pos = base + 4 * size_t(at), pos2 = pos + 20, shex = base - 8;   // (before the log / after it)
    uint32_t addB = (fl ? 28u : 0u) + (st ? 36u : 0u);
    out.assign(blob, blob + pos);
    if (fl) out.insert(out.end(), reinterpret_cast<const uint8_t*>(ins), reinterpret_cast<const uint8_t*>(ins) + 28);
    out.insert(out.end(), blob + pos, blob + pos2);
    if (st) out.insert(out.end(), reinterpret_cast<const uint8_t*>(mad), reinterpret_cast<const uint8_t*>(mad) + 36);
    out.insert(out.end(), blob + pos2, blob + size);
    auto add = [&](size_t o, uint32_t v) { uint32_t x; memcpy(&x, &out[o], 4); x += v; memcpy(&out[o], &x, 4); };
    add(shex + 4, addB);       // chunk size
    add(base + 4, addB / 4);   // the program's length in dwords
    add(24, addB);             // the container's size
    uint32_t chunks;
    memcpy(&chunks, &out[28], 4);
    for (uint32_t ci = 0; ci < chunks; ci++) {
        uint32_t off;
        memcpy(&off, &out[32 + 4 * ci], 4);
        if (off > shex) add(32 + 4 * ci, addB);
    }
    Resum(out);
    return true;
}

// v4 (11-05, the picture did not change): FH4's tone map vertex shader reads txLum[0,0] (the adapted brightness) and
// works out its exposure itself - txLum[1,0], the exposure, is not what the picture uses. So the change goes on the
// value stored to txLum[0,0] (after the state buffer's store: the game's own adaptation is untouched), and the game's
// exposure below is taken from it too. Before that store: log rX; [mad rX, rX, s, c]; [max rX, rX, L]; exp rX
// (L = log2 of a fixed floor). The readback then sees the changed value: the follower undoes the mad (ExpoGameLog).
inline bool PatchLumV(const uint8_t* blob, size_t size, float s, float c, bool fl, float L, std::vector<uint8_t>& out)
{
    const uint32_t* t;
    uint32_t n;
    bool st = s != 1.f || c != 0.f;
    if (!(st || fl) || !ChecksumOk(blob, size) || !ShaderTokens(blob, size, t, n) || n < 4) return false;
    size_t base = reinterpret_cast<const uint8_t*>(t) - blob;
    int found = 0;
    uint32_t at = 0, storeAt = 0, prevOp = 0, prevAt = 0;
    for (uint32_t i = 2; i < n;) {
        uint32_t op = t[i] & 0x7ff, len = (t[i] >> 24) & 0x7f;
        if (op == 0x35) len = i + 1 < n ? t[i + 1] : 0;
        if (!len || i + len > n) return false;
        if (op == 0x2f && len == 5 && prevOp == 0xa4 && t[i + 2] == t[i + 4]) {
            uint32_t d = t[i + 1], sv = t[i + 3];
            uint32_t m = (d >> 4) & 15;
            int dc = m == 1 ? 0 : m == 2 ? 1 : m == 4 ? 2 : m == 8 ? 3 : -1;
            bool dOk = (d & 3) == 2 && ((d >> 2) & 3) == 0 && ((d >> 12) & 0xff) == 0 && !(d >> 31);
            bool sOk = (sv & 3) == 2 && ((sv >> 2) & 3) == 2 && ((sv >> 12) & 0xff) == 0 && !(sv >> 31);
            if (dOk && sOk && dc == int((sv >> 4) & 3)) at = i, storeAt = prevAt, found++;
        }
        prevOp = op, prevAt = i;
        i += len;
    }
    if (found != 1) return false;
    uint32_t dT = t[at + 1], r = t[at + 2], sT = t[at + 3];
    std::vector<uint32_t> ins = {0x2fu | (5u << 24), dT, r, sT, r};   // log rX, rX
    auto fbits = [](float v) { uint32_t u; memcpy(&u, &v, 4); return u; };
    if (st) ins.insert(ins.end(), {0x32u | (9u << 24), dT, r, sT, r, 0x00004001u, fbits(s), 0x00004001u, fbits(c)});
    if (fl) ins.insert(ins.end(), {0x34u | (7u << 24), dT, r, sT, r, 0x00004001u, fbits(L)});
    ins.insert(ins.end(), {0x19u | (5u << 24), dT, r, sT, r});        // exp rX, rX
    uint32_t addB = uint32_t(ins.size() * 4);
    size_t pos = base + 4 * size_t(storeAt), shex = base - 8;
    out.assign(blob, blob + pos);
    out.insert(out.end(), reinterpret_cast<const uint8_t*>(ins.data()), reinterpret_cast<const uint8_t*>(ins.data()) + addB);
    out.insert(out.end(), blob + pos, blob + size);
    auto add = [&](size_t o, uint32_t v) { uint32_t x; memcpy(&x, &out[o], 4); x += v; memcpy(&out[o], &x, 4); };
    add(shex + 4, addB);
    add(base + 4, addB / 4);
    add(24, addB);
    uint32_t chunks;
    memcpy(&chunks, &out[28], 4);
    for (uint32_t ci = 0; ci < chunks; ci++) {
        uint32_t off;
        memcpy(&off, &out[32 + 4 * ci], 4);
        if (off > shex) add(32 + 4 * ci, addB);
    }
    Resum(out);
    return true;
}

}   // namespace ghexpo
