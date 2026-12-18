// CRC-32/ISO-HDLC (zlib compatible) for gm_binarytable.
//
// This file holds every CRC implementation that used to live in separate files:
//   * slicing-by-16 table version (portable fallback)
//   * AVX + PCLMULQDQ folding            (was crc32_avx.hpp / crc32_avx.cpp)
//   * AVX2 + VPCLMULQDQ folding          (was crc32_avx2.hpp / crc32_avx2.cpp)
//   * AVX512 + VPCLMULQDQ folding        (was crc32_AVX512.h / crc32_avx512.cpp,
//                                         from https://github.com/dr-m/crc32_simd)
// crc32_sb16::update() picks the fastest one the CPU supports at run time.
//
// Everything is in one translation unit, so no per-file compiler flags are needed:
//   * GCC/Clang: each SIMD function carries its own target attribute / pragma, so the
//     generic code is never compiled with AVX instructions.
//   * MSVC: intrinsics can be used without /arch switches.
#include "crc32.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <immintrin.h>
#include <wmmintrin.h>

#ifdef _MSC_VER
    #define __restrict__ __restrict
    #include <BaseTsd.h>
    #include <intrin.h>
    typedef SSIZE_T ssize_t;
    /* MSVC does not seem to define this intrinsic for vmovdqa */
    #define _mm_load_epi32(x) *reinterpret_cast<const __m128i*>(x)
#endif

// ============================================================================
// AVX + PCLMULQDQ, four 128-bit accumulators
// ============================================================================
#if defined(__GNUC__) || defined(__clang__)
// force_align_arg_pointer: 32-bit callers may not keep the stack aligned
#define CRC32_PCLMUL_AVX_TARGET __attribute__((target("avx,pclmul")))
#define CRC32_PCLMUL_AVX_ENTRY __attribute__((target("avx,pclmul"), force_align_arg_pointer))
#else
#define CRC32_PCLMUL_AVX_TARGET
#define CRC32_PCLMUL_AVX_ENTRY
#endif

namespace crc32_pclmul_avx {
namespace detail {

// Slicing-by-8 tables, used for inputs under 64 bytes and for the last 0-15 bytes.
struct Tables {
    std::uint32_t t[8][256];
    constexpr Tables() : t{} {
        for (std::uint32_t b = 0; b < 256; ++b) {
            std::uint32_t c = b;
            for (int i = 0; i < 8; ++i) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
            t[0][b] = c;
        }
        for (int k = 1; k < 8; ++k)
            for (int b = 0; b < 256; ++b) t[k][b] = (t[k - 1][b] >> 8) ^ t[0][t[k - 1][b] & 0xFF];
    }
};
inline constexpr Tables tables{};

inline std::uint32_t slice8(std::uint32_t c, const unsigned char* p, std::size_t n) {
    const auto& t = tables.t;
    for (; n >= 8; p += 8, n -= 8) {
        std::uint32_t a, b;
        std::memcpy(&a, p, 4);
        std::memcpy(&b, p + 4, 4);
        a ^= c;
        c = t[7][a & 0xFF] ^ t[6][(a >> 8) & 0xFF] ^ t[5][(a >> 16) & 0xFF] ^ t[4][a >> 24] ^
            t[3][b & 0xFF] ^ t[2][(b >> 8) & 0xFF] ^ t[1][(b >> 16) & 0xFF] ^ t[0][b >> 24];
    }
    while (n--) c = (c >> 8) ^ t[0][(c ^ *p++) & 0xFF];
    return c;
}

// Folding constant for a distance in bits: (x^n mod P), bit-reflected, shifted left by one.
constexpr std::uint64_t xpow(unsigned n) {
    std::uint32_t r = 0x80000000u;
    while (n--) r = (r >> 1) ^ (0xEDB88320u & (0u - (r & 1)));
    return static_cast<std::uint64_t>(r) << 1;
}

template<unsigned Distance>
CRC32_PCLMUL_AVX_TARGET inline __m128i constant() {
    constexpr std::uint64_t lo = xpow(Distance + 32), hi = xpow(Distance - 32);
    return _mm_set_epi32(static_cast<int>(hi >> 32), static_cast<int>(hi),
                         static_cast<int>(lo >> 32), static_cast<int>(lo));
}

CRC32_PCLMUL_AVX_TARGET inline __m128i load128(const unsigned char* p) {
    return _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
}

CRC32_PCLMUL_AVX_TARGET inline __m128i fold128(__m128i a, __m128i k, __m128i data) {
    const __m128i lo = _mm_clmulepi64_si128(a, k, 0x00), hi = _mm_clmulepi64_si128(a, k, 0x11);
    return _mm_xor_si128(_mm_xor_si128(lo, hi), data);
}

// 128 -> 96 -> 64 -> 32 bits, ending with a Barrett reduction.
CRC32_PCLMUL_AVX_TARGET inline std::uint32_t reduce(__m128i x) {
    const __m128i mask = _mm_set_epi32(0, 0, 0, -1);
    const __m128i k4 = _mm_set_epi32(0, 0, 0, static_cast<int>(0xCCAA009Eu));
    const __m128i k5 = _mm_set_epi32(0, 0, 1, static_cast<int>(0x63CD6124u));
    // low half: mu = 0x1F7011641, high half: P' = 0x1DB710641
    const __m128i mu_p = _mm_set_epi32(1, static_cast<int>(0xDB710641u), 1, static_cast<int>(0xF7011641u));

    x = _mm_xor_si128(_mm_clmulepi64_si128(x, k4, 0x00), _mm_srli_si128(x, 8));
    x = _mm_xor_si128(_mm_clmulepi64_si128(_mm_and_si128(x, mask), k5, 0x00), _mm_srli_si128(x, 4));
    __m128i t = _mm_clmulepi64_si128(_mm_and_si128(x, mask), mu_p, 0x00);
    t = _mm_clmulepi64_si128(_mm_and_si128(t, mask), mu_p, 0x10);
    return static_cast<std::uint32_t>(_mm_cvtsi128_si32(_mm_srli_si128(_mm_xor_si128(x, t), 4)));
}

// Works on the raw (inverted) state. n must be at least 64.
CRC32_PCLMUL_AVX_ENTRY inline std::uint32_t fold4(std::uint32_t crc, const unsigned char* p, std::size_t n) {
    const __m128i by4 = constant<512>(), by1 = constant<128>();
    __m128i a = _mm_xor_si128(load128(p), _mm_cvtsi32_si128(static_cast<int>(crc)));
    __m128i b = load128(p + 16), c = load128(p + 32), d = load128(p + 48);
    for (p += 64, n -= 64; n >= 64; p += 64, n -= 64) {
        a = fold128(a, by4, load128(p));
        b = fold128(b, by4, load128(p + 16));
        c = fold128(c, by4, load128(p + 32));
        d = fold128(d, by4, load128(p + 48));
    }
    a = fold128(a, by1, b);
    a = fold128(a, by1, c);
    a = fold128(a, by1, d);
    for (; n >= 16; p += 16, n -= 16) a = fold128(a, by1, load128(p));
    const std::uint32_t state = reduce(a);
    _mm256_zeroupper();
    return slice8(state, p, n);
}

}  // namespace detail

// Same convention as zlib's crc32(): pass 0 to start, or the previous result to continue.
inline std::uint32_t crc32(const void* data, std::size_t size, std::uint32_t crc = 0) {
    const auto* p = static_cast<const unsigned char*>(data);
    crc = ~crc;
    crc = size >= 64 ? detail::fold4(crc, p, size) : detail::slice8(crc, p, size);
    return ~crc;
}

}  // namespace crc32_pclmul_avx

