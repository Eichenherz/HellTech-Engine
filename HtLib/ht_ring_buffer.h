#pragma once

#ifndef HT_RING_BUFFER_H
#define HT_RING_BUFFER_H

#include <ht_core_types.h>
#include <ht_utils.h>
#include <ht_mem_arena.h>
#include <System/sys_sync.h>

template<typename RING_T, typename T>
concept ring_buffer_t = requires( RING_T& ring, const T& val, T& out, bool( *PfnIsPoppable )( const T& ) )
{
    { ring.TryEmplace( val ) }              -> std::same_as<bool>;
    { ring.TryPush( val ) }                 -> std::same_as<bool>;
    { ring.TryPop( out ) }                  -> std::same_as<bool>;
    { ring.TryPopIf( out, PfnIsPoppable ) } -> std::same_as<bool>;
};

template<typename STORAGE_T>
consteval bool IsPow2StaticCapacity()
{
    if constexpr( STORAGE_T::OWNS_ELEMENTS ) return IsPowOf2( std::tuple_size_v<decltype( STORAGE_T::mem )> );
    else return true;
}

struct no_lock
{
    void lock()     {}
    void unlock()   {}
};

template<typename T, storage_t<T> STORAGE_T, typename Sync_T>
struct ring_buffer : STORAGE_T
{
    static_assert( IsPow2StaticCapacity<STORAGE_T>() );

    EMBED_TYPE Sync_T   lock = {};
    u64                 head = 0;
    u64                 tail = 0;

    ring_buffer() = default;
    ring_buffer( decltype( STORAGE_T::mem ) srcMem ) : STORAGE_T{ srcMem }
    {
        HT_ASSERT( IsPowOf2( std::size( this->mem ) ) );
    }

    bool TryEmplace( this auto&& self, auto&&... args );
    bool TryPush( this auto&& self, auto&& v ) { return self.TryEmplace( FWD( v ) ); }
    bool TryPop( this auto&& self, auto& out )
    {
        return self.TryPopIf( out, []( const auto& ) HT_LAMBDA_FORCEINLINE { return true; } );
    }
    bool TryPopIf( this auto&& self, auto& out, auto&& PfnIsPoppable );
};

template<typename T, storage_t<T> STORAGE_T, typename Sync_T>
bool ring_buffer<T, STORAGE_T, Sync_T>::TryEmplace( this auto&& self, auto&&... args )
{
    self.lock.lock();
    defer{ self.lock.unlock(); };

    if( ( self.tail - self.head ) >= std::size( self.mem ) ) return false;
    self.mem[ self.tail & ( std::size( self.mem ) - 1 ) ] = { FWD( args )... };
    ++self.tail;
    return true;
}

template<typename T, storage_t<T> STORAGE_T, typename Sync_T>
bool ring_buffer<T, STORAGE_T, Sync_T>::TryPopIf( this auto&& self, auto& out, auto&& PfnIsPoppable )
{
    self.lock.lock();
    defer{ self.lock.unlock(); };

    if( self.tail == self.head ) return false;

    T& front = self.mem[ self.head & ( std::size( self.mem ) - 1 ) ];
    if( !PfnIsPoppable( front ) ) return false;

    out = MOV( front );
    ++self.head;
    return true;
}

template<typename T, u64 N>
using fixed_lockful_ring = ring_buffer<T, inline_storage<T, N>, atomic_lock>;

template<typename T>
using lockful_ring = ring_buffer<T, borrowed_storage<T>, atomic_lock>;


// NOTE: ofc ! inspired by the great https://github.com/rigtorp/MPMCQueue
template<TRIVIAL_T T>
struct mpmc_slot_t
{
    T           data        = {};
    // NOTE: lap counter means how many times was the slot lapped by the ring so to say
    alignas( HT_CACHE_LINE_SZ )
    atomic_u64  lapCounter  = 0;
};

template<TRIVIAL_T T, storage_t<mpmc_slot_t<T>> STORAGE_T>
struct mpmc_ring_t : STORAGE_T
{
    static_assert( IsPow2StaticCapacity<STORAGE_T>() );

    alignas( 64 ) atomic_u64 head = 0;
    alignas( 64 ) atomic_u64 tail = 0;

    mpmc_ring_t() = default;
    mpmc_ring_t( decltype( STORAGE_T::mem ) srcMem ) : STORAGE_T{ srcMem }
    {
        HT_ASSERT( IsPowOf2( std::size( this->mem ) ) );
    }

    bool TryEmplace( this auto&& self, auto&&... args );
    bool TryPush( this auto&& self, const auto& val ) { return self.TryEmplace( val ); }
    bool TryPopIf( this auto&& self, auto& out, auto&& PfnIsPoppable );
    bool TryPop( this auto&& self, auto& out )
    {
        return self.TryPopIf( out, []( const auto& ) HT_LAMBDA_FORCEINLINE { return true; } );
    }
};

