#pragma once

#include <cstddef>
#include <cstdint>

// CRC-32/ISO-HDLC (zlib compatible). Implementation (including all SIMD variants and the
// run-time CPU dispatch) lives in CRC32.cpp.
class crc32_sb16 {
public:
    static uint32_t update( const void* data, const size_t& length );
};
