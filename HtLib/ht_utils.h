#pragma once

#ifndef HT_UTILS_H
#define HT_UTILS_H

#include <new>
#include <bit>
#include <span>
#include <immintrin.h>

#include <ht_core_types.h>
#include <ht_vec_types.h>
#include <ht_error.h>

constexpr u64 GB = 1ull << 30;
constexpr u64 MB = 1ull << 20;
constexpr u64 KB = 1ull << 10;

constexpr float NS_TO_MS = 1.0e-6f;

template<typename T>
constexpr bool IsStructZero( const T& inStruct )
{
    // NOTE: make the user aware of hidden padding
    static_assert( std::has_unique_object_representations_v<T> );
    constexpr u8 ZERO_STRUCT_MEM[ sizeof( T ) ] = {};
    i32 memCmpRes = std::memcmp( &inStruct, ZERO_STRUCT_MEM, sizeof( T ) );
    return 0 == memCmpRes;
}

constexpr void ZeroStruct( auto& inStruct ) { std::memset( &inStruct, 0, sizeof( inStruct ) ); }

constexpr bool IsPowOf2( u64 addr ) { return !( addr & ( addr - 1 ) ); }
constexpr u64 FwdAlignPot( u64 addr, u64 alignment )
{
    HT_ASSERT( IsPowOf2( alignment ) );
    return ( addr + ( alignment - 1 ) ) & ~( alignment - 1 );
}
constexpr u64 BwdAlignPot( u64 addr, u64 alignment )
{
    HT_ASSERT( IsPowOf2( alignment ) );
    return addr & ~( alignment - 1 );
}
constexpr bool IsAlignedToPot( u64 addr, u64 alignment ) { return !( addr & ( alignment - 1 ) ); }
// NOTE: works for any alignment, not just power-of-2 (e.g. struct strides like 44)
constexpr u64 FwdAlignGeneric( u64 addr, u64 align ) { return ( ( addr + align - 1 ) / align ) * align; }
constexpr bool IsMultipleOfPow2( u64 num, u64 div )
{
    HT_ASSERT( IsPowOf2( div ) );
    return 0 == ( num & ( div - 1 ) );
}

constexpr u64 HT_CACHE_LINE_SZ = std::hardware_destructive_interference_size;

#define HT_CACHE_ALIGN alignas( HT_CACHE_LINE_SZ )

constexpr u64 BIT_NPOS = ~u64{ 0 };
constexpr u32 BIT_NPOS_32 = ~u32{ 0 };

// NOTE: mask 0b0010'0111 + 1 -> 0b0010'1000 & ~mask -> 0b0000'1000
constexpr u64 FirstUnsetMask64( u64 mask ) { return ~mask & ( mask + 1 ); }
// NOTE: mask 0b0011'0100, -mask 0b1100'1100, AND -> 0b0000'0100
// NOTE: 1 bit run case; 0 for an empty mask
constexpr u64 FirstSetMask64( u64 mask ) { return mask & ( 0ull - mask ); }

// NOTE: bit_floor is 1 << Log2Floor( mask ), ie lzcnt/ bsr
// mask 0b0011'0100, top 1 sits at idx 5, so 1 << 5 -> 0b0010'0000
// 0 for an empty mask
constexpr u64 LastSetMask64( u64 mask ) { return std::bit_floor( mask ); }

// NOTE: 0b11 * lowest bit ( 0b0000'0010 ) -> 0b0000'0110, mul by a pow2 == shl by its idx
constexpr u64 First2BitRunMask64( u64 mask ) { return 0b11ull * FirstSetMask64( mask &= mask >> 1 ); }

// NOTE: 0b111 * 0b0000'1000 -> 0b0011'1000
constexpr u64 First3BitRunMask64( u64 mask )
{
    u64 mask1 = mask & ( mask >> 1 );
    u64 mask2 = mask1 & ( mask >> 2 );
    return 0b111ull * FirstSetMask64( mask2 );
}

constexpr u64 First4BitRunMask64( u64 mask )
{
    mask &= mask >> 1;
    mask &= mask >> 2;
    return 0b1111ull * FirstSetMask64( mask );
}

