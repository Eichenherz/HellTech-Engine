#pragma once

#ifndef HT_IO_QUEUE_H
#define HT_IO_QUEUE_H

#include <ht_core_types.h>
#include <span>

#include <ht_utils.h>

#include <ht_atomic_bitmap.h>
#include <ht_array.h>
#include <System/sys_disk_io.h>

// NOTE: these 2 values are hardcoded in the win kernel as max but it is simplest to just write them here
constexpr u64 IO_QUEUE_SUB_SLOT_NUM = 0x10000;
constexpr u64 IO_QUEUE_CMP_SLOT_NUM = 0x20000;

enum class io_queue_error : u32
{
    NONE = 0,
    OS_SUB_QUEUE_FULL,
    OS_CMP_QUEUE_FULL
};

constexpr bool operator!( io_queue_error err ) { return io_queue_error::NONE == err; }

struct io_request
{
    u64 hUserData = 0;
};

// NOTE: IoRings are not thread safe they're alike SPSC queues which makes out io_queue NOT thread safe
struct io_queue
{
    static constexpr u64    FULL                    = ~0ull;
    static constexpr u64    AUTO_SUBMIT_THRESHOLD   = 2;

    sys_io_ring             sysIORing           = {};
    // NOTE: these are for stats collection
    u64                     sysReqsSubmitted    = 0;
    u64                     sysReqsCompleted    = 0;

    std::span<io_request>   ioReqsBuff          = {};
    borrowed_array<u32>     freeReqIdxStack     = {};


    io_queue() = default;
    io_queue( void* hFile, std::span<u8> dmaReadBuff ) :
        //// NOTE: we enforce the dmaMem to be a 64 DMA_SLOT ... in order to fully cover the dmaBMP words.
        //// This is equally correct as the serve X bytes case BUT simplifies the logic inside.
        sysIORing{ SysMakeIoRing( IO_QUEUE_SUB_SLOT_NUM, IO_QUEUE_CMP_SLOT_NUM,
            hFile, AsBytesWritable( dmaReadBuff ) ) },
        ioReqsBuff{ ht_virtual_new_array<io_request>( sysIORing.submissionQueueSize ) },
        freeReqIdxStack{ ht_virtual_new_array<u32>( sysIORing.submissionQueueSize ), std::from_range,
            std::views::iota( 0u, ( u32 ) sysIORing.submissionQueueSize ) }
    {}

    io_queue_error TryEnqueue(
        u64 firstByteToRead,
        u64 readSizeInBytes,
        u64 firstDMAByteOffset,
        u64 dmaReadByteCnt,
        u64 hUserData
    ) {
        // NOTE: precond
        HT_ASSERT( IsAlignedToPot( firstByteToRead, RAW_DISK_SECTOR_ALIGNMENT )
            && IsAlignedToPot( readSizeInBytes, RAW_DISK_SECTOR_ALIGNMENT ) );
        HT_ASSERT( ( dmaReadByteCnt >= readSizeInBytes )
            && IsAlignedToPot( firstDMAByteOffset, RAW_DISK_SECTOR_ALIGNMENT ) );

        // NOTE: like DirectStorage we submit when the actual OS IoRing is at a certain threshold
        if( ( std::size( freeReqIdxStack ) * AUTO_SUBMIT_THRESHOLD + 1 ) <= sysIORing.submissionQueueSize )
        {
            if( io_queue_error::NONE != Submit() ) return io_queue_error::OS_SUB_QUEUE_FULL;
        }

        if( !std::size( freeReqIdxStack ) ) return io_queue_error::OS_SUB_QUEUE_FULL;

        u64 hIoReqSlotIdx = freeReqIdxStack.pop_back();

        io_request& ioReqREf = ioReqsBuff[ hIoReqSlotIdx ] = { .hUserData = hUserData };

        // NOTE: this can't fail under proper usage
        HT_ASSERT( SysTryPushIoRingRequest( sysIORing.hndl, 0, firstDMAByteOffset,
            firstByteToRead, readSizeInBytes, &ioReqREf ) );

        ++sysReqsSubmitted;

        return io_queue_error::NONE;
    }

    io_queue_error Submit()
    {
        if( FULL == SysIoRingSubmit( sysIORing.hndl, 0 ) ) return io_queue_error::OS_SUB_QUEUE_FULL;
        return io_queue_error::NONE;
    }

    u64 TryDrainCompletion()
    {
        io_request* pIoReq = nullptr;
        if( !SysIoRingPollCompletion( sysIORing.hndl, ( void** ) &pIoReq ) ) return 0;

        HT_ASSERT( pIoReq );

        ++sysReqsCompleted;

        // NOTE: defer free bc we want to return the pUserData then free the slot !
        defer{ freeReqIdxStack.push_back( ( u32 )( pIoReq - &ioReqsBuff[ 0 ] ) ); };

        return pIoReq->hUserData;
    }
};

#endif //!HT_IO_QUEUE_H