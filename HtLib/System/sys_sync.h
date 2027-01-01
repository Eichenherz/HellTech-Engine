#pragma once

#ifndef HELLTECH_SYS_SYNC_H
#define HELLTECH_SYS_SYNC_H

#include <ht_core_types.h>
#include <ht_utils.h>
#include "sys_thread.h"


using atomic_u64 = volatile u64;

#ifdef __clang__
// NOTE: this is more symbolic; don't need volatile bc it won't work for "atomic-volatile rw" like on a reg u64
// ( intel has vmovdqa, 16 byte vec loads ); to get portable non-torn reads we need a CAS which will fix it anyways
enum class atomic_u128 : u128 {};
static_assert( 16 == alignof( atomic_u128 ) );
#else

struct alignas( 16 ) atomic_u128
{
    volatile u64 lo;
    volatile u64 hi;
};
#endif

enum class sys_fence_t
{
    NONE,
    ACQ,
    REL,
    SEQ_CST,
    COUNT
};

template<sys_fence_t BARRIER>
u64 SysAtomicCas64( atomic_u64* pAddr, u64 exchange, u64 comparand );
template<sys_fence_t BARRIER = sys_fence_t::SEQ_CST> // NOTE: default on win
u128 SysAtomicCas128( atomic_u128* pAddr, u128 exchange, u128 comparand );

template<sys_fence_t BARRIER>
u64 SysAtomicAnd64( atomic_u64* pAddr, u64 mask );
template<sys_fence_t BARRIER>
u64 SysAtomicOr64( atomic_u64* pAddr, u64 value );
template<sys_fence_t BARRIER>
u64 SysAtomicAdd64( atomic_u64* pAddr, u64 value );
template<sys_fence_t BARRIER>
u64 SysAtomicMax64( atomic_u64* pAddr, u64 value );

template<sys_fence_t BARRIER>
u64 SysAtomicRead64( atomic_u64* pAddr );
template<sys_fence_t BARRIER>
void SysAtomicWrite64( atomic_u64* pAddr, u64 value );
// NOTE: waits until val != comparand
bool SysWaitOnAtomic( atomic_u64* pAddr, u64 comparand, u64 millisecs = ~0ull );
void SysWakeByAtomicsAddr( atomic_u64* pAddr, bool all = true );


// NOTE: inspired by Fedor Pikus
struct alignas( HT_CACHE_LINE_SZ ) atomic_lock
{
    atomic_u64 flag = {};

    void lock()
    {
        while( SysAtomicRead64<sys_fence_t::NONE>( &flag )
            || SysAtomicCas64<sys_fence_t::ACQ>( &flag, 1, 0 ) )
        {
            SysThreadSleep( 0 );
        }
    }
    void unlock() { SysAtomicWrite64<sys_fence_t::REL>( &flag, 0 ); }
};

struct atomic_semaphore
{
    mutable atomic_u64 counter = 0;

    bool WaitFor( u64 waitVal, u64 timeMs )
    {
        for( ;; )
        {
            const u64 seenVal = SysAtomicRead64<sys_fence_t::ACQ>( &counter );
            if( seenVal >= waitVal ) break;
            // NOTE: SysWaitOnAtomic will return false if the time expired before the val got changed
            if( !SysWaitOnAtomic( &counter, seenVal, timeMs ) ) return false;
        }
        return true;
    }
    u64 Signal( u64 val )
    {
        u64 oldVal = SysAtomicAdd64<sys_fence_t::REL>( &counter, val );
        SysWakeByAtomicsAddr( &counter, true );
        return oldVal + val;
    }
    u64 ReadCurrent() const { return SysAtomicRead64<sys_fence_t::NONE>( &counter ); }
};

#endif // !SYS_SYNC_H