constexpr u64 FindSmall14RunMask64( u64 mask, u64 runLen ) // NOTE: same as 1-4 from above
{
    HT_ASSERT( ( runLen >= 1 ) && ( runLen <= 4 ) );

    u64 shift0  = runLen >> 1;
    u64 shift1  = ( runLen - shift0 ) >> 1;
    mask        &= mask >> shift0;
    mask        &= mask >> shift1;
    return ( ( 1ull << runLen ) - 1 ) * FirstSetMask64( mask );
}
// NOTE: hacker's delight https://github.com/hcs0/Hackers-Delight/blob/master/ffstr1.c.txt ffstr12
constexpr u64 FindNBitRunMask64( u64 mask, u64 runLen )
{
    HT_ASSERT( runLen > 0 && runLen <= 64 );

    u64 folded  = mask;
    u64 foldLen = runLen;
    // NOTE: log2( bit_width( u64 ) ) == 6
    for( u64 foldIdx = 0; foldIdx < 6; ++foldIdx ) //while( foldLen > 1 )
    {
        u64 foldShift   = foldLen >> 1;
        folded          &= folded >> foldShift;
        foldLen         -= foldShift;
    }
    return ( BIT_NPOS >> ( 64 - runLen ) ) * FirstSetMask64( folded );
}

/*
// NOTE: taken from https://github.com/freebsd/freebsd-src/blob/main/sys/sys/bitstring.h#L271-L312
constexpr u64 FindNBitRunStart( std::span<const u64>, u64 hintStart, u64 bitRunLen, size_t _size, int _match )
{
    HT_ASSERT( bitRunLen );

    bitstr_t *_curbitstr, _mask, _test;
    size_t _last, _shft, _maxshft;
    ssize_t _value;

    if( hintStart + _size > bitRunLen || bitRunLen <= 0 ) return ~0ull;

    _mask = _match ? _BITSTR_MASK : 0;
    _maxshft = _bit_idx(_size - 1) == 0 ? _size : (int)_BITSTR_BITS;
    _value = hintStart;
    _curbitstr = _bitstr + _bit_idx(hintStart);
    _test = ~(_BITSTR_MASK << _bit_offset(hintStart));

    for ( _last = _size - 1, _test |= _mask ^ *_curbitstr;
        !(_bit_idx(_last) == 0 && (_test & _bit_make_mask(0, _last)) == 0);
        _last -= _BITSTR_BITS, _test = _mask ^ *++_curbitstr )
    {
        if( 0 == _test ) continue;
        // Shrink-left every 0-area in _test by maxshft-1 bits.
        for( _shft = _maxshft; ( _shft > 1 ) && ( 0 != ( _test & ( _test + 1 ) ) ); _shft = ( _shft + 1 ) / 2 )
        {
            _test |= _test >> _shft / 2;
        }

        // Find the start of the first 0-area in _test.
        _last = ffsl(~(_test >> 1));
        _value = ( _curbitstr - _bitstr ) * _BITSTR_BITS + _last;
        // If there's insufficient space left, give up.
        if( _value + _size > bitRunLen )
        {
            _value = ~0ull;
            break;
        }
        _last += _size - 1;
        // If a solution is contained in _test, success!
        if( 0 == _bit_idx( _last ) ) break;
        // A solution here needs bits from the next word.
    }
    return _value;
}
*/

constexpr u64 Log2Floor( u64 num ) { return std::bit_width( num ) - 1; }
constexpr u64 Log2Ceil( u64 num ) { return std::bit_width( num ); }
constexpr u64 NextPow2( u64 num ) { return 1ull << Log2Ceil( num ); }

inline u32 HwRandSeed32()
{
    u32 seed = 0;
    for( ; 1 != _rdseed32_step( &seed ); );
    return seed;
}

inline u64 HwRandSeed64()
{
    u64 seed = 0;
    for( ; 1 != _rdseed64_step( &seed ); );
    return seed;
}

// NOTE: bmp 1 == taken, 0 == free
// NOTE: start as in 0th bit of the run
constexpr u64 FindRunStartInBitmap( std::span<const u64> bmp, u64 inRunLen )
{
    HT_ASSERT( ( std::size( bmp ) >= inRunLen ) && ( 0 < inRunLen ) );

    u64 runLen      = 0;
    u64 runStart    = 0;

    for( u64 qwordIndex = 0; qwordIndex < std::size( bmp ); ++qwordIndex )
    {
        u64 freeMask = ~bmp[ qwordIndex ];   // NOTE: easier alog; 1 == free
        u64 firstBitIdx = qwordIndex * 64;

        /*
        freeMask   = 0b0011'0011      runs at bits 0-1 and 4-5

        lsbFreeBit = 0b0000'0001      BLSI, isolates lowest set bit
        endRunMark = 0b0011'0100      +1 carried through bits 0,1, stopped at bit 2

        countr_zero( freeMask )   = 0   run starts here
        countr_zero( endRunMark ) = 2   run ends here (exclusive)
        length = 2 - 0 = 2

        freeMask &= endRunMark  ->  0b0011'0000    run 1 gone
        */
        while( 0 != freeMask )
        {
            u64 lsbFreeMask     = freeMask & ( 0ull - freeMask );
            u64 endMarkMask     = freeMask + lsbFreeMask;
            u64 localRunStart   = std::countr_zero( freeMask );
            u64 localRunLength  = std::countr_zero( endMarkMask ) - localRunStart;

            const bool canGlueToMainRun = ( 0 == localRunStart ) && ( 0 != runLen );
            runStart    = canGlueToMainRun ? runStart                : firstBitIdx + localRunStart;
            runLen      = canGlueToMainRun ? runLen + localRunLength : localRunLength;

            if( runLen >= inRunLen ) return runStart;

            freeMask &= endMarkMask;
        }
        // NOTE: we didn't find a run long enough,
        // and we didn't reach the end of current qword ( means it has holes ); so we reset
        runLen = ( ( runStart + runLen ) == ( firstBitIdx + 64 ) ) ? runLen : 0;
    }

    return BIT_NPOS;
}