template<TRIVIAL_T T, storage_t<mpmc_slot_t<T>> STORAGE_T>
bool mpmc_ring_t<T, STORAGE_T>::TryEmplace( this auto&& self, auto&&... args )
{
    u64 head = SysAtomicRead64<sys_fence_t::ACQ>( &self.head );
    for( ;; )
    {
        auto&   slotRef = self.mem[ head & ( std::size( self.mem ) - 1 ) ];
        u64     pushLap = 2 * ( head / std::size( self.mem ) );
        if( SysAtomicRead64<sys_fence_t::ACQ>( &slotRef.lapCounter ) == pushLap )
        {
            if( SysAtomicCas64<sys_fence_t::SEQ_CST>( &self.head, head + 1, head ) == head )
            {
                slotRef.data = { FWD( args )... };
                // NOTE: + 1 bc now only the tail can lap it; otherwise we're full
                SysAtomicWrite64<sys_fence_t::REL>( &slotRef.lapCounter, pushLap + 1 );
                return true;
            }
        }
        else
        {
            const u64 prevHead = head;
            head = SysAtomicRead64<sys_fence_t::ACQ>( &self.head );
            if( prevHead == head ) return false; // NOTE: the ring hasn't moved, it's "FULL"; else head was claimed
        }
    }
}

template<TRIVIAL_T T, storage_t<mpmc_slot_t<T>> STORAGE_T>
bool mpmc_ring_t<T, STORAGE_T>::TryPopIf( this auto&& self, auto& out, auto&& PfnIsPoppable )
{
    u64 tail = SysAtomicRead64<sys_fence_t::ACQ>( &self.tail );
    for( ;; )
    {
        auto&   slotRef = self.mem[ tail & ( std::size( self.mem ) - 1 ) ];
        u64     popLap  = 2 * ( tail / std::size( self.mem ) ) + 1;
        if( SysAtomicRead64<sys_fence_t::ACQ>( &slotRef.lapCounter ) == popLap )
        {
            if( !PfnIsPoppable( slotRef.data ) ) return false;

            if( SysAtomicCas64<sys_fence_t::SEQ_CST>( &self.tail, tail + 1, tail ) == tail )
            {
                out = std::exchange( slotRef.data, {} );
                SysAtomicWrite64<sys_fence_t::REL>( &slotRef.lapCounter, popLap + 1 );
                return true;
            }
        }
        else
        {
            const u64 prevTail = tail;
            tail = SysAtomicRead64<sys_fence_t::ACQ>( &self.tail );
            if( prevTail == tail ) return false; // NOTE: "EMPTY"; else tail was claimed
        }
    }
}

template<TRIVIAL_T T, u64 N>
using fixed_mpmc_ringbuff = mpmc_ring_t<T, inline_storage<mpmc_slot_t<T>, N>>;

template<TRIVIAL_T T>
using mpmc_ringbuff = mpmc_ring_t<T, borrowed_storage<mpmc_slot_t<T>>>;

