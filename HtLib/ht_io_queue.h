#pragma once

#ifndef HT_IO_QUEUE_H
#define HT_IO_QUEUE_H

#include <ht_core_types.h>
#include <ht_vec_types.h>
#include <span>

#include <ht_utils.h>

#include <System/sys_disk_io.h>

enum class io_queue_error : u32
{
    NONE,
    SUBMITS_FULL,
    DMA_FULL,
    OS_SUB_QUEUE_FULL,
    OS_CMP_QUEUE_FULL
};

constexpr bool operator!( io_queue_error err ) { return io_queue_error::NONE == err; }

struct io_request
{
    u8* pDstMem;
    u64 srcDmaOffsetInBytes : 32;
    u64 dataSizeInBytes     : 32;
    u64 dmaRawDataSzInBytes : 32;
    u64 submitId            : 32;
};

struct io_submit
{
    u64 diskAlignedBytesToReclaim   : 32 = 0;
    u64 enqueuedRequestsCount       : 32 = 0;
};

struct simd256_bitmap
{
    // NOTE: zero means free; 1 means taken
    std::span<u64x4>        bmp              = {};

    simd256_bitmap() = default;
    simd256_bitmap( u64 elemCount ) : bmp{ ht_virtual_new_array<u64x4>( ( elemCount + 255 ) / 256 ) } {}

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

template<u64 NSLOTS>
struct io_queue
{
    static_assert( IsPowOf2( NSLOTS ) );

    static constexpr u64    FULL                    = ~0ull;
    static constexpr u64    AUTO_SUBMIT_THRESHOLD   = 2;

    std::span<u8>           dmaMirroredRingBuff     = {};
    u64                     dmaBuffTailInBytes      = 0;
    u64                     dmaBuffHeadInBytes      = 0;

    sys_io_ring             sysIORing               = {};
    u64                     sysReqsSubmitted : 32   = 0;
    u64                     sysReqsCompleted : 32   = 0;

    std::span<io_request>   ioReqsBuff              = {};
    simd256_bitmap          freeReqBmp              = {};

    u64                     submitted               = 0;
    u64                     completed               = 0;
    io_submit               ioSubmits[ NSLOTS ]     = {};



    io_queue() = default;
    io_queue( void* hFile, u64 readBufferSzBytes ) :
        dmaMirroredRingBuff{ ( u8* ) ht_os_virtual_alloc_mirrored( readBufferSzBytes ), 2 * readBufferSzBytes },
        sysIORing{ SysMakeIoRing( SYS_IO_RING_MAX_QUEUE_SIZE,
            SYS_IO_RING_MAX_QUEUE_SIZE, hFile, dmaMirroredRingBuff ) },
        ioReqsBuff{ ht_virtual_new_array<io_request>( sysIORing.submissionQueueSize ) },
        freeReqBmp{ sysIORing.submissionQueueSize }
    {
        HT_ASSERT( IsPowOf2( readBufferSzBytes ) );
        HT_ASSERT( IsAlignedToPot( ( u64 ) &dmaMirroredRingBuff[ 0 ], RAW_DISK_SECTOR_ALIGNMENT ) );
        HT_ASSERT( IsAlignedToPot( std::size( dmaMirroredRingBuff ), RAW_DISK_SECTOR_ALIGNMENT ) );
    }

    io_queue_error TryEnqueue( u64 readOffset, u64 readSize, std::span<u8> dstMem )
    {
        HT_ASSERT( std::size( dstMem ) >= readSize );

        const u64 subReqTail = submitted & ( NSLOTS - 1 );

        if( NSLOTS == ( submitted - completed ) ) return io_queue_error::SUBMITS_FULL;

        auto[ readBeg, bytesToRead
            ] = SysAlignReadToDiskSector( readOffset, readSize );
        HT_ASSERT( IsAlignedToPot( bytesToRead, RAW_DISK_SECTOR_ALIGNMENT ) );

        u64 usedInBytes     = dmaBuffTailInBytes - dmaBuffHeadInBytes;
        u64 physicalBytes   = std::size( dmaMirroredRingBuff ) / 2;
        if( ( usedInBytes + bytesToRead ) > physicalBytes ) return io_queue_error::DMA_FULL;

        // NOTE: like DirectStorage we submit when the actual OS IoRing is at a certain threshold
        if( ( sysReqsSubmitted * AUTO_SUBMIT_THRESHOLD + 1 ) > sysIORing.submissionQueueSize )
        {
            if( FULL == SysIoRingSubmit( sysIORing.hndl, 0 ) ) return io_queue_error::OS_CMP_QUEUE_FULL;
            sysReqsSubmitted = 0;
        }

        // NOTE: need to wrap around bc we're mirrored
        u64 offsetInBytes = dmaBuffTailInBytes & ( std::size( dmaMirroredRingBuff ) / 2 - 1 );
        HT_ASSERT( IsAlignedToPot( offsetInBytes, RAW_DISK_SECTOR_ALIGNMENT ) );

        u64 ioReqSlotIdx = freeReqBmp.Alloc();
        if( ~0ull == ioReqSlotIdx ) return io_queue_error::OS_SUB_QUEUE_FULL;

        io_request& ioReqREf = ioReqsBuff[ ioReqSlotIdx ] = {
            .pDstMem                = &dstMem[ 0 ],
            .srcDmaOffsetInBytes    = offsetInBytes + ( readOffset - readBeg ),
            .dataSizeInBytes        = readSize,
            .dmaRawDataSzInBytes    = bytesToRead,
            .submitId               = submitted
        };

        dmaBuffTailInBytes += bytesToRead;

        // NOTE: this can't fail under proper usage
        HT_ASSERT( SysTryPushIoRingRequest( sysIORing.hndl, 0, offsetInBytes,
            readBeg, bytesToRead, &ioReqREf ) );

        ++sysReqsSubmitted;
        ++ioSubmits[ subReqTail ].enqueuedRequestsCount;
        ioSubmits[ subReqTail ].diskAlignedBytesToReclaim += bytesToRead;

        return io_queue_error::NONE;
    }

    u64 Submit()
    {
        bool couldSubmit = ( FULL != SysIoRingSubmit( sysIORing.hndl, 0 ) );
        sysReqsSubmitted = couldSubmit ? 0 : sysReqsSubmitted;
        return couldSubmit ? submitted++ : FULL;
    }

    u64 TryDrainCompletions()
    {
        for( io_request* pIoReq = nullptr; SysIoRingPollCompletion( sysIORing.hndl, ( void** ) &pIoReq ); )
        {
            io_submit& currentSubmit = ioSubmits[ pIoReq->submitId & ( NSLOTS - 1 ) ];
            --currentSubmit.enqueuedRequestsCount;
            std::memcpy( pIoReq->pDstMem, &dmaMirroredRingBuff[ pIoReq->srcDmaOffsetInBytes ], pIoReq->dataSizeInBytes );
            freeReqBmp.Free( pIoReq - &ioReqsBuff[ 0 ] );
        }

        // NOTE: queue-order drain
        while( completed < submitted )
        {
            io_submit& currentCompletedSubmit = ioSubmits[ completed & ( NSLOTS - 1 ) ];
            if( currentCompletedSubmit.enqueuedRequestsCount ) break;

            dmaBuffHeadInBytes += currentCompletedSubmit.diskAlignedBytesToReclaim;

            currentCompletedSubmit = {}; // NOTE: clear
            ++completed;
        }

        return completed;
    }
};

#endif //!HT_IO_QUEUE_H