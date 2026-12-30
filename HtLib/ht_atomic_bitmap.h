#pragma once

#ifndef HT_ATOMIC_BITMAP_H
#define HT_ATOMIC_BITMAP_H

#include <ht_core_types.h>
#include <ht_vec_types.h>
#include <System/sys_sync.h>
#include <span>

#include <ht_memory.h>

// NOTE: all our bmps use the following convention: 0 == free; 1 == taken

struct atomic_bitmap
{
    struct hndl32
    {
        u32 firstSlotIdx    : 25    = 0; // NOTE: 32 million slots !
        u32 sizeInSlots     : 7     = 0; // NOTE: it goes from 1 to 64 !

        constexpr bool operator==( const hndl32& ) const = default;
        constexpr operator bool() const { return hndl32{} != *this; }
    };

    std::span<atomic_u64>   bmp         = {};
    //atomic_u64              slotsInUse  = 0;

    atomic_bitmap() = default;
    atomic_bitmap( std::span<atomic_u64> mem ) : bmp{ mem } { HT_ASSERT( std::size( mem ) * 64 <= ( 1ull << 25 ) ); }

    hndl32 Alloc( u32 sizeInSlots )
    {
        for( atomic_u64& qword : bmp )
        {
            u64 originalVal = SysAtomicRead64<sys_fence_t::NONE>( &qword );
            for( ;; )
            {
                // NOTE: Find...RunMask64 funcs work with our inverse conventions, ie 1 is taken 0 is free
                u64 currMask = FindNBitRunMask( ~originalVal, sizeInSlots );
                if( 0 == currMask ) break;

                u64 newVal = originalVal ^ currMask;
                const u64 seenVal = SysAtomicCas64<sys_fence_t::ACQ>( &qword, newVal, originalVal );
                if( seenVal == originalVal )
                {
                    u32 slotIdx = ( u32 )( &qword - &bmp[ 0 ] ) * 64 + ( u32 ) std::countr_zero( currMask );

                    //SysAtomicAdd64<sys_fence_t::NONE>( &slotsInUse, sizeInSlots );

                    return { .firstSlotIdx = slotIdx, .sizeInSlots = sizeInSlots };
                }

                originalVal = seenVal;
            }
        }

        return {};
    }

    void Free( hndl32 hAlloc )
    {
        u64 qwordIdx    = hAlloc.firstSlotIdx >> 6;
        u64 fstBitIdx   = hAlloc.firstSlotIdx & 63;

        u64 slotRunMask =  ~0ull >> ( 64 - hAlloc.sizeInSlots );
        u64 freeMask    = slotRunMask << fstBitIdx;

        //SysAtomicAdd64<sys_fence_t::NONE>( &slotsInUse, -std::popcount( slotRunMask ) );
        SysAtomicAnd64<sys_fence_t::REL>( &bmp[ qwordIdx ], ~freeMask );
    }
};

struct simd_bitmap
{
    struct hndl32
    {
        u32 firstSlotIdx    : 21   = 0; // NOTE: 2 million slots ! ie 8 GBs at 4 KBs min per page/slot
        u32 sizeInSlots     : 9    = 0; // NOTE: it goes from 1 to 256 !

        constexpr bool operator==( const hndl32& ) const = default;
        constexpr operator bool() const { return hndl32{} != *this; }
    };

    std::span<u256_t> bmp = {};

    hndl32 Alloc( u32 sizeInSlots )
    {
        for( u256_t& qqword : bmp ) // NOTE: Quad Quad Word
        {
            if( ~u256{} == qqword ) continue;

            u256 runMask = FindNBitRunMask( ~qqword, sizeInSlots );
            if( u256{} != runMask )
            {
                qqword |= runMask;

                u32 slotIdx = ( u32 )( &qqword - &bmp[ 0 ] ) * 256 + ( u32 ) ht::countr_zero( runMask );
                return { .firstSlotIdx = slotIdx, .sizeInSlots = sizeInSlots };
            }
        }

        return {};
    }

    void Free( hndl32 hAlloc )
    {
        u64     qqwordBinIdx    = hAlloc.firstSlotIdx >> 8;
        u64     qqwordBitIdx    = hAlloc.firstSlotIdx & 255;
        u256    toFreeMask      = ( ~u256{} >> ( 256 - hAlloc.sizeInSlots ) ) << qqwordBitIdx;
        bmp[ qqwordBinIdx ] &= ~toFreeMask;
    }
};


// NOTE: for a high perf bmp allocator we might wanna not just cache align stuff
// ( like our block allocator does already ), but also use SIMD256 or more to search for free slots.
// We might also want a 2nd layer bmp to speed the search

#endif //!HT_ATOMIC_BITMAP_H