#undef CRC32_PCLMUL_AVX_TARGET
#undef CRC32_PCLMUL_AVX_ENTRY

// ============================================================================
// AVX2 + VPCLMULQDQ, four 256-bit accumulators
// ============================================================================
#if defined(__GNUC__) || defined(__clang__)
// force_align_arg_pointer: 32-bit callers may not keep the stack aligned
#define CRC32_VPCLMUL256_TARGET __attribute__((target("avx2,pclmul,vpclmulqdq")))
#define CRC32_VPCLMUL256_ENTRY __attribute__((target("avx2,pclmul,vpclmulqdq"), force_align_arg_pointer))
#else
#define CRC32_VPCLMUL256_TARGET
#define CRC32_VPCLMUL256_ENTRY
#endif

namespace crc32_vpclmul256 {
namespace detail {

// Slicing-by-8 tables, used for inputs under 64 bytes and for the last 0-15 bytes.
struct Tables {
    std::uint32_t t[8][256];
    constexpr Tables() : t{} {
        for (std::uint32_t b = 0; b < 256; ++b) {
            std::uint32_t c = b;
            for (int i = 0; i < 8; ++i) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
            t[0][b] = c;
        }
        for (int k = 1; k < 8; ++k)
            for (int b = 0; b < 256; ++b) t[k][b] = (t[k - 1][b] >> 8) ^ t[0][t[k - 1][b] & 0xFF];
    }
};
inline constexpr Tables tables{};

inline std::uint32_t slice8(std::uint32_t c, const unsigned char* p, std::size_t n) {
    const auto& t = tables.t;
    for (; n >= 8; p += 8, n -= 8) {
        std::uint32_t a, b;
        std::memcpy(&a, p, 4);
        std::memcpy(&b, p + 4, 4);
        a ^= c;
        c = t[7][a & 0xFF] ^ t[6][(a >> 8) & 0xFF] ^ t[5][(a >> 16) & 0xFF] ^ t[4][a >> 24] ^
            t[3][b & 0xFF] ^ t[2][(b >> 8) & 0xFF] ^ t[1][(b >> 16) & 0xFF] ^ t[0][b >> 24];
    }
    while (n--) c = (c >> 8) ^ t[0][(c ^ *p++) & 0xFF];
    return c;
}

// Folding constant for a distance in bits: (x^n mod P), bit-reflected, shifted left by one.
constexpr std::uint64_t xpow(unsigned n) {
    std::uint32_t r = 0x80000000u;
    while (n--) r = (r >> 1) ^ (0xEDB88320u & (0u - (r & 1)));
    return static_cast<std::uint64_t>(r) << 1;
}

template<unsigned Distance>
CRC32_VPCLMUL256_TARGET inline __m128i constant() {
    constexpr std::uint64_t lo = xpow(Distance + 32), hi = xpow(Distance - 32);
    return _mm_set_epi32(static_cast<int>(hi >> 32), static_cast<int>(hi),
                         static_cast<int>(lo >> 32), static_cast<int>(lo));
}

CRC32_VPCLMUL256_TARGET inline __m128i load128(const unsigned char* p) {
    return _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
}

CRC32_VPCLMUL256_TARGET inline __m128i fold128(__m128i a, __m128i k, __m128i data) {
    const __m128i lo = _mm_clmulepi64_si128(a, k, 0x00), hi = _mm_clmulepi64_si128(a, k, 0x11);
    return _mm_xor_si128(_mm_xor_si128(lo, hi), data);
}

// 128 -> 96 -> 64 -> 32 bits, ending with a Barrett reduction.
CRC32_VPCLMUL256_TARGET inline std::uint32_t reduce(__m128i x) {
    const __m128i mask = _mm_set_epi32(0, 0, 0, -1);
    const __m128i k4 = _mm_set_epi32(0, 0, 0, static_cast<int>(0xCCAA009Eu));
    const __m128i k5 = _mm_set_epi32(0, 0, 1, static_cast<int>(0x63CD6124u));
    // low half: mu = 0x1F7011641, high half: P' = 0x1DB710641
    const __m128i mu_p = _mm_set_epi32(1, static_cast<int>(0xDB710641u), 1, static_cast<int>(0xF7011641u));

    x = _mm_xor_si128(_mm_clmulepi64_si128(x, k4, 0x00), _mm_srli_si128(x, 8));
    x = _mm_xor_si128(_mm_clmulepi64_si128(_mm_and_si128(x, mask), k5, 0x00), _mm_srli_si128(x, 4));
    __m128i t = _mm_clmulepi64_si128(_mm_and_si128(x, mask), mu_p, 0x00);
    t = _mm_clmulepi64_si128(_mm_and_si128(t, mask), mu_p, 0x10);
    return static_cast<std::uint32_t>(_mm_cvtsi128_si32(_mm_srli_si128(_mm_xor_si128(x, t), 4)));
}

CRC32_VPCLMUL256_TARGET inline __m256i load(const unsigned char* p) { return _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p)); }
CRC32_VPCLMUL256_TARGET inline void store(unsigned char* p, __m256i v) { _mm256_storeu_si256(reinterpret_cast<__m256i*>(p), v); }
CRC32_VPCLMUL256_TARGET inline __m256i seed(__m256i v, std::uint32_t crc) { return _mm256_xor_si256(v, _mm256_setr_epi32(static_cast<int>(crc), 0, 0, 0, 0, 0, 0, 0)); }
CRC32_VPCLMUL256_TARGET inline __m256i broadcast(__m128i k) { return _mm256_broadcastsi128_si256(k); }
CRC32_VPCLMUL256_TARGET inline __m256i fold(__m256i a, __m256i k, __m256i data) {
    return _mm256_xor_si256(_mm256_xor_si256(_mm256_clmulepi64_epi128(a, k, 0x00),
                                             _mm256_clmulepi64_epi128(a, k, 0x11)), data);
}

