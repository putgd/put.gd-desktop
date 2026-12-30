#include "FastSha256.h"
#include <QtEndian>
#include <bit>
#include <cstring>
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define PUTGD_HAVE_X86_SHANI 1
#else
#define PUTGD_HAVE_X86_SHANI 0
#endif
namespace putgd {
namespace {
constexpr uint32_t kInit[8] = {
    0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
    0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
};
constexpr uint32_t kRound[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};
inline uint32_t loadBe32(const uint8_t* p) noexcept {
    quint32 v = 0;
    std::memcpy(&v, p, sizeof(v));
    return qFromBigEndian(v);
}
inline void storeBe32(uint8_t* p, uint32_t v) noexcept {
    const quint32 be = qToBigEndian(v);
    std::memcpy(p, &be, sizeof(be));
}
inline uint32_t ch(uint32_t x, uint32_t y, uint32_t z) noexcept { return z ^ (x & (y ^ z)); }
inline uint32_t maj(uint32_t x, uint32_t y, uint32_t z) noexcept { return (x & y) | (z & (x | y)); }
inline uint32_t bigSigma0(uint32_t x) noexcept { return std::rotr(x, 2) ^ std::rotr(x, 13) ^ std::rotr(x, 22); }
inline uint32_t bigSigma1(uint32_t x) noexcept { return std::rotr(x, 6) ^ std::rotr(x, 11) ^ std::rotr(x, 25); }
inline uint32_t smallSigma0(uint32_t x) noexcept { return std::rotr(x, 7) ^ std::rotr(x, 18) ^ (x >> 3); }
inline uint32_t smallSigma1(uint32_t x) noexcept { return std::rotr(x, 17) ^ std::rotr(x, 19) ^ (x >> 10); }

inline void roundStep(uint32_t a, uint32_t b, uint32_t c, uint32_t& d,
                      uint32_t e, uint32_t f, uint32_t g, uint32_t& h,
                      uint32_t k, uint32_t w) noexcept {
    const uint32_t t1 = h + bigSigma1(e) + ch(e, f, g) + k + w;
    const uint32_t t2 = bigSigma0(a) + maj(a, b, c);
    d += t1;
    h = t1 + t2;
}

inline uint32_t schedNext(uint32_t w[16], int i) noexcept {
    const uint32_t next = w[i & 15] + smallSigma0(w[(i + 1) & 15]) + w[(i + 9) & 15] + smallSigma1(w[(i + 14) & 15]);
    w[i & 15] = next;
    return next;
}

void compressScalar(uint32_t state[8], const uint8_t* blocks, size_t blockCount) noexcept {
    for (size_t blk = 0; blk < blockCount; ++blk, blocks += 64) {
        uint32_t w[16];
        for (int i = 0; i < 16; ++i) w[i] = loadBe32(blocks + i * 4);
        uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
        uint32_t e = state[4], f = state[5], g = state[6], h = state[7];

        for (int r = 0; r < 16; r += 8) {
            roundStep(a, b, c, d, e, f, g, h, kRound[r + 0], w[r + 0]);
            roundStep(h, a, b, c, d, e, f, g, kRound[r + 1], w[r + 1]);
            roundStep(g, h, a, b, c, d, e, f, kRound[r + 2], w[r + 2]);
            roundStep(f, g, h, a, b, c, d, e, kRound[r + 3], w[r + 3]);
            roundStep(e, f, g, h, a, b, c, d, kRound[r + 4], w[r + 4]);
            roundStep(d, e, f, g, h, a, b, c, kRound[r + 5], w[r + 5]);
            roundStep(c, d, e, f, g, h, a, b, kRound[r + 6], w[r + 6]);
            roundStep(b, c, d, e, f, g, h, a, kRound[r + 7], w[r + 7]);
        }
        for (int r = 16; r < 64; r += 8) {
            roundStep(a, b, c, d, e, f, g, h, kRound[r + 0], schedNext(w, r + 0));
            roundStep(h, a, b, c, d, e, f, g, kRound[r + 1], schedNext(w, r + 1));
            roundStep(g, h, a, b, c, d, e, f, kRound[r + 2], schedNext(w, r + 2));
            roundStep(f, g, h, a, b, c, d, e, kRound[r + 3], schedNext(w, r + 3));
            roundStep(e, f, g, h, a, b, c, d, kRound[r + 4], schedNext(w, r + 4));
            roundStep(d, e, f, g, h, a, b, c, kRound[r + 5], schedNext(w, r + 5));
            roundStep(c, d, e, f, g, h, a, b, kRound[r + 6], schedNext(w, r + 6));
            roundStep(b, c, d, e, f, g, h, a, kRound[r + 7], schedNext(w, r + 7));
        }

        state[0] += a; state[1] += b; state[2] += c; state[3] += d;
        state[4] += e; state[5] += f; state[6] += g; state[7] += h;
    }
}

#if PUTGD_HAVE_X86_SHANI
__attribute__((target("sha,sse4.1,ssse3")))
void compressShaNi(uint32_t state[8], const uint8_t* blocks, size_t blockCount) noexcept {
    __m128i tmp = _mm_loadu_si128(reinterpret_cast<const __m128i*>(state));
    __m128i state1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(state + 4));
    tmp = _mm_shuffle_epi32(tmp, 0xB1);
    state1 = _mm_shuffle_epi32(state1, 0x1B);
    __m128i state0 = _mm_alignr_epi8(tmp, state1, 8);
    state1 = _mm_blend_epi16(state1, tmp, 0xF0);

