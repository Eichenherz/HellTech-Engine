#pragma once

#ifndef HELLTECH_HT_INTRUSIVE_LIST_H
#define HELLTECH_HT_INTRUSIVE_LIST_H

#include <ht_core_types.h>
#include <ht_error.h>

struct ht_intrusive_link
{
    ht_intrusive_link* pPrev = nullptr;
    ht_intrusive_link* pNext = nullptr;
};

template<TRIVIAL_T T> requires std::derived_from<T, ht_intrusive_link>
struct ht_intrusive_list
{
    NO_COPY();

    ht_intrusive_link   sentinel    = {};
    u64                 elemCount   = 0;

    ht_intrusive_list() { sentinel.pPrev = sentinel.pNext = &sentinel; }
    ht_intrusive_list( ht_intrusive_list&& src ) :
        sentinel{ src.elemCount ? src.sentinel : ht_intrusive_link{ &sentinel, &sentinel } },
        elemCount{ std::exchange( src.elemCount, 0 ) }
    {
        sentinel.pPrev->pNext   = &sentinel;
        sentinel.pNext->pPrev   = &sentinel;
        src.sentinel.pPrev      = src.sentinel.pNext = &src.sentinel;
    }
    auto& operator=( this ht_intrusive_list& self, ht_intrusive_list&& src )
    {
        return *new ( &self ) ht_intrusive_list{ MOV( src ) };
    }

    u64 size( this auto&& self ) { return self.elemCount; }
    T* back( this auto&& self ) { return self.size() ? ( T* ) self.sentinel.pPrev : nullptr; };

    T* push_back( this auto&& self, T* item ) { return self.insert_at( &self.sentinel, item ); }
    T* push_front( this auto&& self, T* item ) { return self.insert_at( self.sentinel.pNext, item ); }
    T* pop_back( this auto&& self ) { return self.erase( ( T* ) self.sentinel.pPrev ); }
    T* pop_front( this auto&& self ) { return self.erase( ( T* ) self.sentinel.pNext ); }
    T* insert_at( this auto&& self, ht_intrusive_link* existingLink, T* newItem )
    {
        ht_intrusive_link* newLink = newItem;
        HT_ASSERT( !newLink->pPrev && !newLink->pNext );

        newLink->pPrev              = existingLink->pPrev;
        newLink->pNext              = existingLink;
        existingLink->pPrev->pNext  = newLink;
        existingLink->pPrev         = newLink;

        ++self.elemCount;
        return newItem;
    }
    T* erase( this auto&& self, T* item )
    {
        HT_ASSERT( item && self.elemCount );

        ht_intrusive_link* link = item;
        link->pPrev->pNext  = link->pNext;
        link->pNext->pPrev  = link->pPrev;
        link->pPrev         = nullptr;
        link->pNext         = nullptr;

        --self.elemCount;
        return item;
    }
};

#endif //HELLTECH_HT_INTRUSIVE_LIST_H