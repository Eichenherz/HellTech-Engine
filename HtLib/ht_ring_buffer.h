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
    { ring.TryEmplace( val ) }              -> std::same_as<T*>;
    { ring.TryPush( val ) }                 -> std::same_as<T*>;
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

    T*      TryEmplace( this auto&& self, auto&&... args );
    T*      TryPush( this auto&& self, auto&& v ) { return self.TryEmplace( FWD( v ) ); }
    bool    TryPop( this auto&& self, auto& out )
    {
        return self.TryPopIf( out, []( const auto& ) HT_LAMBDA_FORCEINLINE { return true; } );
    }
    bool TryPopIf( this auto&& self, auto& out, auto&& PfnIsPoppable );
};

template<typename T, storage_t<T> STORAGE_T, typename Sync_T>
T* ring_buffer<T, STORAGE_T, Sync_T>::TryEmplace( this auto&& self, auto&&... args )
{
    self.lock.lock();
    defer{ self.lock.unlock(); };

    if( ( self.tail - self.head ) >= std::size( self.mem ) ) return nullptr;
    T& slotRef = self.mem[ self.tail & ( std::size( self.mem ) - 1 ) ];
    slotRef = { FWD( args )... };
    ++self.tail;
    return &slotRef;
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
    // NOTE: lap counter means how many times was the slot lapped by the ring cursors so to say
    alignas( HT_CACHE_LINE_SZ )
    atomic_u64  lapCounter  = 0;
};

template<TRIVIAL_T T, storage_t<mpmc_slot_t<T>> STORAGE_T>
struct mpmc_ring_t : STORAGE_T
{
    static_assert( IsPow2StaticCapacity<STORAGE_T>() );

    alignas( HT_CACHE_LINE_SZ ) atomic_u64 head = 0;
    alignas( HT_CACHE_LINE_SZ ) atomic_u64 tail = 0;

    mpmc_ring_t() = default;
    mpmc_ring_t( decltype( STORAGE_T::mem ) srcMem ) : STORAGE_T{ srcMem }
    {
        HT_ASSERT( IsPowOf2( std::size( this->mem ) ) );
    }

    T*      TryEmplace( this auto&& self, auto&&... args );
    T*      TryPush( this auto&& self, const auto& val ) { return self.TryEmplace( val ); }
    bool    TryPopIf( this auto&& self, auto& out, auto&& PfnIsPoppable );
    bool    TryPop( this auto&& self, auto& out )
    {
        return self.TryPopIf( out, []( const auto& ) HT_LAMBDA_FORCEINLINE { return true; } );
    }
};

template<TRIVIAL_T T, storage_t<mpmc_slot_t<T>> STORAGE_T>
T* mpmc_ring_t<T, STORAGE_T>::TryEmplace( this auto&& self, auto&&... args )
{
    u64 tail = SysAtomicRead64<sys_fence_t::ACQ>( &self.tail );
    for( ;; )
    {
        auto&   slotRef = self.mem[ tail & ( std::size( self.mem ) - 1 ) ];
        u64     pushLap = 2 * ( tail / std::size( self.mem ) );
        if( SysAtomicRead64<sys_fence_t::ACQ>( &slotRef.lapCounter ) == pushLap )
        {
            if( SysAtomicCas64<sys_fence_t::SEQ_CST>( &self.tail, tail + 1, tail ) == tail )
            {
                slotRef.data = { FWD( args )... };
                // NOTE: + 1 bc now only the head can lap it; otherwise we're full
                SysAtomicWrite64<sys_fence_t::REL>( &slotRef.lapCounter, pushLap + 1 );
                return &slotRef.data;
            }
        }
        else
        {
            const u64 prevTail = tail;
            tail = SysAtomicRead64<sys_fence_t::ACQ>( &self.tail );
            if( prevTail == tail ) return nullptr; // NOTE: the ring hasn't moved, it's "FULL"; else tail was claimed
        }
    }
}

