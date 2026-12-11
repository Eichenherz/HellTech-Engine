#pragma once

#ifndef __HT_ARRAY_H__
#define __HT_ARRAY_H__

#include <ht_core_types.h>
#include <ht_error.h>
#include <ht_macros.h>
#include <ht_mem_arena.h>

#include <algorithm>
#include <initializer_list>
#include <iterator>
#include <ranges>
#include <span>
#include <type_traits>

struct ht_fill_t {};
inline constexpr ht_fill_t ht_fill = {};

template<typename T, typename SELF>
using ht_const_like_ptr = std::conditional_t<std::is_const_v<std::remove_reference_t<SELF>>, const T*, T*>;

template<TRIVIAL_T T, storage_t<T> STORAGE_T>
struct ht_array : STORAGE_T
{
    using value_type                = T;
    using size_type                 = u64;
    using difference_type           = i64;
    using reference                 = T&;
    using const_reference           = const T&;
    using pointer                   = T*;
    using const_pointer             = const T*;
    using iterator                  = T*;
    using const_iterator            = const T*;
    using reverse_iterator          = std::reverse_iterator<T*>;
    using const_reverse_iterator    = std::reverse_iterator<const T*>;

    u64                 elemCount   = 0;

    ht_array() = default;

    ht_array( STORAGE_T srcStorage ) : STORAGE_T{ srcStorage } {}

    auto*           data( this auto&& self ) { return ( ht_const_like_ptr<T, decltype( self )> ) std::data( self.mem ); }

    auto            begin( this auto&& self )   { return std::data( self ); }
    auto            end( this auto&& self )     { return std::data( self ) + self.elemCount; }
    auto            rbegin( this auto&& self )  { return std::reverse_iterator{ std::end( self ) }; }
    auto            rend( this auto&& self )    { return std::reverse_iterator{ std::begin( self ) }; }

    auto&           operator[]( this auto&& self, u64 i ) { HT_ASSERT( i < self.elemCount ); return std::data( self )[ i ]; }
    // TODO: remove
    auto&           back( this auto&& self )    { return self[ self.elemCount - 1 ]; }

    u64             size( this const ht_array& self )       { return self.elemCount; }
    constexpr u64   capacity( this const ht_array& self )   { return std::size( self.mem ); }
    void            reserve( this ht_array& self, u64 n )   { if( n > std::size( self.mem ) ) self.Grow( n ); }

    void            clear( this ht_array& self ) { self.shrink_by( self.elemCount ); }

    T&              push_back( this ht_array& self, const T& v ) { return self.emplace_back( v ); }
    T&              emplace_back( this ht_array& self, auto&&... args )
    {
        self.reserve( self.elemCount + 1 ); return self.mem[ self.elemCount++ ] = T{ FWD( args )... };
    }
    std::span<T>    append_range( this ht_array& self, std::ranges::input_range auto&& r );
    T               pop_back( this ht_array& self ) { HT_ASSERT( 0 != self.elemCount ); return self.mem[ --self.elemCount ]; }

    T*              erase( this ht_array& self, const T* pos ) { return self.erase( pos, pos + 1 ); }
    T*              erase( this ht_array& self, const T* first, const T* last );

    void            resize( this ht_array& self, u64 n ) { self.resize( n, T{} ); }
    void            resize( this ht_array& self, u64 n, const T& v );

    u64             grow_by( this ht_array& self, u64 n );
    u64             shrink_by( this ht_array& self, u64 n );
};

template<TRIVIAL_T T, storage_t<T> STORAGE_T>
u64 ht_array<T, STORAGE_T>::grow_by( this ht_array& self, u64 n )
{
    u64 oldCount = self.elemCount;
    self.reserve( oldCount + n );
    self.elemCount = oldCount + n;
    return oldCount;
}

template<TRIVIAL_T T, storage_t<T> STORAGE_T>
u64 ht_array<T, STORAGE_T>::shrink_by( this ht_array& self, u64 n )
{
    HT_ASSERT( n <= self.elemCount );
    self.elemCount -= n;
    self.Shrink( self.elemCount );
    return self.elemCount;
}

template<TRIVIAL_T T, storage_t<T> STORAGE_T>
std::span<T> ht_array<T, STORAGE_T>::append_range( this ht_array& self, std::ranges::input_range auto&& r )
{
    u64 oldCount = self.elemCount;
    if constexpr( std::ranges::sized_range<decltype( r )> )
    {
        u64 n = std::ranges::size( r );
        self.reserve( self.elemCount + n );
        std::ranges::copy( r, std::data( self.mem ) + self.elemCount );
        self.elemCount += n;
    }
    else
    {
        for( auto&& e : r ) self.push_back( e );
    }
    return { std::data( self ) + oldCount, self.elemCount - oldCount };
}