/*
// NOTE: inspired by the great https://github.com/rigtorp/SPSCQueue
template<TRIVIAL_T T, storage_t<T> STORAGE_T>
struct spsc_ring_t : STORAGE_T
{
    static_assert( IsPow2StaticCapacity<STORAGE_T>() );

    // Isolate the shared atomic indices ( writeIdx_, readIdx_ ) on their own
    // kFalseSharingRange-aligned lines so peer polling / spatial prefetching
    // cannot drag the owning thread's private line into Shared state.
    alignas( HT_CACHE_LINE_SZ )
    atomic_u64  writeIdx        = 0;
    // Cached peer read index reduces cross-core cache coherency traffic on
    // readIdx_ until the queue appears full.
    u64         readIdxCached   = 0;

    alignas( HT_CACHE_LINE_SZ )
    atomic_u64  readIdx         = 0;
    // Cached peer write index reduces cross-core cache coherency traffic on
    // writeIdx_ until the queue appears empty.
    u64         writeIdxCached  = 0;

    spsc_ring_t() = default;
    spsc_ring_t( decltype( STORAGE_T::mem ) srcMem ) : STORAGE_T{ srcMem }
    {
        HT_ASSERT( IsPowOf2( std::size( this->mem ) ) );
    }

    bool TryEmplace( this auto&& self, auto&&... args );
    bool TryPush( this auto&& self, const auto& val ) { return self.TryEmplace( val ); }
    bool TryPopIf( this auto&& self, auto& out, auto&& PfnIsPoppable );
    bool TryPop( this auto&& self, auto& out )
    {
        return self.TryPopIf( out, []( const auto& ) HT_LAMBDA_FORCEINLINE { return true; } );
    }
};

template<TRIVIAL_T T, storage_t<T> STORAGE_T>
bool spsc_ring_t<T, STORAGE_T>::TryEmplace( this auto&& self, auto&&... args )
{
    u64 currWriteIdx = SysAtomicRead64<sys_fence_t::ACQ>( &self.writeIdx );
    if( ( currWriteIdx - self.readIdxCached ) == std::size( self.mem ) ) [[ unlikely ]]
    {
        self.readIdxCached = SysAtomicRead64<sys_fence_t::ACQ>( &self.readIdx );
        if( ( currWriteIdx - self.readIdxCached ) == std::size( self.mem ) ) return false;
    }

    self.mem[ currWriteIdx & ( std::size( self.mem ) - 1 ) ] = { FWD( args )... };
    SysAtomicWrite64<sys_fence_t::REL>( &self.writeIdx, currWriteIdx + 1 );

    return true;
}

template<TRIVIAL_T T, storage_t<T> STORAGE_T>
bool spsc_ring_t<T, STORAGE_T>::TryPopIf( this auto&& self, auto& out, auto&& PfnIsPoppable )
{
    const u64 currReadIdx = SysAtomicRead64<sys_fence_t::ACQ>( &self.readIdx );
    if( currReadIdx == self.writeIdxCached ) [[ unlikely ]]
    {
        self.writeIdxCached = SysAtomicRead64<sys_fence_t::ACQ>( &self.writeIdx );
        if( currReadIdx == self.writeIdxCached ) return false;
    }

    T& front = self.mem[ currReadIdx & ( std::size( self.mem ) - 1 ) ];
    if( !PfnIsPoppable( front ) ) return false;

    out = std::exchange( front, {} );

    SysAtomicWrite64<sys_fence_t::REL>( &self.readIdx, currReadIdx + 1 );
    return true;
}
*/

struct mirrored_spsc_byte_ring
{
    std::span<u8>   mem             = {};

    alignas( HT_CACHE_LINE_SZ )
    atomic_u64      writeIdx        = 0;
    u64             readIdxCached   = 0;

    alignas( HT_CACHE_LINE_SZ )
    atomic_u64      readIdx         = 0;
    u64             writeIdxCached  = 0;

    bool TryEmplace( this auto&& self, u64 byteCount, auto&& PfnWriter );
    bool TryPop( this auto&& self, u64 byteCount, auto&& PfnReader );
};

inline mirrored_spsc_byte_ring HtMakeMirroredRing( u64 mirrorSizeInBytes )
{
    u64 sizeInBytes = FwdAlignPot( mirrorSizeInBytes, OS_RESERVE_PAGE_SIZE_IN_BYTES );
    HT_ASSERT( IsPowOf2( sizeInBytes ) );
    return { .mem = { ( u8* ) ht_os_virtual_alloc_mirrored( mirrorSizeInBytes ), sizeInBytes } };
}

bool mirrored_spsc_byte_ring::TryEmplace( this auto&& self, u64 byteCount, auto&& PfnWriter )
{
    u64 currWriteIdx = SysAtomicRead64<sys_fence_t::ACQ>( &self.writeIdx );
    if( ( currWriteIdx - self.readIdxCached + byteCount ) > std::size( self.mem ) ) [[ unlikely ]]
    {
        self.readIdxCached = SysAtomicRead64<sys_fence_t::ACQ>( &self.readIdx );
        if( ( currWriteIdx - self.readIdxCached + byteCount ) > std::size( self.mem ) ) return false;
    }

    PfnWriter( std::span<u8>{ &self.mem[ currWriteIdx & ( std::size( self.mem ) - 1 ) ], byteCount } );
    SysAtomicWrite64<sys_fence_t::REL>( &self.writeIdx, currWriteIdx + byteCount );
    return true;
}

bool mirrored_spsc_byte_ring::TryPop( this auto&& self, u64 byteCount, auto&& PfnReader )
{
    u64 currReadIdx = SysAtomicRead64<sys_fence_t::ACQ>( &self.readIdx );
    if( ( self.writeIdxCached - currReadIdx ) < byteCount ) [[ unlikely ]]
    {
        self.writeIdxCached = SysAtomicRead64<sys_fence_t::ACQ>( &self.writeIdx );
        if( ( self.writeIdxCached - currReadIdx ) < byteCount ) return false;
    }

    PfnReader( std::span<const u8>{ &self.mem[ currReadIdx & ( std::size( self.mem ) - 1 ) ], byteCount } );
    SysAtomicWrite64<sys_fence_t::REL>( &self.readIdx, currReadIdx + byteCount );
    return true;
}

#endif // !HT_RING_BUFFER_H
