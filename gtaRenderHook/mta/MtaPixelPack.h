// This is an open source non-commercial project. Dear PVS-Studio, please check
// it. PVS-Studio Static Code Analyzer for C, C++ and C#: http://www.viva64.com
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined( _MSC_VER ) && ( defined( _M_IX86 ) || defined( _M_X64 ) )
#include <emmintrin.h>
#define MTA_PIXEL_PACK_SSE2 1
#else
#define MTA_PIXEL_PACK_SSE2 0
#endif

// Whole-row 32-bit pixel packing for the frame and depth transfers; SSE2 works on 4 pixels per step, the tail stays scalar.
namespace MtaPixelPack
{
    inline void ForceOpaqueAlphaRow( const unsigned char* src, unsigned char* dst, size_t pixelCount )
    {
        const size_t byteCount = pixelCount * 4u;
        size_t x = 0;
#if MTA_PIXEL_PACK_SSE2
        const __m128i alphaMask = _mm_set1_epi32( static_cast<int>( 0xFF000000u ) );
        for ( ; x + 16u <= byteCount; x += 16u )
        {
            const __m128i v = _mm_loadu_si128( reinterpret_cast<const __m128i*>( src + x ) );
            _mm_storeu_si128( reinterpret_cast<__m128i*>( dst + x ), _mm_or_si128( v, alphaMask ) );
        }
#endif
        for ( ; x < byteCount; x += 4u )
        {
            uint32_t v = 0;
            std::memcpy( &v, src + x, sizeof( v ) );
            v |= 0xFF000000u;
            std::memcpy( dst + x, &v, sizeof( v ) );
        }
    }

    inline void SwapRedBlueRow( const unsigned char* src, unsigned char* dst, size_t pixelCount )
    {
        const size_t byteCount = pixelCount * 4u;
        size_t x = 0;
#if MTA_PIXEL_PACK_SSE2
        const __m128i rbMask = _mm_set1_epi32( 0x00FF00FF );
        const __m128i gMask = _mm_set1_epi32( 0x0000FF00 );
        const __m128i aMask = _mm_set1_epi32( static_cast<int>( 0xFF000000u ) );
        for ( ; x + 16u <= byteCount; x += 16u )
        {
            const __m128i v = _mm_loadu_si128( reinterpret_cast<const __m128i*>( src + x ) );
            const __m128i rb = _mm_and_si128( v, rbMask );
            const __m128i swapped = _mm_or_si128( _mm_slli_epi32( rb, 16 ), _mm_srli_epi32( rb, 16 ) );
            const __m128i keep = _mm_or_si128( _mm_and_si128( v, gMask ), _mm_and_si128( v, aMask ) );
            _mm_storeu_si128( reinterpret_cast<__m128i*>( dst + x ), _mm_or_si128( swapped, keep ) );
        }
#endif
        for ( ; x < byteCount; x += 4u )
        {
            uint32_t source = 0;
            std::memcpy( &source, src + x, sizeof( source ) );
            const uint32_t packed = ( source & 0x0000FF00u ) | ( ( source << 16 ) & 0x00FF0000u ) |
                                    ( ( source >> 16 ) & 0x000000FFu ) | ( source & 0xFF000000u );
            std::memcpy( dst + x, &packed, sizeof( packed ) );
        }
    }

    inline void SwapRedBlueForceOpaqueRow( const unsigned char* src, unsigned char* dst, size_t pixelCount )
    {
        const size_t byteCount = pixelCount * 4u;
        size_t x = 0;
#if MTA_PIXEL_PACK_SSE2
        const __m128i rbMask = _mm_set1_epi32( 0x00FF00FF );
        const __m128i gMask = _mm_set1_epi32( 0x0000FF00 );
        const __m128i alphaMask = _mm_set1_epi32( static_cast<int>( 0xFF000000u ) );
        for ( ; x + 16u <= byteCount; x += 16u )
        {
            const __m128i v = _mm_loadu_si128( reinterpret_cast<const __m128i*>( src + x ) );
            const __m128i rb = _mm_and_si128( v, rbMask );
            const __m128i swapped = _mm_or_si128( _mm_slli_epi32( rb, 16 ), _mm_srli_epi32( rb, 16 ) );
            const __m128i keep = _mm_or_si128( _mm_and_si128( v, gMask ), alphaMask );
            _mm_storeu_si128( reinterpret_cast<__m128i*>( dst + x ), _mm_or_si128( swapped, keep ) );
        }
#endif
        for ( ; x < byteCount; x += 4u )
        {
            uint32_t source = 0;
            std::memcpy( &source, src + x, sizeof( source ) );
            const uint32_t packed = ( source & 0x0000FF00u ) | ( ( source << 16 ) & 0x00FF0000u ) |
                                    ( ( source >> 16 ) & 0x000000FFu ) | 0xFF000000u;
            std::memcpy( dst + x, &packed, sizeof( packed ) );
        }
    }
}