template<TRIVIAL_T T, storage_t<T> STORAGE_T>
T* ht_array<T, STORAGE_T>::erase( this ht_array& self, const T* first, const T* last )
{
    u64 idx = first - std::data( self.mem );
    u64 n   = last - first;
    HT_ASSERT( ( first <= last ) && ( ( idx + n ) <= self.elemCount ) );

    T* slot = std::data( self.mem ) + idx;
    std::memmove( slot, slot + n, ( self.elemCount - idx - n ) * sizeof( T ) );
    self.elemCount -= n;

    return slot;
}

template<TRIVIAL_T T, storage_t<T> STORAGE_T>
void ht_array<T, STORAGE_T>::resize( this ht_array& self, u64 n, const T& v )
{
    self.reserve( n );
    if( n > self.elemCount ) std::fill_n( std::data( self.mem ) + self.elemCount, n - self.elemCount, v );
    self.elemCount = n;
}

namespace ht
{
    template<TRIVIAL_T T, storage_t<T> STORAGE_T>
    u64 compact_if( ht_array<T, STORAGE_T>& self, auto pred )
    {
        u64 n = std::ranges::size( std::ranges::remove_if( self, pred ) );
        self.shrink_by( n );
        return n;
    }

    constexpr u64 offset_in( const std::ranges::contiguous_range auto& r, const std::ranges::range_value_t<decltype( r )>& elem )
    {
        return &elem - &r[ 0 ];
    }
}

template<typename S> requires requires { S::CAN_GROW; }
ht_array( S ) -> ht_array<std::ranges::range_value_t<decltype( S::mem )>, S>;

template<typename T, typename STORAGE_T>
inline constexpr bool std::ranges::enable_borrowed_range<ht_array<T, STORAGE_T>> = !STORAGE_T::OWNS_ELEMENTS;

template<TRIVIAL_T T, arena_t ARENA_T = linear_arena>
struct arena_array : ht_array<T, arena_storage<T, ARENA_T>>
{
    arena_array() = default;
    arena_array( arena_t auto& srcArena ) : arena_array::ht_array{ { {}, &( ARENA_T& ) srcArena } } {}
    arena_array( arena_t auto& srcArena, std::from_range_t, std::ranges::input_range auto&& r ) :
        arena_array::ht_array{ { {}, &( ARENA_T& ) srcArena } } { this->append_range( FWD( r ) ); }
    arena_array( arena_t auto& srcArena, u64 n ) :
        arena_array::ht_array{ { {}, &( ARENA_T& ) srcArena } } { this->resize( n ); }
};

template<TRIVIAL_T T>
struct borrowed_array : ht_array<T, borrowed_storage<T>>
{
    borrowed_array() = default;
    borrowed_array( std::span<T> srcMem ) : borrowed_array::ht_array{ { srcMem } } {}
    borrowed_array( std::span<T> srcMem, u64 n ) : borrowed_array{ srcMem } { this->resize( n ); }
    borrowed_array( std::span<T> srcMem, std::from_range_t, std::ranges::input_range auto&& r ) :
        borrowed_array{ srcMem } { this->append_range( FWD( r ) ); }
    borrowed_array( arena_t auto& srcArena, u64 n ) : borrowed_array{ ArenaNewArray<T>( srcArena, n ), n } {}
    borrowed_array( arena_t auto& srcArena, std::from_range_t, std::ranges::sized_range auto&& r ) :
        borrowed_array{ ArenaNewArray<T>( srcArena, std::ranges::size( r ) ), std::from_range, FWD( r ) } {}
};

template<TRIVIAL_T T, u64 N>
struct inline_array : ht_array<T, inline_storage<T, N>>
{
    inline_array() = default;
    template<typename U, u64 E> requires std::same_as<std::remove_const_t<U>, T>
    inline_array( std::span<U, E> src ) { this->append_range( src ); }
    inline_array( std::initializer_list<T> il ) { this->append_range( il ); }
    inline_array( ht_fill_t, u64 n, const T& v ) { this->resize( n, v ); }
    inline_array( std::from_range_t, std::ranges::input_range auto&& r ) { this->append_range( FWD( r ) ); }
};

template<TRIVIAL_T T>
using virtual_array = ht_array<T, virtual_storage<T>>;

static_assert(
    TRIVIAL_T<arena_array<u8>> &&
    TRIVIAL_T<borrowed_array<u8>> &&
    TRIVIAL_T<inline_array<u8, 4>> &&
    TRIVIAL_T<virtual_array<u8>>
);

#endif // !__HT_ARRAY_H__
