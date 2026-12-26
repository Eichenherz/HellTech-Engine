#pragma once

#ifndef HT_IO_QUEUE_H
#define HT_IO_QUEUE_H

#include <ht_core_types.h>
#include <span>

#include <ht_utils.h>

#include <ht_atomic_bitmap.h>

#include <System/sys_disk_io.h>

enum class io_queue_error : u32
{
    NONE = 0,
    DMA_FULL,
    OS_SUB_QUEUE_FULL,
    OS_CMP_QUEUE_FULL
};

constexpr bool operator!( io_queue_error err ) { return io_queue_error::NONE == err; }

struct io_request
{
    static constexpr u64    DMA_OFFSET_BITS = 29;
    static constexpr u64    DATA_SZ_BITS    = 27;

    using hndl32 = atomic_bitmap::hndl;

    u8*     pDstMem                                 = nullptr;
    u64     srcDmaOffsetInBytes : DMA_OFFSET_BITS   = 0;
    u64     dataSizeInBytes     : DATA_SZ_BITS      = 0;
    u64     padding0            : 8                 = 0;
    void*   pUserData                               = nullptr;
    hndl32  hDmaAlloc                               = {};
    u32     padding1                                = 0;
};


// TODO: we use a lot of bitfields here, arbitrarily chosen, need to enforce them somehow
template<u64 DMA_SLOT_BYTES = 8 << 10>
struct io_queue
{
    static constexpr u64    FULL                    = ~0ull;
    static constexpr u64    AUTO_SUBMIT_THRESHOLD   = 2;

    static_assert( IsPowOf2( DMA_SLOT_BYTES ) && IsAlignedToPot( DMA_SLOT_BYTES, RAW_DISK_SECTOR_ALIGNMENT ) );
    // NOTE: basically, can the dataSizeFit in at most 1 full bmpWord ?
    static_assert( ( 64 * DMA_SLOT_BYTES ) < ( 1ull << io_request::DATA_SZ_BITS ) );


    std::span<u8>           dmaReadBuff         = {};
    atomic_bitmap           dmaAllocBmp         = {};

    sys_io_ring             sysIORing           = {};
    // NOTE: these are for stats collection
    u64                     sysReqsSubmitted    = 0;
    u64                     sysReqsCompleted    = 0;

    std::span<io_request>   ioReqsBuff          = {};
    // TODO: maybe make an overload for the 1-slot case ?
    atomic_bitmap           freeReqBmp          = {};
    u64                     ioReqsSubmitted     = 0;


    io_queue() = default;
    io_queue( void* hFile, u64 readBufferSzBytes ) :
        // NOTE: we enforce the dmaMem to be a 64 DMA_SLOT ... in order to fully cover the dmaBMP words.
        // This is equally correct as the serve X bytes case BUT simplifies the logic inside.
        dmaReadBuff{ ht_virtual_new_array<u8>(
            FwdAlignPot( readBufferSzBytes, 64 * DMA_SLOT_BYTES ) ) },
        dmaAllocBmp{ ht_virtual_new_array<atomic_u64>( std::size( dmaReadBuff ) / ( 64 * DMA_SLOT_BYTES ) ) },
        // NOTE: these 2 values are hardcoded in the win kernel as max but it is simplest to just write them here
        // bc we then enforce out alignment of 256 bits non intrusively
        sysIORing{ SysMakeIoRing( 0x10000, 0x20000,
            hFile, AsBytesWritable( dmaReadBuff ) ) },
        ioReqsBuff{ ht_virtual_new_array<io_request>( sysIORing.submissionQueueSize ) },
        freeReqBmp{ ht_virtual_new_array<atomic_u64>( ( sysIORing.submissionQueueSize + 63 ) / 64 ) }
    {
        HT_ASSERT( std::size( dmaReadBuff ) <= ( 1ull << io_request::DMA_OFFSET_BITS ) );
    }
    // TODO: if multiple producers we want to "cache" read tails and heads
    io_queue_error TryEnqueue( u64 readOffset, u64 readSize, std::span<u8> dstMem, void* pUserData )
    {
        HT_ASSERT( std::size( dstMem ) >= readSize );

        // NOTE: like DirectStorage we submit when the actual OS IoRing is at a certain threshold
        if( ( ioReqsSubmitted * AUTO_SUBMIT_THRESHOLD + 1 ) > sysIORing.submissionQueueSize )
        {
            if( FULL == SysIoRingSubmit( sysIORing.hndl, 0 ) ) return io_queue_error::OS_SUB_QUEUE_FULL;
            ioReqsSubmitted = 0;
        }

        auto[ readBeg, bytesToRead
            ] = SysAlignReadToDiskSector( readOffset, readSize );
        HT_ASSERT( IsAlignedToPot( bytesToRead, RAW_DISK_SECTOR_ALIGNMENT ) );

        io_request::hndl32 hAlloc = dmaAllocBmp.Alloc( ( bytesToRead + DMA_SLOT_BYTES - 1 ) / DMA_SLOT_BYTES );
        if( !hAlloc ) return io_queue_error::DMA_FULL; // NOTE: this can also happen due to fragmentation

        io_request::hndl32 hReqSlot = freeReqBmp.Alloc( 1 );
        if( !hReqSlot )
        {
            dmaAllocBmp.Free( hAlloc );
            return io_queue_error::OS_SUB_QUEUE_FULL;
        }

        // NOTE: bc we read raw we also need it to be sector aligned
        u64 sectorAlignedFirstByte = DMA_SLOT_BYTES * hAlloc.firstSlotIdx;

        io_request& ioReqREf = ioReqsBuff[ hReqSlot.firstSlotIdx ] = {
            .pDstMem                = &dstMem[ 0 ],
            .srcDmaOffsetInBytes    = sectorAlignedFirstByte + ( readOffset - readBeg ),
            .dataSizeInBytes        = readSize,
            .pUserData              = pUserData,
            .hDmaAlloc              = hAlloc
        };

        // NOTE: this can't fail under proper usage
        HT_ASSERT( SysTryPushIoRingRequest( sysIORing.hndl, 0, sectorAlignedFirstByte,
            readBeg, bytesToRead, &ioReqREf ) );

        ++ioReqsSubmitted;
        ++sysReqsSubmitted;

        return io_queue_error::NONE;
    }

    io_queue_error Submit()
    {
        if( FULL == SysIoRingSubmit( sysIORing.hndl, 0 ) ) return io_queue_error::OS_SUB_QUEUE_FULL;

        ioReqsSubmitted = 0;

        return io_queue_error::NONE;
    }

    void* TryDrainCompletion()
    {
        io_request* pIoReq = nullptr;
        SysIoRingPollCompletion( sysIORing.hndl, ( void** ) &pIoReq );

        if( !pIoReq ) return nullptr;

        std::span<const u8> bytesView = AsBytes( dmaReadBuff );
        std::memcpy( pIoReq->pDstMem, &bytesView[ pIoReq->srcDmaOffsetInBytes ], pIoReq->dataSizeInBytes );
        dmaAllocBmp.Free( pIoReq->hDmaAlloc );
        ++sysReqsCompleted;

        // NOTE: defer free bc we want to return the pUserData then free the slot !
        defer{ freeReqBmp.Free( { ( u32 )( pIoReq - &ioReqsBuff[ 0 ] ), 1 } ); };

        return pIoReq->pUserData;
    }
};

#endif //!HT_IO_QUEUE_H