    const __m128i shufMask = _mm_set_epi64x(0x0c0d0e0f08090a0bLL, 0x0405060700010203LL);

#define PUTGD_LOAD_K(r) _mm_loadu_si128(reinterpret_cast<const __m128i*>(kRound + (r)))
#define PUTGD_SHANI_STEP(r, cur, nxt, m3)                                \
    do {                                                                 \
        msg = _mm_add_epi32((cur), PUTGD_LOAD_K(r));                     \
        state1 = _mm_sha256rnds2_epu32(state1, state0, msg);             \
        tmp = _mm_alignr_epi8((cur), (m3), 4);                           \
        (nxt) = _mm_add_epi32((nxt), tmp);                               \
        (nxt) = _mm_sha256msg2_epu32((nxt), (cur));                      \
        msg = _mm_shuffle_epi32(msg, 0x0E);                              \
        state0 = _mm_sha256rnds2_epu32(state0, state1, msg);             \
        (m3) = _mm_sha256msg1_epu32((m3), (cur));                        \
    } while (false)

    for (size_t blk = 0; blk < blockCount; ++blk, blocks += 64) {
        const __m128i abefSave = state0;
        const __m128i cdghSave = state1;

        __m128i msg0 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(blocks + 0)), shufMask);
        __m128i msg = _mm_add_epi32(msg0, PUTGD_LOAD_K(0));
        state1 = _mm_sha256rnds2_epu32(state1, state0, msg);
        msg = _mm_shuffle_epi32(msg, 0x0E);
        state0 = _mm_sha256rnds2_epu32(state0, state1, msg);

        __m128i msg1 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(blocks + 16)), shufMask);
        msg = _mm_add_epi32(msg1, PUTGD_LOAD_K(4));
        state1 = _mm_sha256rnds2_epu32(state1, state0, msg);
        msg = _mm_shuffle_epi32(msg, 0x0E);
        state0 = _mm_sha256rnds2_epu32(state0, state1, msg);
        msg0 = _mm_sha256msg1_epu32(msg0, msg1);

        __m128i msg2 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(blocks + 32)), shufMask);
        msg = _mm_add_epi32(msg2, PUTGD_LOAD_K(8));
        state1 = _mm_sha256rnds2_epu32(state1, state0, msg);
        msg = _mm_shuffle_epi32(msg, 0x0E);
        state0 = _mm_sha256rnds2_epu32(state0, state1, msg);
        msg1 = _mm_sha256msg1_epu32(msg1, msg2);

        __m128i msg3 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(blocks + 48)), shufMask);
        msg = _mm_add_epi32(msg3, PUTGD_LOAD_K(12));
        state1 = _mm_sha256rnds2_epu32(state1, state0, msg);
        tmp = _mm_alignr_epi8(msg3, msg2, 4);
        msg0 = _mm_add_epi32(msg0, tmp);
        msg0 = _mm_sha256msg2_epu32(msg0, msg3);
        msg = _mm_shuffle_epi32(msg, 0x0E);
        state0 = _mm_sha256rnds2_epu32(state0, state1, msg);
        msg2 = _mm_sha256msg1_epu32(msg2, msg3);

        PUTGD_SHANI_STEP(16, msg0, msg1, msg3);
        PUTGD_SHANI_STEP(20, msg1, msg2, msg0);
        PUTGD_SHANI_STEP(24, msg2, msg3, msg1);
        PUTGD_SHANI_STEP(28, msg3, msg0, msg2);
        PUTGD_SHANI_STEP(32, msg0, msg1, msg3);
        PUTGD_SHANI_STEP(36, msg1, msg2, msg0);
        PUTGD_SHANI_STEP(40, msg2, msg3, msg1);
        PUTGD_SHANI_STEP(44, msg3, msg0, msg2);
        PUTGD_SHANI_STEP(48, msg0, msg1, msg3);

        // Rounds 52..55: finish msg2 schedule, no msg1 needed for msg0
        msg = _mm_add_epi32(msg1, PUTGD_LOAD_K(52));
        state1 = _mm_sha256rnds2_epu32(state1, state0, msg);
        tmp = _mm_alignr_epi8(msg1, msg0, 4);
        msg2 = _mm_add_epi32(msg2, tmp);
        msg2 = _mm_sha256msg2_epu32(msg2, msg1);
        msg = _mm_shuffle_epi32(msg, 0x0E);
        state0 = _mm_sha256rnds2_epu32(state0, state1, msg);

        // Rounds 56..59: finish msg3 schedule
        msg = _mm_add_epi32(msg2, PUTGD_LOAD_K(56));
        state1 = _mm_sha256rnds2_epu32(state1, state0, msg);
        tmp = _mm_alignr_epi8(msg2, msg1, 4);
        msg3 = _mm_add_epi32(msg3, tmp);
        msg3 = _mm_sha256msg2_epu32(msg3, msg2);
        msg = _mm_shuffle_epi32(msg, 0x0E);
        state0 = _mm_sha256rnds2_epu32(state0, state1, msg);

        // Rounds 60..63
        msg = _mm_add_epi32(msg3, PUTGD_LOAD_K(60));
        state1 = _mm_sha256rnds2_epu32(state1, state0, msg);
        msg = _mm_shuffle_epi32(msg, 0x0E);
        state0 = _mm_sha256rnds2_epu32(state0, state1, msg);

        state0 = _mm_add_epi32(state0, abefSave);
        state1 = _mm_add_epi32(state1, cdghSave);
    }