// Works on the raw (inverted) state. n must be at least 128.
CRC32_VPCLMUL256_ENTRY inline std::uint32_t fold4(std::uint32_t crc, const unsigned char* p, std::size_t n) {
    const __m256i by4 = broadcast(constant<1024>()), by1 = broadcast(constant<256>());
    const __m128i by128 = constant<128>();
    __m256i a = seed(load(p), crc);
    __m256i b = load(p + 32), c = load(p + 64), d = load(p + 96);
    for (p += 128, n -= 128; n >= 128; p += 128, n -= 128) {
        a = fold(a, by4, load(p));
        b = fold(b, by4, load(p + 32));
        c = fold(c, by4, load(p + 64));
        d = fold(d, by4, load(p + 96));
    }
    a = fold(a, by1, b);
    a = fold(a, by1, c);
    a = fold(a, by1, d);
    for (; n >= 32; p += 32, n -= 32) a = fold(a, by1, load(p));
    unsigned char lanes[32];
    store(lanes, a);
    __m128i x = load128(lanes);
    x = fold128(x, by128, load128(lanes + 16));
    for (; n >= 16; p += 16, n -= 16) x = fold128(x, by128, load128(p));
    const std::uint32_t state = reduce(x);
    _mm256_zeroupper();
    return slice8(state, p, n);
}

}  // namespace detail

// Same convention as zlib's crc32(): pass 0 to start, or the previous result to continue.
inline std::uint32_t crc32(const void* data, std::size_t size, std::uint32_t crc = 0) {
    const auto* p = static_cast<const unsigned char*>(data);
    crc = ~crc;
    crc = size >= 128 ? detail::fold4(crc, p, size) : detail::slice8(crc, p, size);
    return ~crc;
}

}  // namespace crc32_vpclmul256

