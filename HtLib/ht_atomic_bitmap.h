#pragma once

#ifndef HT_ATOMIC_BITMAP_H
#define HT_ATOMIC_BITMAP_H

#include <ht_core_types.h>
#include <ht_vec_types.h>
#include <System/sys_sync.h>
#include <span>

#include <ht_memory.h>

struct atomic_bitmap
{
    struct hndl
    {
        u32 firstSlotIdx    : 25    = 0; // NOTE: 32 million slots !
        u32 sizeInSlots     : 7     = 0; // NOTE: it goes from 1 to 64 !

        constexpr bool operator==( const hndl& ) const = default;
        constexpr operator bool() const { return hndl{} != *this; }
    };

    // NOTE: 0 means free; 1 means taken
    std::span<atomic_u64>   bmp         = {};
    //atomic_u64              slotsInUse  = 0;

    atomic_bitmap() = default;
    atomic_bitmap( std::span<atomic_u64> mem ) : bmp{ mem } { HT_ASSERT( std::size( mem ) * 64 <= ( 1ull << 25 ) ); }

    hndl Alloc( u32 sizeInSlots )
    {
        for( atomic_u64& qword : bmp )
        {
            u64 originalVal = SysAtomicRead64<sys_fence_t::NONE>( &qword );
            for( ;; )
            {
                // NOTE: Find...RunMask64 funcs work with our inverse conventions, ie 1 is taken 0 is free
                u64 currMask = FindNBitRunMask64( ~originalVal, sizeInSlots );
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

    void Free( hndl hAlloc )
    {
        u64 qwordIdx    = hAlloc.firstSlotIdx >> 6;
        u64 fstBitIdx   = hAlloc.firstSlotIdx & 63;

        u64 slotRunMask =  ~0ull >> ( 64 - hAlloc.sizeInSlots );
        u64 freeMask    = slotRunMask << fstBitIdx;

        //SysAtomicAdd64<sys_fence_t::NONE>( &slotsInUse, -std::popcount( slotRunMask ) );
        SysAtomicAnd64<sys_fence_t::REL>( &bmp[ qwordIdx ], ~freeMask );
    }
};

// NOTE: for a high perf bmp allocator we might wanna not just cache align stuff
// ( like our block allocator does already ), but also use SIMD256 or more to search for free slots.
// We might also want a 2nd layer bmp to speed the search
struct simd256_slot_bitmap
{
    // NOTE: zero means free; 1 means taken
    std::span<u64x4>        bmp              = {};

    simd256_slot_bitmap() = default;
    simd256_slot_bitmap( u64 elemCount ) : bmp{ ht_virtual_new_array<u64x4>( ( elemCount + 255 ) / 256 ) } {}

    u64 Alloc()
    {
        for( u64x4& qword4 : bmp )
        {
            bool4 mask4 = ht::vec_cast<bool4>( ~0ull == qword4 );
            if( ht::all( mask4 ) ) continue;
            // NOTE: essentially bool4: 0b0000'DATA & 0b0000'1111
            u32 laneBits            = std::bit_cast<u8>( mask4 ) & 0xF;
            u32 firstLaneWithFree   = std::countr_one( laneBits );
            u64 freeSlotIdx         = std::countr_one( qword4[ firstLaneWithFree ] );

            qword4[ firstLaneWithFree ] |= qword4[ firstLaneWithFree ] + 1;

            return ( &qword4 - &bmp[ 0 ] ) * 256 + firstLaneWithFree * 64 + freeSlotIdx;
        }

        return ~0ull;
    }

    void Free( u64 slotIdx )
    {
        u64 qword4BucketIdx = slotIdx / 256;
        u64 qword4LaneIdx   = ( slotIdx / 64 ) & 3;
        u64 qwordBitIdx     = slotIdx & 63;
        bmp[ qword4BucketIdx ][ qword4LaneIdx ] &= ~( 1ull << qwordBitIdx );
    }
};

#endif //!HT_ATOMIC_BITMAP_H