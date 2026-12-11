#pragma once

#ifndef __HT_MEM_ARENA_H__
#define __HT_MEM_ARENA_H__

#include <array>
#include <iterator>
#include <ranges>
#include <span>

#include <ht_core_types.h>
#include <ht_error.h>
#include <ht_utils.h>
#include <ht_memory.h>

#include <range_utils.h>

// NOTE: We poison the border between allocs to detect trampling;
// markers MUST start at an 8byte alignment to not be lost
#ifdef __HT_USE_ASAN__

#include <sanitizer/asan_interface.h>

constexpr u64 HT_ASAN_BORDER	= 16;
constexpr u64 HT_ASAN_MIN_ALIGN	= 8;

#define HT_POISON( ptr, bytes )		__asan_poison_memory_region( ( ptr ), ( bytes ) )
#define HT_POISON_IF( cond, ptr, bytes )	if( cond ) { HT_POISON( ptr, bytes ); }
#define HT_UNPOISON( ptr, bytes )	__asan_unpoison_memory_region( ( ptr ), ( bytes ) )
// NOTE: this is for sub marking the range that we already own
#define HT_ANNOTATE_CONTAINER( beg, end, oldMid, newMid )	\
	__sanitizer_annotate_contiguous_container( ( beg ), ( end ), ( oldMid ), ( newMid ) )

#else

constexpr u64 HT_ASAN_BORDER	= 0;
constexpr u64 HT_ASAN_MIN_ALIGN	= 1;

#define HT_POISON( ptr, bytes )
#define HT_POISON_IF( cond, ptr, bytes )
#define HT_UNPOISON( ptr, bytes )
#define HT_ANNOTATE_CONTAINER( beg, end, oldMid, newMid )

#endif // __HT_USE_ASAN__

template<typename T>
concept arena_t = requires( T a, std::span<u8> alloc, u64 bytes, u64 alignment, u64 mark )
{
    { a.mem }                               -> std::convertible_to<u8*>;
    { a.Alloc( bytes, alignment ) }         -> std::same_as<void*>;
    { a.TryStretchAlloc( alloc, bytes ) }   -> std::same_as<u64>;
	{ a.RewindBy( bytes ) }			        -> std::same_as<u64>;
    { a.Mark() }                            -> std::same_as<u64>;
};

// NOTE: the backing mem MUST be at least OS_RESERVE_PAGE_SIZE_IN_BYTES aligned
struct linear_arena
{
    u8* mem             = nullptr;
    u64 offsetInBytes   = 0;
    u64 sizeInBytes     = 0;

    linear_arena() = default;
    linear_arena( void* mem, u64 szInBytes ) : mem{ ( u8* ) mem }, sizeInBytes{ szInBytes }
    {
        HT_ASSERT( mem && sizeInBytes && IsAlignedToPot( ( u64 ) mem, OS_RESERVE_PAGE_SIZE_IN_BYTES ) );
    }
    linear_arena( std::span<u8> alloc ) : mem{ std::data( alloc ) }, sizeInBytes{ std::size( alloc ) }
    {
        HT_ASSERT( ( nullptr != mem ) && ( 0 != sizeInBytes ) );
    }

    u64     Mark() const { return offsetInBytes; }
    u64     RewindBy( u64 bytes )
    {
        HT_ASSERT( bytes <= offsetInBytes );
        offsetInBytes -= bytes;
        HT_POISON_IF( 0 != bytes, mem + offsetInBytes, bytes );
        return offsetInBytes;
    }
    void*   Alloc( u64 szInBytes, u64 alignment )
    {
        u64 alignedOffset   = FwdAlignPot( offsetInBytes, std::max( alignment, HT_ASAN_MIN_ALIGN ) );
        offsetInBytes       = alignedOffset + szInBytes + HT_ASAN_BORDER;

        HT_ASSERT( offsetInBytes <= sizeInBytes );

        HT_UNPOISON( mem + alignedOffset, szInBytes );
        HT_POISON( mem + alignedOffset + szInBytes, HT_ASAN_BORDER );
        return mem + alignedOffset;
    }
    u64 TryStretchAlloc( std::span<u8> alloc, u64 stretchInBytes )
    {
        u64     allocOffset     = ( std::data( alloc ) - mem ) + std::size( alloc ) + HT_ASAN_BORDER;
        bool    canStretch      = allocOffset == offsetInBytes;

        if( !canStretch ) return ~0ull;

        HT_ASSERT( ( allocOffset + stretchInBytes + HT_ASAN_BORDER ) <= sizeInBytes );

        HT_UNPOISON( mem + allocOffset - HT_ASAN_BORDER, HT_ASAN_BORDER + stretchInBytes );
        HT_POISON( mem + allocOffset + stretchInBytes, HT_ASAN_BORDER );
        offsetInBytes = allocOffset + stretchInBytes;
        return std::size( alloc ) + stretchInBytes;
    }
};