template<TRIVIAL_T T, storage_t<mpmc_slot_t<T>> STORAGE_T>
bool mpmc_ring_t<T, STORAGE_T>::TryPopIf( this auto&& self, auto& out, auto&& PfnIsPoppable )
{
    u64 head = SysAtomicRead64<sys_fence_t::ACQ>( &self.head );
    for( ;; )
    {
        auto&   slotRef = self.mem[ head & ( std::size( self.mem ) - 1 ) ];
        u64     popLap  = 2 * ( head / std::size( self.mem ) ) + 1;
        if( SysAtomicRead64<sys_fence_t::ACQ>( &slotRef.lapCounter ) == popLap )
        {
            if( !PfnIsPoppable( slotRef.data ) ) return false;

            if( SysAtomicCas64<sys_fence_t::SEQ_CST>( &self.head, head + 1, head ) == head )
            {
                out = std::exchange( slotRef.data, {} );
                SysAtomicWrite64<sys_fence_t::REL>( &slotRef.lapCounter, popLap + 1 );
                return true;
            }
        }
        else
        {
            const u64 prevHead = head;
            head = SysAtomicRead64<sys_fence_t::ACQ>( &self.head );
            if( prevHead == head ) return false; // NOTE: "EMPTY"; else head was claimed
        }
    }
}

template<TRIVIAL_T T, storage_t<mpmc_slot_t<T>> STORAGE_T>
u64 HtRingSlotIdx( const mpmc_ring_t<T, STORAGE_T>& ring, const T* pData )
{
    using slot_t = mpmc_slot_t<T>;
    const slot_t* pSlot = ( const slot_t* )( ( const u8* ) pData - offsetof( slot_t, data ) );
    return pSlot - &ring.mem[ 0 ];
}

template<TRIVIAL_T T, u64 N>
using fixed_mpmc_ringbuff = mpmc_ring_t<T, inline_storage<mpmc_slot_t<T>, N>>;

template<TRIVIAL_T T>
using mpmc_ringbuff = mpmc_ring_t<T, borrowed_storage<mpmc_slot_t<T>>>;

inline std::span<u8> MPSCRingAllocMemNonMirrored( auto&& self, u64 allocSzBytes )
{
    u64 currWriteCursor = SysAtomicRead64<sys_fence_t::NONE>( &self.writeIdx );
    for( ;; )
    {
        // NOTE: we only need to bother bc the mem will be vulkan mem extern which RenderDoc CANNOT handle
        const u64 memOffset         = currWriteCursor & ( std::size( self.mem ) - 1 );
        const u64 tailPadSzBytes    = ( ( memOffset + allocSzBytes ) > std::size( self.mem ) )
            ? ( std::size( self.mem ) - memOffset ) : 0;

        const u64 newWriteCursor = currWriteCursor + tailPadSzBytes + allocSzBytes;

        const u64 currReadCursor = SysAtomicRead64<sys_fence_t::ACQ>( &self.readIdx );
        if( ( newWriteCursor - currReadCursor ) > std::size( self.mem ) ) return {};

        const u64 seenWriteCursor = SysAtomicCas64<sys_fence_t::NONE>(
            &self.writeIdx, newWriteCursor, currWriteCursor );

        if( seenWriteCursor == currWriteCursor )
        {
            return self.mem.subspan( ( memOffset + tailPadSzBytes ) & ( std::size( self.mem ) - 1 ), allocSzBytes );
        }

        currWriteCursor = seenWriteCursor;
    }
}

inline std::span<u8> MPSCRingAllocMemMirrored( auto&& self, u64 allocSzBytes )
{
    u64 currWriteCursor = SysAtomicRead64<sys_fence_t::NONE>( &self.writeIdx );

    for( ;; )
    {
        const u64 newWriteCursor = currWriteCursor + allocSzBytes;

        const u64 currReadCursor = SysAtomicRead64<sys_fence_t::ACQ>( &self.readIdx );
        if( ( newWriteCursor - currReadCursor ) > std::size( self.mem ) ) return {};

        const u64 seenWriteCursor = SysAtomicCas64<sys_fence_t::NONE>(
            &self.writeIdx, newWriteCursor, currWriteCursor );

        if( seenWriteCursor == currWriteCursor ) break;

        currWriteCursor = seenWriteCursor;
    }

    u64 memOffset = currWriteCursor & ( std::size( self.mem ) - 1 );
    return { &self.mem[ memOffset ], allocSzBytes };
}

template<bool IS_MIRRORED>
struct mpsc_byte_ring
{
    std::span<u8>   mem             = {};

    alignas( HT_CACHE_LINE_SZ )
    atomic_u64      writeIdx        = 0;

    alignas( HT_CACHE_LINE_SZ )
    atomic_u64      readIdx         = 0;

    // NOTE: returns empty span on out-of-memory
    std::span<u8> TryPushAlloc( this auto&& self, u64 allocSzBytes )
    {
        if constexpr( IS_MIRRORED ) return MPSCRingAllocMemMirrored( self, allocSzBytes );
        else return MPSCRingAllocMemNonMirrored( self, allocSzBytes );
    }
};

using mirrored_mpsc_byte_ring = mpsc_byte_ring<true>;