namespace ht
{
    inline u32 pdep( u32 src, u32 mask ) { return _pdep_u32( src, mask ); }
    inline u64 pdep( u64 src, u64 mask ) { return _pdep_u64( src, mask ); }
    inline u32 pext( u32 src, u32 mask ) { return _pext_u32( src, mask ); }
    inline u64 pext( u64 src, u64 mask ) { return _pext_u64( src, mask ); }
}

// NOTE: from https://github.com/Forceflow/libmorton/blob/main/include/libmorton/morton_BMI.h
// NOTE: https://www.forceflow.be/2016/11/25/using-the-bmi2-instruction-set-to-encode-decode-morton-codes/
constexpr u64 BMI_2D_X_MASK = 0x5555555555555555;
constexpr u64 BMI_2D_Y_MASK = 0xAAAAAAAAAAAAAAAA;

template<UINT_T morton_t, UINT_T comp_t>
morton_t MortonEncode2D( comp_t x, comp_t y )
{
    HT_ASSERT( ( 2 * std::bit_width( x | y ) ) <= ( 8 * sizeof( morton_t ) ) );

    return ht::pdep( ( morton_t ) x, ( morton_t ) BMI_2D_X_MASK )
        | ht::pdep( ( morton_t ) y, ( morton_t ) BMI_2D_Y_MASK );
}

template<UINT_T morton_t, UVEC_T vec_t>
morton_t MortonEncode2D( vec_t v ) { return MortonEncode2D<morton_t>( v.x, v.y ); }

template<UVEC_T vec_t, UINT_T morton_t>
vec_t MortonDecode2D( morton_t m )
{
    using comp_t = std::remove_cvref_t<decltype( vec_t{}.x )>;
    HT_ASSERT( std::bit_width( m ) <= ( 2 * 8 * sizeof( comp_t ) ) );

    return {
        ( comp_t ) ht::pext( m, ( morton_t ) BMI_2D_X_MASK ),
        ( comp_t ) ht::pext( m, ( morton_t ) BMI_2D_Y_MASK )
    };
}

constexpr u64 BMI_3D_X_MASK = 0x9249249249249249;
constexpr u64 BMI_3D_Y_MASK = 0x2492492492492492;
constexpr u64 BMI_3D_Z_MASK = 0x4924924924924924;

template<UINT_T morton_t, UINT_T comp_t>
morton_t MortonEncode3D( comp_t x, comp_t y, comp_t z )
{
    HT_ASSERT( ( 3 * std::bit_width( x | y | z ) ) <= ( 8 * sizeof( morton_t ) ) );

    return ht::pdep( ( morton_t ) x, ( morton_t ) BMI_3D_X_MASK )
        | ht::pdep( ( morton_t ) y, ( morton_t ) BMI_3D_Y_MASK )
        | ht::pdep( ( morton_t ) z, ( morton_t ) BMI_3D_Z_MASK );
}

template<UINT_T morton_t, UVEC_T vec_t>
morton_t MortonEncode3D( vec_t v ) { return MortonEncode3D<morton_t>( v.x, v.y, v.z ); }

template<UVEC_T vec_t, UINT_T morton_t>
vec_t MortonDecode3D( morton_t m )
{
    using comp_t = std::remove_cvref_t<decltype( vec_t{}.x )>;
    HT_ASSERT( std::bit_width( m ) <= ( 3 * 8 * sizeof( comp_t ) ) );

    return {
        ( comp_t ) ht::pext( m, ( morton_t ) BMI_3D_X_MASK ),
        ( comp_t ) ht::pext( m, ( morton_t ) BMI_3D_Y_MASK ),
        ( comp_t ) ht::pext( m, ( morton_t ) BMI_3D_Z_MASK ),
    };
}

template<UINT_T U>
constexpr U SIGN_BIT = ~( U( ~0 ) >> 1 );

constexpr u32 GetImgMipCount( u32 width, u32 height )
{
    // NOTE: 1 + floor( log2 () ) == bit_width
    return ( u32 ) std::bit_width( std::max( width, height ) );
}

#endif // !HT_UTILS_H