#undef CRC32_VPCLMUL256_TARGET
#undef CRC32_VPCLMUL256_ENTRY

// ============================================================================
// AVX512 + VPCLMULQDQ
// ============================================================================
// Only the AVX512 code needs wider target features than the attributes above give it,
// so the whole block is wrapped in a target region instead of compiling the file with -mavx512*.
#if defined(__clang__)
    #pragma clang attribute push(__attribute__((target("avx512f,avx512vl,avx512bw,avx512dq,pclmul,vpclmulqdq"))), apply_to = function)
#elif defined(__GNUC__)
    #pragma GCC push_options
    #pragma GCC target("avx512f,avx512vl,avx512bw,avx512dq,pclmul,vpclmulqdq")
#endif

namespace crc32_avx512_impl {

/*
  This implementation is based on
  crc32_by16_vclmul_avx512 and crc32_refl_by16_vclmul_avx512
  in https://github.com/intel/intel-ipsec-mb/ with some optimizations.
  The // comments in crc32_avx512() correspond to assembler labels.
*/

/** table of constants corresponding to a CRC polynomial up to degree 32 */
struct alignas(64) crc32_tab {
    const uint64_t b2048[ 2 ], b1024[ 2 ];
    alignas(64) const uint64_t b896[ 6 ]; /* includes b786, b640 */
    const uint64_t b512[ 2 ];
    const uint64_t b384[ 2 ], b256[ 2 ], b128[ 2 ], zeropad_for_b384[ 2 ];
    const uint64_t b64[ 2 ], b32[ 2 ];
};


/** ISO 3309 CRC-32 (reflected polynomial 0x04C11DB7); zlib crc32() */
static const crc32_tab refl32 = {
    { 0x00000000e95c1271, 0x00000000ce3371cb },
    { 0x00000000910eeec1, 0x0000000033fff533 },
    { 0x000000000cbec0ed, 0x0000000031f8303f,
    0x0000000057c54819, 0x00000000df068dc2,
    0x00000000ae0b5394, 0x000000001c279815 },
    { 0x000000001d9513d7, 0x000000008f352d95 },
    { 0x00000000af449247, 0x000000003db1ecdc },
    { 0x0000000081256527, 0x00000000f1da05aa },
    { 0x00000000ccaa009e, 0x00000000ae689191 },
    { 0, 0 },
    { 0x00000000ccaa009e, 0x00000000b8bc6765 },
    { 0x00000001f7011640, 0x00000001db710640 }
};

/** Some ternary functions */
class ternary {
    static constexpr uint8_t A = 0b11110000;
    static constexpr uint8_t B = 0b11001100;
    static constexpr uint8_t C = 0b10101010;
public:
    static constexpr uint8_t XOR3 = A ^ B ^ C;
    static constexpr uint8_t XNOR3 = uint8_t( ~(A ^ B ^ C) );
    static constexpr uint8_t XOR2_AND = (A ^ B) & C;
};

/** @return a^b^c */
static inline __m128i xor3_128( __m128i a, __m128i b, __m128i c ) {
    return _mm_ternarylogic_epi64( a, b, c, ternary::XOR3 );
}

/** @return ~(a^b^c) */
static inline __m128i xnor3_128( __m128i a, __m128i b, __m128i c ) {
    return _mm_ternarylogic_epi64( a, b, c, ternary::XNOR3 );
}

/** @return a^b^c */
static inline __m512i xor3_512( __m512i a, __m512i b, __m512i c ) {
    return _mm512_ternarylogic_epi64( a, b, c, ternary::XOR3 );
}

/** @return (a^b)&c */
static inline __m128i xor2_and_128( __m128i a, __m128i b, __m128i c ) {
    return _mm_ternarylogic_epi64( a, b, c, ternary::XOR2_AND );
}

/** Load 64 bytes */
static inline __m512i load512( const char* b ) { return _mm512_loadu_epi8( b ); }

/** Load 16 bytes */
static inline __m128i load128( const char* b ) { return _mm_loadu_epi64( b ); }

/** Load 64 bytes */
template<bool reflect>
static inline __m512i load512( __m512i R, const char* buf ) {
    return reflect ? load512( buf ) : _mm512_shuffle_epi8( load512( buf ), R );
}

/** Load 16 bytes */
template<bool reflect>
static inline __m128i load128( __m512i R, const char* buf ) {
    return reflect
        ? load128( buf )
        : _mm_shuffle_epi8( load128( buf ), _mm512_castsi512_si128( R ) );
}

/** Combine 512 data bits with CRC */
template<bool reflect>
static inline __m512i combine512( __m512i a, __m512i tab, __m512i b ) {
    return xor3_512( b, _mm512_clmulepi64_epi128( a, tab, reflect ? 0x01 : 0x11 ),
        _mm512_clmulepi64_epi128( a, tab, reflect ? 0x10 : 0x00 ) );
}

#define xor512(a, b) _mm512_xor_epi64(a, b)
#define xor256(a, b) _mm256_xor_epi64(a, b)
#define xor128(a, b) _mm_xor_epi64(a, b)
#define and128(a, b) _mm_and_si128(a, b)

template<uint8_t bits>
/** Pick and zero-extend 128 bits of a 512-bit vector (vextracti32x4) */
static inline __m512i extract512_128( __m512i a ) {
    static_assert(bits <= 3, "usage");
    return _mm512_zextsi128_si512( _mm512_extracti64x2_epi64( a, bits ) );
}

alignas(16) static const uint64_t shuffle128[ 4 ] = {
    0x8786858483828100, 0x8f8e8d8c8b8a8988,
    0x0706050403020100, 0x000e0d0c0b0a0908
};

static const __mmask16 size_mask[ 16 ] = {
    0x0001, 0x0003, 0x0007, 0x000f, 0x001f, 0x003f, 0x007f, 0x00ff,
    0x01ff, 0x03ff, 0x07ff, 0x0fff, 0x1fff, 0x3fff, 0x7fff, 0xffff
};

alignas(16) static const uint64_t shift128[ 4 ] = {
    0x8786858483828100, 0x8f8e8d8c8b8a8988,
    0x0706050403020100, 0x000e0d0c0b0a0908
};

static const char shift_1_to_3[ 11 + 7 + 11 ] = {
    5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
    -1, -1, -1, -1, -1, -1, -1,
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10
};

template<bool reflect>
static unsigned crc32_avx512( unsigned crc, const char* buf, size_t size,
    const crc32_tab& tab ) {
    const __m512i R = reflect ? _mm512_setzero_si512() : _mm512_broadcast_i32x4
    ( _mm_set_epi64x( 0x001020304050607, 0x08090A0B0C0D0E0F ) ),
        crc_in = reflect ? _mm512_zextsi128_si512( _mm_cvtsi32_si128( ~crc ) )
        : _mm512_bslli_epi128( _mm512_zextsi128_si512( _mm_cvtsi32_si128( ~crc ) ), 12 ),
        b512 = _mm512_broadcast_i32x4( _mm_load_epi32( tab.b512 ) );
    __m128i crc_out;
    __m512i lo;

    if ( size >= 256 ) {
        lo = xor512( load512<reflect>( R, buf ), crc_in );
        __m512i l1 = load512<reflect>( R, buf + 64 );

        const __m512i b1024 = _mm512_broadcast_i32x4( _mm_load_epi32( &tab.b1024 ) );
        size -= 256;
        if ( size >= 256 ) {
            __m512i h0 = load512<reflect>( R, buf + 128 ),
                hi = load512<reflect>( R, buf + 192 );
            const __m512i b2048 = _mm512_broadcast_i32x4( _mm_load_epi32( &tab.b2048 ) );
            size -= 256;
            do {
                buf += 256;
                lo = combine512<reflect>( lo, b2048, load512<reflect>( R, buf ) );
                l1 = combine512<reflect>( l1, b2048, load512<reflect>( R, buf + 64 ) );
                h0 = combine512<reflect>( h0, b2048, load512<reflect>( R, buf + 128 ) );
                hi = combine512<reflect>( hi, b2048, load512<reflect>( R, buf + 192 ) );
                size -= 256;
            } while ( ssize_t( size ) >= 0 );

            buf += 256;
            lo = combine512<reflect>( lo, b1024, h0 );
            l1 = combine512<reflect>( l1, b1024, hi );
            size += 128;
        } else {
            do {
                buf += 128;
                lo = combine512<reflect>( lo, b1024, load512<reflect>( R, buf ) );
                l1 = combine512<reflect>( l1, b1024, load512<reflect>( R, buf + 64 ) );
                size -= 128;
            } while ( ssize_t( size ) >= 0 );

            buf += 128;
        }

        if ( ssize_t( size ) >= -64 ) {
            size += 128;
            lo = combine512<reflect>( lo, b512, l1 );
            goto fold_64_B_loop;
        }

        const __m512i
            b896 = _mm512_load_epi32( &tab.b896 ),
            b384 = _mm512_load_epi32( &tab.b384 );

        __m512i c4 = xor3_512( _mm512_clmulepi64_epi128( lo, b896, reflect ? 1 : 0 ),
            _mm512_clmulepi64_epi128( lo, b896,
            reflect ? 0x10 : 0x11 ),
            _mm512_clmulepi64_epi128( l1, b384, reflect ? 1 : 0 ) );
        c4 = xor3_512( c4, _mm512_clmulepi64_epi128( l1, b384, reflect ? 0x10 : 0x11 ),
            extract512_128<3>( l1 ) );

        __m256i c2 = _mm512_castsi512_si256( _mm512_shuffle_i64x2( c4, c4, 0b01001110 ) );
        c2 = xor256( c2, _mm512_castsi512_si256( c4 ) );
        crc_out = xor128( _mm256_extracti64x2_epi64( c2, 1 ),
            _mm256_castsi256_si128( c2 ) );
        size += 128 - 16;
        goto final_reduction;
    }

    __m128i b;

    // less_than_256
    if ( size >= 32 ) {
        if ( size >= 64 ) {
            lo = xor512( load512<reflect>( R, buf ), crc_in );

            while ( buf += 64, (size -= 64) >= 64 )
                fold_64_B_loop:
            lo = combine512<reflect>( lo, b512, load512<reflect>( R, buf ) );

            // reduce_64B
            const __m512i b384 = _mm512_load_epi32( &tab.b384 );
            __m512i crc512 =
                xor3_512( _mm512_clmulepi64_epi128( lo, b384, reflect ? 1 : 0x11 ),
                _mm512_clmulepi64_epi128( lo, b384, reflect ? 0x10 : 0 ),
                extract512_128<3>( lo ) );
            crc512 = xor512( crc512, _mm512_shuffle_i64x2( crc512, crc512, 0b01001110 ) );
            const __m256i crc256 = _mm512_castsi512_si256( crc512 );
            crc_out = xor128( _mm256_extracti64x2_epi64( crc256, 1 ),
                _mm256_castsi256_si128( crc256 ) );
            size -= 16;
        } else {
            // less_than_64
            crc_out = xor128( load128<reflect>( R, buf ),
                _mm512_castsi512_si128( crc_in ) );
            buf += 16;
            size -= 32;
        }

final_reduction:
        b = _mm_load_epi32( &tab.b128 );

        while ( ssize_t( size ) >= 0 ) {
            // reduction_loop_16B
            crc_out = xor3_128( load128<reflect>( R, buf ),
                _mm_clmulepi64_si128( crc_out, b, reflect ? 1 : 0x11 ),
                _mm_clmulepi64_si128( crc_out, b, reflect ? 0x10 : 0 ) );
            buf += 16;
            size -= 16;
        }
        // final_reduction_for_128

        size += 16;
        if ( size ) {
get_last_two_xmms:
            const __m128i crc2 = crc_out,
                d = load128<reflect>( R, buf + ssize_t( size - 16 ) );
            if ( reflect ) {
                __m128i S = load128( reinterpret_cast< const char* >(shuffle128) + size );
                crc_out = _mm_shuffle_epi8( crc_out, S );
                S = xor128( S, _mm_set1_epi32( 0x80808080 ) );
                crc_out = xor3_128( _mm_blendv_epi8( _mm_shuffle_epi8( crc2, S ), d, S ),
                    _mm_clmulepi64_si128( crc_out, b, 1 ),
                    _mm_clmulepi64_si128( crc_out, b, 0x10 ) );
            } else {
                __m128i S = load128( reinterpret_cast< const char* >(shuffle128) -
                    size_t( size - 16 ) );
                crc_out = _mm_shuffle_epi8( crc_out,
                    xor128( S, _mm_set1_epi32( 0x80808080 ) ) );
                crc_out = xor3_128( _mm_blendv_epi8( _mm_shuffle_epi8( crc2, S ), d, S ),
                    _mm_clmulepi64_si128( crc_out, b, 0 ),
                    _mm_clmulepi64_si128( crc_out, b, 0x11 ) );

            }
        }

done_128:
        __m128i crc_tmp;
        b = _mm_load_epi32( &tab.b64 );
        if ( reflect ) {
            crc_tmp = xor128( _mm_clmulepi64_si128( crc_out, b, 0x00 ),
                _mm_srli_si128( crc_out, 8 ) );
            crc_out = _mm_slli_si128( crc_tmp, 4 );
        } else {
            crc_out = xor128( _mm_clmulepi64_si128( crc_out, b, 0x01 ),
                _mm_slli_si128( crc_out, 8 ) );
            crc_tmp = and128( crc_out, _mm_set_epi64x( ~0U, ~0ULL ) );
            crc_out = _mm_srli_si128( crc_out, 12 );
        }
        crc_out = _mm_clmulepi64_si128( crc_out, b, 0x10 );
        crc_out = xor128( crc_out, crc_tmp );

barrett:
        b = _mm_load_epi32( &tab.b32 );
        crc_tmp = crc_out;
        if ( reflect ) {
            crc_out = and128( crc_out, _mm_set_epi64x( ~0ULL, ~0xFFFFFFFFULL ) );
            crc_out = _mm_clmulepi64_si128( crc_out, b, 0 );
            crc_out = xor2_and_128( crc_out, crc_tmp, _mm_set_epi64x( 0, ~0ULL ) );
            crc_out = xnor3_128( crc_out, crc_tmp,
                _mm_clmulepi64_si128( crc_out, b, 0x10 ) );
            return _mm_extract_epi32( crc_out, 2 );
        } else {
            crc_out = _mm_slli_si128( _mm_clmulepi64_si128( crc_out, b, 0x01 ), 4 );
            crc_out = _mm_slli_si128( _mm_clmulepi64_si128( crc_out, b, 0x11 ), 4 );
            crc_out = xor128( crc_out, crc_tmp );
            return ~_mm_extract_epi32( crc_out, 1 );
        }
    } else {
        // less_than_32
        if ( size > 0 ) {
            if ( size > 16 ) {
                crc_out = xor128( load128<reflect>( R, buf ),
                    _mm512_castsi512_si128( crc_in ) );
                buf += 16;
                size -= 16;
                b = _mm_load_epi32( &tab.b128 );
                goto get_last_two_xmms;
            } else if ( size < 16 ) {
                crc_out = _mm_maskz_loadu_epi8( size_mask[ size - 1 ], buf );
                if ( !reflect )
                    crc_out = _mm_shuffle_epi8( crc_out, _mm512_castsi512_si128( R ) );
                crc_out = xor128( crc_out, _mm512_castsi512_si128( crc_in ) );

                if ( size >= 4 ) {
                    crc_out = _mm_shuffle_epi8
                    ( crc_out, reflect
                        ? load128( reinterpret_cast< const char* >(shift128) + size )
                        : xor128( load128( reinterpret_cast< const char* >(shift128) +
                        16 - size ), _mm_set1_epi32( 0x80808080 ) ) );
                    goto done_128;
                } else {
                    // only_less_than_4
                    /* Shift, zero-filling 5 to 7 of the 8-byte crc_out */
                    crc_out = _mm_shuffle_epi8( crc_out,
                        load128( reflect
                        ? (shift_1_to_3 + 11) + size - 1
                        : shift_1_to_3 + 3 - size ) );
                    goto barrett;
                }
            } else {
                crc_out = xor128( load128<reflect>( R, buf ),
                    _mm512_castsi512_si128( crc_in ) );
                goto done_128;
            }
        } else
            return crc;
    }
}

// Non-template entry point (reflected CRC-32, as used by zlib). force_align_arg_pointer:
// 32-bit callers may not keep the stack aligned.
#if defined(__GNUC__) || defined(__clang__)
__attribute__((force_align_arg_pointer))
#endif
std::uint32_t crc32( const void* data, std::size_t size ) {
    return crc32_avx512<true>( 0, static_cast<const char*>( data ), size, refl32 );
}

} // namespace crc32_avx512_impl

