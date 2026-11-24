#pragma once

#ifndef HT_IO_QUEUE_H
#define HT_IO_QUEUE_H

#include <ht_core_types.h>
#include <span>

#include <ht_utils.h>

#include <System/sys_disk_io.h>

template<u64 NSLOTS>
struct io_queue
{
    static constexpr u64 FULL = ~0ull;

    static_assert( IsPowOf2( NSLOTS ) );

    std::span<u8> readRingBuff          = {};

    void*   hIORing                     = nullptr;
    u64     submitted                   = 0;
    u64     completed                   = 0;
    u64     submitsReqCounts[ NSLOTS ]  = {};
    u64     readBuffTailInBytes         = 0;
    u64     readBuffHeadInBytes         = 0;

    io_queue() = default;
    io_queue( void* hFile, u64 readBufferSzBytes ) :
        readRingBuff{ ( u8* ) ht_os_virtual_alloc( readBufferSzBytes ), readBufferSzBytes },
        hIORing{ SysMakeIoRing( hFile, readRingBuff ) }
    {
        HT_ASSERT( IsPowOf2( readBufferSzBytes ) );
        HT_ASSERT( IsAlignedToPot( ( u64 ) &readRingBuff[ 0 ], RAW_DISK_SECTOR_ALIGNMENT ) );
        HT_ASSERT( IsAlignedToPot( std::size( readRingBuff ), RAW_DISK_SECTOR_ALIGNMENT ) );
    }

    byte_range /* byteRangeInDMABuff */ TryEnqueue( byte_range readReq )
    {
        const u64 subReqTail = submitted & ( NSLOTS - 1 );

        if( NSLOTS == ( submitted - completed ) ) return {};

        auto[ readBeg, bytesToRead
            ] = SysAlignReadToDiskSector( readReq.offset, readReq.size );
        HT_ASSERT( IsAlignedToPot( bytesToRead, RAW_DISK_SECTOR_ALIGNMENT ) );

        u64 usedInBytes     = readBuffTailInBytes - readBuffHeadInBytes;
        u64 physicalBytes   = std::size( readRingBuff ) / 2;
        if( ( usedInBytes + bytesToRead ) > physicalBytes ) return {};

        // NOTE: need to wrap around bc we're mirrored
        u64 offsetInBytes = readBuffTailInBytes & ( std::size( readRingBuff ) / 2 - 1 );
        ++submitsReqCounts[ subReqTail ];
        HT_ASSERT( IsAlignedToPot( offsetInBytes, RAW_DISK_SECTOR_ALIGNMENT ) );

        if( !SysTryPushIoRingRequest( hIORing, 0, offsetInBytes, readBeg,
            bytesToRead, &submitsReqCounts[ subReqTail ] ) ) return {};

        readBuffTailInBytes += bytesToRead;

        return { .offset = offsetInBytes + ( readReq.offset - readBeg ), .size = readReq.size };
    }

    HT_FORCEINLINE byte_range TryEnqueue( u64 readOffset, u64 readSize )
    {
        return TryEnqueue( { .offset = readOffset, .size = readSize } );
    }

    u64 Submit() { return ( FULL != SysIoRingSubmit( hIORing, 0 ) ) ? submitted++ : FULL; }

    u64 TryDrainCompletions()
    {
        for( u64* pSubmitReqCounter = nullptr; SysIoRingPollCompletion( hIORing, ( void** ) &pSubmitReqCounter ); )
        {
            --*pSubmitReqCounter;
        }

        // NOTE: queue-order drain
        while( ( completed < submitted ) && !submitsReqCounts[ completed & ( NSLOTS - 1 ) ] )
        {
            ++completed;
        }

        return completed;
    }
};

#endif //!HT_IO_QUEUE_H