inline mirrored_mpsc_byte_ring HtMakeMirroredRing( u64 physicalSzBytes )
{
    u64 sizeInBytes = FwdAlignPot( physicalSzBytes, OS_RESERVE_PAGE_SIZE_IN_BYTES );
    HT_ASSERT( IsPowOf2( sizeInBytes ) );
    return { .mem = { ( u8* ) ht_os_virtual_alloc_mirrored( physicalSzBytes ), sizeInBytes } };
}


inline std::span<u8> SPSCRingReserveNonMirrored( auto&& self, u64 allocSzBytes )
{
    u64 currWriteCursor = SysAtomicRead64<sys_fence_t::ACQ>( &self.writeIdx );
    // NOTE: we only need to bother bc the mem will be vulkan mem extern which RenderDoc CANNOT handle
    u64 buffByteCount   = std::size( self.mem );
    u64 memOffset       = currWriteCursor & ( buffByteCount - 1 );
    u64 tailPadSzBytes  = ( ( memOffset + allocSzBytes ) > buffByteCount ) ? ( buffByteCount - memOffset ) : 0;
    u64 newWriteCursor  = currWriteCursor + tailPadSzBytes + allocSzBytes;
    if( ( newWriteCursor - self.cachedReadIdx ) > buffByteCount )
    {
        self.cachedReadIdx = SysAtomicRead64<sys_fence_t::ACQ>( &self.readIdx );
        if( ( newWriteCursor - self.cachedReadIdx ) > buffByteCount ) return {};
    }

    SysAtomicAdd64<sys_fence_t::NONE>( &self.writeIdx, tailPadSzBytes + allocSzBytes );

    return { &self.mem[ ( memOffset + tailPadSzBytes ) & ( buffByteCount - 1 ) ], allocSzBytes };
}

inline std::span<u8> SPSCRingReserveMirrored( auto&& self, u64 allocSzBytes )
{
    u64 currWriteCursor = SysAtomicRead64<sys_fence_t::ACQ>( &self.writeIdx );
    u64 newWriteCursor  = currWriteCursor + allocSzBytes;
    u64 buffByteCount   = std::size( self.mem );
    if( ( newWriteCursor - self.cachedReadIdx ) > buffByteCount )
    {
        self.cachedReadIdx = SysAtomicRead64<sys_fence_t::ACQ>( &self.readIdx );
        if( ( newWriteCursor - self.cachedReadIdx ) > buffByteCount ) return {};
    }

    SysAtomicAdd64<sys_fence_t::NONE>( &self.writeIdx, allocSzBytes );

    u64 memOffset = currWriteCursor & ( buffByteCount - 1 );
    return { &self.mem[ memOffset ], allocSzBytes };
}

template<bool IS_MIRRORED>
struct spsc_byte_ring
{
    std::span<u8>   mem             = {};

    alignas( HT_CACHE_LINE_SZ )
    atomic_u64      writeIdx        = 0;
    u64             cachedReadIdx   = 0;

    alignas( HT_CACHE_LINE_SZ )
    atomic_u64      readIdx         = 0;
    u64             cachedWriteIdx  = 0;

    // NOTE: returns empty span on out-of-memory
    std::span<u8> TryReserve( this auto&& self, u64 allocSzBytes )
    {
        if constexpr( IS_MIRRORED ) return SPSCRingReserveMirrored( self, allocSzBytes );
        else return SPSCRingReserveNonMirrored( self, allocSzBytes );
    }

    HT_FORCEINLINE u64 TryReserveOffset( this auto&& self, u64 allocSzBytes )
    {
        std::span<u8> reservedMem = self.TryReserve( allocSzBytes );
        return std::size( reservedMem ) ? u64( &reservedMem[ 0 ] - &self.mem[ 0 ] ) : ~0ull;
    }

    void Release( this auto&& self, u64 allocSzBytes )
    {
        u64 numBytesToRelease = allocSzBytes;
        if constexpr( !IS_MIRRORED )
        {
            u64 memOffset = SysAtomicRead64<sys_fence_t::NONE>( &self.readIdx ) & ( std::size( self.mem ) - 1 );
            u64 tailPadSzBytes = ( ( memOffset + allocSzBytes ) > std::size( self.mem ) )
                ? ( std::size( self.mem ) - memOffset ) : 0;
            numBytesToRelease = tailPadSzBytes + allocSzBytes;
        }
        SysAtomicAdd64<sys_fence_t::REL>( &self.readIdx, numBytesToRelease );
    }
};

#endif // !HT_RING_BUFFER_H