#undef PUTGD_SHANI_STEP
#undef PUTGD_LOAD_K

    tmp = _mm_shuffle_epi32(state0, 0x1B);
    state1 = _mm_shuffle_epi32(state1, 0xB1);
    state0 = _mm_blend_epi16(tmp, state1, 0xF0);
    state1 = _mm_alignr_epi8(state1, tmp, 8);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(state), state0);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(state + 4), state1);
}
#endif
}

bool FastSha256::hasShaNi() noexcept {
#if PUTGD_HAVE_X86_SHANI
    static const bool supported = [] {
        __builtin_cpu_init();
        return __builtin_cpu_supports("sha") && __builtin_cpu_supports("sse4.1") && __builtin_cpu_supports("ssse3");
    }();
    return supported;
#else
    return false;
#endif
}

FastSha256::FastSha256() : FastSha256(Backend::Auto) {}

FastSha256::FastSha256(Backend backend) {
    if (backend == Backend::ShaNi) useShaNi_ = hasShaNi();
    else if (backend == Backend::Auto) useShaNi_ = hasShaNi();
    else useShaNi_ = false;
    reset();
}

void FastSha256::reset() noexcept {
    std::memcpy(state_, kInit, sizeof(state_));
    totalBytes_ = 0;
    buffered_ = 0;
}

void FastSha256::compress(const uint8_t* blocks, size_t blockCount) noexcept {
#if PUTGD_HAVE_X86_SHANI
    if (useShaNi_) {
        compressShaNi(state_, blocks, blockCount);
        return;
    }
#endif
    compressScalar(state_, blocks, blockCount);
}

void FastSha256::update(const void* data, size_t size) noexcept {
    if (size == 0 || !data) return;
    const auto* src = static_cast<const uint8_t*>(data);
    totalBytes_ += size;

    if (buffered_ > 0) {
        const size_t take = std::min(64 - buffered_, size);
        std::memcpy(buffer_ + buffered_, src, take);
        buffered_ += take;
        src += take;
        size -= take;
        if (buffered_ == 64) {
            compress(buffer_, 1);
            buffered_ = 0;
        }
    }
    if (size >= 64) {
        const size_t blocks = size / 64;
        compress(src, blocks);
        const size_t consumed = blocks * 64;
        src += consumed;
        size -= consumed;
    }
    if (size > 0) {
        std::memcpy(buffer_, src, size);
        buffered_ = size;
    }
}

QByteArray FastSha256::finish() {
    uint32_t finalState[8];
    std::memcpy(finalState, state_, sizeof(finalState));
    uint8_t pad[128]{};
    std::memcpy(pad, buffer_, buffered_);
    pad[buffered_] = 0x80u;
    const size_t padBlocks = (buffered_ < 56) ? 1 : 2;
    const uint64_t totalBits = totalBytes_ * 8ULL;
    const quint64 beBits = qToBigEndian(quint64(totalBits));
    std::memcpy(pad + padBlocks * 64 - 8, &beBits, sizeof(beBits));
#if PUTGD_HAVE_X86_SHANI
    if (useShaNi_) compressShaNi(finalState, pad, padBlocks);
    else compressScalar(finalState, pad, padBlocks);
#else
    compressScalar(finalState, pad, padBlocks);
#endif
    QByteArray out(32, Qt::Uninitialized);
    auto* dst = reinterpret_cast<uint8_t*>(out.data());
    for (int i = 0; i < 8; ++i) storeBe32(dst + i * 4, finalState[i]);
    return out;
}

QByteArray FastSha256::finishHex() {
    const QByteArray raw = finish();
    static constexpr char kHex[] = "0123456789abcdef";
    QByteArray hex(64, Qt::Uninitialized);
    const auto* src = reinterpret_cast<const uint8_t*>(raw.constData());
    char* dst = hex.data();
    for (int i = 0; i < 32; ++i) {
        dst[i * 2] = kHex[src[i] >> 4];
        dst[i * 2 + 1] = kHex[src[i] & 0x0Fu];
    }
    return hex;
}

QByteArray FastSha256::hash(QByteArrayView data) {
    FastSha256 h;
    h.update(data);
    return h.finish();
}

QByteArray FastSha256::hashHex(QByteArrayView data) {
    FastSha256 h;
    h.update(data);
    return h.finishHex();
}
}
