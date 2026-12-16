#pragma once

#ifndef HELLTECH_HPK_CONTAINERS_H
#define HELLTECH_HPK_CONTAINERS_H

#include <ht_core_types.h>
#include <ht_error.h>
#include <ht_array.h>
#include <ht_hash.h>

#include "hp_types_internal.h"

struct bit_stream
{
    borrowed_array<u64>	qwords          = {};
    u64					cursorInBits    = 0;  // NOTE: lsb

    auto begin( this auto&& self ) { return std::data( self.qwords ); }
    auto end( this auto&& self ) { return std::data( self.qwords ) + ( ( self.cursorInBits + 63 ) >> 6 ); }

    void Reset() { qwords.resize( 0 ); cursorInBits = 0; }

    void AppendBits( u32 inBitStream, u32 bitDepth )
    {
        HT_ASSERT( bitDepth < 64 );
        u64     bitStream           = u64( inBitStream ) & ( ( 1ull << bitDepth ) - 1 );

        u64     qwBucket            = cursorInBits >> 6;
        u32     bitOffset           = cursorInBits & 63;
        u32     howManyBitWillFit   = 64 - bitOffset;
        bool    carryOver           = bitDepth > howManyBitWillFit;

        if( u64 sz = std::size( qwords ); sz <= ( qwBucket + u64( carryOver ) ) )
        {
            qwords.resize( sz + 64, 0 );
        }

        qwords[ qwBucket ] |= bitStream << bitOffset;
        if( carryOver )
        {
            qwords[ qwBucket + 1 ] |= ( bitStream >> howManyBitWillFit );
        }

        cursorInBits += bitDepth;
    }
};

template<TRIVIAL_T T>
struct concurrent_virtual_array
{
    T*          mem             = nullptr;
    u64         maxCapInBytes   = 0;
    atomic_u64  elemCount       = 0;
    atomic_u64  commitedInBytes = 0;

    concurrent_virtual_array() = default;

    concurrent_virtual_array( u64 capInBytes ) :
        mem{ ( T* ) ht_os_virtual_reserve( capInBytes ) }, maxCapInBytes{ capInBytes } {}

    auto*   data( this auto&& self )    { return ( ht_const_like_ptr<T, decltype( self )> ) self.mem; }
    auto    begin( this auto&& self )   { return std::data( self ); }
    auto    end( this auto&& self )     { return std::data( self ) + std::size( self ); }
    u64     size( this const concurrent_virtual_array& self ) { return self.elemCount; }

    std::span<T> append_range( this concurrent_virtual_array& self, std::span<const T> r )
    {
        u64 firstIdx = SysAtomicAdd64<sys_fence_t::REL>( &self.elemCount, std::size( r ) );
        HT_ASSERT( ( ( firstIdx + std::size( r ) ) * sizeof( T ) ) <= self.maxCapInBytes );

        u64 endInBytes  = FwdAlignPot( ( firstIdx + std::size( r ) ) * sizeof( T ), OS_RESERVE_PAGE_SIZE_IN_BYTES );
        u64 committed   = SysAtomicRead64<sys_fence_t::ACQ>( &self.commitedInBytes );
        if( committed < endInBytes )
        {
            ht_os_virtual_commit( ( u8* ) self.mem + committed, endInBytes - committed );
            SysAtomicMax64<sys_fence_t::REL>( &self.commitedInBytes, endInBytes );
        }

        return { ht::ranges::copy( r, self.mem + firstIdx ), std::size( r ) };
    }
    T& push_back( this concurrent_virtual_array& self, const T& v ) { return self.append_range( { &v, 1 } )[ 0 ]; }
};


constexpr u64 MAX_CELL_MAP_SLOTS = 1024;
static_assert( IsPowOf2( MAX_CELL_MAP_SLOTS ) );

// NOTE: we default construct at the minuscule cost of virtual space bc we don't want to handle the case
// when multiple threads need to use a slot that is not initialized
template<TRIVIAL_T T, u64 BYTES = 256 * MB>
struct hpk_slot
{
    atomic_u64                   key    = ~0ull;
    concurrent_virtual_array<T>  elems  = { BYTES };
};

// NOTE: inspired by https://preshing.com/20130605/the-worlds-simplest-lock-free-hash-table/
template<TRIVIAL_T T, u64 ELEM_BYTES = 256 * MB, u64 NUM_SLOTS_MAP = MAX_CELL_MAP_SLOTS>
struct hpk_concurrent_slot_map
{
    using slot_t = hpk_slot<T, ELEM_BYTES>;
    // NOTE: these are single use; once claimed we can't reclaim which is enough for our purposes
    std::array<slot_t, NUM_SLOTS_MAP> slots = {};

    // NOTE( cpp-rant ): apparently it doesn't let us return a *const properly
    concurrent_virtual_array<T>& GetOrClaimSlot( const u64 key )
    {
        u64 hashed = PcgHash64( key );
        for( u64 slotsVisited = 0; slotsVisited < std::size( slots ); ++slotsVisited )
        {
            u64 slotIdx = ( hashed + slotsVisited ) & ( std::size( slots ) - 1 );
            slot_t& slot = slots[ slotIdx ];

            u64 prevKey = SysAtomicRead64<sys_fence_t::NONE>( &slot.key );
            if( ~0ull == prevKey )
            {
                prevKey = SysAtomicCas64<sys_fence_t::NONE>( &slot.key, key, ~0ull );
            }

            if( ( ~0ull == prevKey ) || ( key == prevKey ) ) return slot.elems;
        }

        HT_ASSERT( 0 && "SlotMap is full" );
        //return nullptr;
    }
};

#endif //!HELLTECH_HPK_CONTAINERS_H