#undef xor512
#undef xor256
#undef xor128
#undef and128

#if defined(__clang__)
    #pragma clang attribute pop
#elif defined(__GNUC__)
    #pragma GCC pop_options
#endif

// ============================================================================
// Dispatcher + portable slicing-by-16 fallback
// ============================================================================
#if defined(_MSC_VER)
namespace {
struct crc32_x86_features { bool avx, avx2_vpclmul, avx512_vpclmul; };
inline crc32_x86_features crc32_detect_x86_features() {
    int r[4] = {};
    __cpuid(r, 0);
    const int max_leaf = r[0];
    if (max_leaf < 1) return {};
    __cpuidex(r, 1, 0);
    const unsigned ecx = static_cast<unsigned>(r[2]);
    const bool osxsave = (ecx & (1u << 27)) != 0;
    const bool pclmul = (ecx & (1u << 1)) != 0;
    const bool avx_hw = (ecx & (1u << 28)) != 0;
    if (!pclmul || !avx_hw || !osxsave) return {};
    const unsigned __int64 xcr0 = _xgetbv(0);
    if ((xcr0 & 0x6) != 0x6) return {};
    if (max_leaf < 7) return { true, false, false };
    __cpuidex(r, 7, 0);
    const unsigned ebx = static_cast<unsigned>(r[1]);
    const unsigned ecx7 = static_cast<unsigned>(r[2]);
    const bool vpclmul = (ecx7 & (1u << 10)) != 0;
    const bool avx512_hw = (ebx & (1u << 16)) && (ebx & (1u << 17)) &&
                           (ebx & (1u << 30)) && (ebx & (1u << 31));
    return { true, ((ebx & (1u << 5)) != 0) && vpclmul,
             avx512_hw && vpclmul && ((xcr0 & 0xE6) == 0xE6) };
}
} // namespace
#endif