template<typename T>
T* ArenaNew( arena_t auto& arena ) { return new ( arena.Alloc( sizeof( T ), alignof( T ) ) ) T; }

template<typename T>
T* ArenaMake( arena_t auto& arena, auto&&... args )
{
	return new ( arena.Alloc( sizeof( T ), alignof( T ) ) ) T{ FWD( args )... };
}

template<typename T>
std::span<T> ArenaNewArray( arena_t auto& arena, u64 elemCount )
{
	// NOTE: otherwise C++ adds 8 bytes top of our alloc
	static_assert( std::is_trivially_destructible_v<T> );
	return { new ( arena.Alloc( sizeof( T ) * elemCount, alignof( T ) ) ) T[ elemCount ], elemCount };
}

template<typename T>
std::span<T> ArenaNewArray( arena_t auto& arena, u64 elemCount, auto&& PfnCtor )
{
    // NOTE: this doesn't run ctors
    std::span<T> array = { ( T* ) arena.Alloc( sizeof( T ) * elemCount, alignof( T ) ), elemCount };
    for( T& elem : array )
    {
        new ( &elem ) T{ PfnCtor() };
    }
    return array;
}

// TODO: fold into scoped_arena
template<arena_t Arena>
struct ht_mem_scope
{
	Arena&	arena;
	u8*		mem;
	u64		baseFrameOffset;

    ht_mem_scope( Arena& a ) : arena{ a }, mem{ a.mem }, baseFrameOffset{ a.Mark() }{}
    ~ht_mem_scope() { arena.RewindBy( arena.Mark() - baseFrameOffset ); }

	NO_COPY();
	NO_MOVE();
};

template<arena_t Arena>
struct scoped_arena : ht_mem_scope<Arena>
{
    scoped_arena( Arena& a ) : ht_mem_scope<Arena>{ a }{}

    u64     Mark( this auto&& self ) { return self.arena.Mark(); }
    u64     RewindBy( this auto&& self, u64 bytes ) { return self.arena.RewindBy( bytes ); }
    void*   Alloc( this auto&& self, u64 szInBytes, u64 alignment ) { return self.arena.Alloc( szInBytes, alignment ); }
    u64     TryStretchAlloc( this auto&& self, std::span<u8> alloc, u64 stretchInBytes )
    {
        return self.arena.TryStretchAlloc( alloc, stretchInBytes );
    }

    operator Arena&( this auto&& self ) { return self.arena; }
};

struct virtual_arena : linear_arena
{
    static constexpr u64 COMMIT_SZ_IN_BYTES = 32 * MB;
    static_assert( IsAlignedToPot( COMMIT_SZ_IN_BYTES, OS_COMMIT_PAGE_SIZE_IN_BYTES ) );

    u64 commitedCursor = 0;

    virtual_arena() = default;
    virtual_arena( u64 reservedInBytes ) : linear_arena{ ht_os_virtual_reserve( reservedInBytes ), reservedInBytes } {}

    void    Commit( u64 allocEnd )
    {
        if( allocEnd <= commitedCursor ) return;

        u64 newCommitedCursor = FwdAlignPot( allocEnd, COMMIT_SZ_IN_BYTES );
        HT_ASSERT( newCommitedCursor <= sizeInBytes );
        ht_os_virtual_commit( mem + commitedCursor, newCommitedCursor - commitedCursor );
        commitedCursor = newCommitedCursor;
    }

    u64     Mark() const { return linear_arena::Mark(); }
    u64     RewindBy( u64 bytes )
    {
        HT_ASSERT( bytes <= offsetInBytes );
        u64 maxSzBytes = std::max( offsetInBytes - bytes, COMMIT_SZ_IN_BYTES );
        u64 keepOffset = FwdAlignPot( maxSzBytes, COMMIT_SZ_IN_BYTES );
        if( keepOffset < commitedCursor )
        {
            ht_os_virtual_decommit( mem + keepOffset, commitedCursor - keepOffset );
            commitedCursor = keepOffset;
        }
        return linear_arena::RewindBy( bytes );
    }
    void*   Alloc( u64 szInBytes, u64 alignment )
    {
        void* pMemAlloc = linear_arena::Alloc( szInBytes, alignment );
        Commit( ( ( u8* ) pMemAlloc - mem ) + szInBytes );
        return pMemAlloc;
    }
    u64     TryStretchAlloc( std::span<u8> alloc, u64 stretchInBytes )
    {
        u64 szStretched = linear_arena::TryStretchAlloc( alloc, stretchInBytes );
        if( ~0ull != szStretched ) [[ likely ]] { Commit( ( std::data( alloc ) - mem ) + szStretched ); }
        return szStretched;
    }
};

template<typename S, typename ELEM_T>
concept storage_t = std::ranges::contiguous_range<decltype( S::mem )>
    && std::same_as<std::ranges::range_value_t<decltype( S::mem )>, ELEM_T>
    && requires( S s, u64 reqSzInElems )
{
    { s.Grow( reqSzInElems ) }      -> std::same_as<void>;
    { s.Shrink( reqSzInElems ) }    -> std::same_as<void>;
    { S::CAN_GROW }                 -> std::convertible_to<bool>;
    { S::OWNS_ELEMENTS }            -> std::convertible_to<bool>;
    { s.mem }                       -> std::convertible_to<std::span<ELEM_T>>;
};

template<typename T, u64 N>
struct inline_storage
{
    static constexpr bool   CAN_GROW        = false;
    static constexpr bool   OWNS_ELEMENTS   = true;

    std::array<T, N>        mem = {};

    void Grow( this inline_storage&, u64 reqSzInElems ) { HT_ASSERT( reqSzInElems <= N ); }
    void Shrink( this inline_storage&, u64 ) { /* NO OP */ }
};

template<typename T>
struct borrowed_storage
{
    static constexpr bool   CAN_GROW        = false;
    static constexpr bool   OWNS_ELEMENTS   = false;

    std::span<T>            mem             = {};

    void Grow( this borrowed_storage& self, u64 reqSzInElems ) { HT_ASSERT( reqSzInElems <= std::size( self.mem ) ); }
    void Shrink( this borrowed_storage&, u64 ) { /* NO OP */ }
};

template<TRIVIAL_T T, arena_t ARENA_T = linear_arena>
struct arena_storage
{
    static constexpr bool   CAN_GROW        = true;
    static constexpr bool   OWNS_ELEMENTS   = false;

    using arena_type = ARENA_T;

    std::span<T>            mem             = {};
    ARENA_T*                pArena          = nullptr;

    void Grow( this auto& self, u64 reqSzInElems )
    {
        HT_ASSERT( self.pArena && ( reqSzInElems > std::size( self.mem ) ) );

        u64 reqSzInBytes = reqSzInElems * sizeof( T );

        if( 0 == std::size( self.mem ) ) [[ unlikely ]]
        {
            self.mem = { ( T* ) self.pArena->Alloc( reqSzInBytes, alignof( T ) ), reqSzInElems };
            return;
        }

        u64 stretchedSzInBytes  = self.pArena->TryStretchAlloc( AsBytesWritable( self.mem ),
            reqSzInBytes - HtRangeSizeInBytes( self.mem ) );
        HT_ASSERT( ~0ull != stretchedSzInBytes );

        self.mem = { std::data( self.mem ), stretchedSzInBytes / sizeof( T ) };
    }
    void Shrink( this auto&, u64 ) { /* NO OP */ }
};

template<TRIVIAL_T T>
struct virtual_storage
{
    static constexpr bool   CAN_GROW        = true;
    static constexpr bool   OWNS_ELEMENTS   = false;

    virtual_arena           arena           = {};
    std::span<T>            mem             = {};

    virtual_storage() = default;
    virtual_storage( u64 reservedInBytes ) : arena{ reservedInBytes } {}

    void Grow( this auto&& self, u64 reqSzInElems )
    {
        u64 reqSzInBytes = reqSzInElems * sizeof( T );

        if( !std::size( self.mem ) ) [[ unlikely ]]
        {
            self.mem = { ( T* ) self.arena.Alloc( reqSzInBytes, alignof( T ) ), reqSzInElems };
            return;
        }

        u64 stretchedSzInBytes  = self.arena.TryStretchAlloc( AsBytesWritable( self.mem ),
            reqSzInBytes - HtRangeSizeInBytes( self.mem ) );
        HT_ASSERT( ~0ull != stretchedSzInBytes );

        self.mem = { std::data( self.mem ), stretchedSzInBytes / sizeof( T ) };
    }
    void Shrink( this auto&& self, u64 newSzInElems )
    {
        u64 rewindInBytes = ( 0 == newSzInElems ) ? self.arena.Mark()
            : ( std::size( self.mem ) - newSzInElems ) * sizeof( T );
        self.arena.RewindBy( rewindInBytes );
        self.mem = { std::data( self.mem ), newSzInElems };
    }
};

static_assert(
    storage_t<inline_storage<u8, 4>, u8> &&
    storage_t<borrowed_storage<u8>, u8> &&
    storage_t<arena_storage<u8>, u8> &&
    storage_t<virtual_storage<u8>, u8>
);

#endif // !__HT_MEM_ARENA_H__