namespace {
static constexpr void generate_table( uint32_t( &table )[ 16 ][ 256 ] ) {
    const uint32_t poly = 0xEDB88320;

    // Table[0]: standard CRC-32 table
    for ( uint32_t i = 0; i < 256; ++i ) {
        uint32_t c = i;
        for ( int j = 0; j < 8; ++j )
            c = (c >> 1) ^ (-( int )(c & 1) & poly);
        table[ 0 ][ i ] = c;
    }

    // Table[1..15]
    for ( int t = 1; t < 16; ++t ) {
        for ( int i = 0; i < 256; ++i ) {
            uint32_t c = table[ t - 1 ][ i ];
            table[ t ][ i ] = table[ 0 ][ c & 0xFF ] ^ (c >> 8);
        }
    }
}
} // namespace

uint32_t crc32_sb16::update( const void* data, const size_t& length ) {

#if defined(__GNUC__) || defined(__clang__)
        // CPU-specific implementations are separately targeted functions (see above).
        static const bool AVX512_VPCLMUL = [] {
            __builtin_cpu_init();
            return __builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512vl") &&
                   __builtin_cpu_supports("avx512bw") && __builtin_cpu_supports("avx512dq") &&
                   __builtin_cpu_supports("vpclmulqdq") && __builtin_cpu_supports("pclmul");
        }();
        static const bool AVX2_VPCLMUL = [] {
            __builtin_cpu_init();
            return __builtin_cpu_supports("avx2") && __builtin_cpu_supports("vpclmulqdq") &&
                   __builtin_cpu_supports("pclmul");
        }();
        static const bool AVX_PCLMUL = [] {
            __builtin_cpu_init();
            return __builtin_cpu_supports("avx") && __builtin_cpu_supports("pclmul");
        }();

        // Keep the project implementation as the measured AVX512 fast path.
        if ( length >= 16 && AVX512_VPCLMUL )
            return crc32_avx512_impl::crc32( data, length );
        if ( length >= 128 && AVX2_VPCLMUL )
            return crc32_vpclmul256::crc32( data, length );
        if ( length >= 64 && AVX_PCLMUL )
            return crc32_pclmul_avx::crc32( data, length );
#elif defined(_MSC_VER)
        static const crc32_x86_features features = crc32_detect_x86_features();
        static const bool AVX512_VPCLMUL = features.avx512_vpclmul;
        static const bool AVX2_VPCLMUL = features.avx2_vpclmul;
        static const bool AVX_PCLMUL = features.avx;
        if ( length >= 16 && AVX512_VPCLMUL ) return crc32_avx512_impl::crc32( data, length );
        if ( length >= 128 && AVX2_VPCLMUL ) return crc32_vpclmul256::crc32( data, length );
        if ( length >= 64 && AVX_PCLMUL ) return crc32_pclmul_avx::crc32( data, length );
#endif
        // Static variables initializes once making them perfect for reducing overhead
        static uint32_t table[ 16 ][ 256 ];
        [[maybe_unused]] static bool init = [] {
            generate_table( table );
            return true;
        }();

        const uint8_t* __restrict__ p = ( const uint8_t* )data;

        uint32_t crc = 0xFFFFFFFFu;

        const uint8_t* end = p + length;

        // Process 16 bytes at a time
        while ( p + 16 <= end ) {
            crc ^= *( const uint32_t* )p;
            const uint32_t d1 = *( const uint32_t* )(p + 4);
            const uint32_t d2 = *( const uint32_t* )(p + 8);
            const uint32_t d3 = *( const uint32_t* )(p + 12);

            crc =
                // From d0
                (table[ 15 ][ (crc) & 0xFF ] ^
                table[ 14 ][ (crc >> 8) & 0xFF ] ^
                table[ 13 ][ (crc >> 16) & 0xFF ] ^
                table[ 12 ][ (crc >> 24) & 0xFF ]) ^
                // From d1
                (table[ 11 ][ (d1) & 0xFF ] ^
                table[ 10 ][ (d1 >> 8) & 0xFF ] ^
                table[ 9 ][ (d1 >> 16) & 0xFF ] ^
                table[ 8 ][ (d1 >> 24) & 0xFF ]) ^
                // From d2
                (table[ 7 ][ (d2) & 0xFF ] ^
                table[ 6 ][ (d2 >> 8) & 0xFF ] ^
                table[ 5 ][ (d2 >> 16) & 0xFF ] ^
                table[ 4 ][ (d2 >> 24) & 0xFF ]) ^
                // From d3
                (table[ 3 ][ (d3) & 0xFF ] ^
                table[ 2 ][ (d3 >> 8) & 0xFF ] ^
                table[ 1 ][ (d3 >> 16) & 0xFF ] ^
                table[ 0 ][ (d3 >> 24) & 0xFF ]);

            p += 16;
        }

        if ( p + 8 <= end ) {
            crc ^= *( const uint32_t* )p;
            const uint32_t d1 = *( const uint32_t* )(p + 4);

            crc =
                (table[ 7 ][ (crc) & 0xFF ] ^
                table[ 6 ][ (crc >> 8) & 0xFF ] ^
                table[ 5 ][ (crc >> 16) & 0xFF ] ^
                table[ 4 ][ (crc >> 24) & 0xFF ]) ^

                (table[ 3 ][ (d1) & 0xFF ] ^
                table[ 2 ][ (d1 >> 8) & 0xFF ] ^
                table[ 1 ][ (d1 >> 16) & 0xFF ] ^
                table[ 0 ][ (d1 >> 24) & 0xFF ]);

            p += 8;
        }

        if ( p + 4 <= end ) {
            crc ^= *( const uint32_t* )p;
            crc =
                (table[ 3 ][ (crc) & 0xFF ] ^
                table[ 2 ][ (crc >> 8) & 0xFF ] ^
                table[ 1 ][ (crc >> 16) & 0xFF ] ^
                table[ 0 ][ (crc >> 24) & 0xFF ]);

            p += 4;
        }

        // Remaining bytes
        while ( p < end )
            crc = table[ 0 ][ (crc ^ *p++) & 0xFF ] ^ (crc >> 8);

        return crc ^ 0xFFFFFFFFu;
}
