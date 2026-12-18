#pragma once

#ifndef HT_IO_QUEUE_H
#define HT_IO_QUEUE_H

#include <ht_core_types.h>
#include <ht_vec_types.h>
#include <span>

#include <ht_utils.h>

#include <System/sys_disk_io.h>

struct simd256_slot_bitmap
{
    // NOTE: zero means free; 1 means taken
    std::span<u64x4>        bmp              = {};

    simd256_slot_bitmap() = default;
    simd256_slot_bitmap( u64 elemCount ) : bmp{ ht_virtual_new_array<u64x4>( ( elemCount + 255 ) / 256 ) } {}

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

// TODO: this needs to be atomic
struct bitmap
{
    struct hndl
    {
        u32 firstSlotIdx    : 25    = 0;
        u32 sizeInSlots     : 7     = 0; // NOTE: it goes from 1 to 64 !

        constexpr bool operator==( const hndl& ) const = default;
        constexpr operator bool() const { return hndl{} != *this; }
    };

    // NOTE: zero means free; 1 means taken
    std::span<u64> bmp = {};

    hndl Alloc( u32 sizeInSlots )
    {
        for( u64& qword : bmp )
        {
            // NOTE: Find...RunMask64 funcs work with our inverse conventions, ie 1 is taken 0 is free
            u64 currMask = FindNBitRunMask64( ~qword, sizeInSlots );
            if( currMask )
            {
                qword |= currMask;

                u32 slotIdx = ( u32 )( &qword - &bmp[ 0 ] ) * 64 + ( u32 ) std::countr_zero( currMask );

                return { .firstSlotIdx = slotIdx, .sizeInSlots = sizeInSlots };
            }
        }

        return {};
    }

    void Free( hndl hAlloc )
    {
        u64 qwordIdx    = hAlloc.firstSlotIdx >> 6;
        u64 fstBitIdx   = hAlloc.firstSlotIdx & 63;

        u64 slotRunMask =  ~0ull >> ( 64 - hAlloc.sizeInSlots );
        u64 freeMask    = slotRunMask << fstBitIdx;

        bmp[ qwordIdx ] &= ~freeMask;
    }
};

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
    u8*             pDstMem                     = nullptr;
    u64             srcDmaOffsetInBytes : 29    = 0;
    u64             dataSizeInBytes     : 27    = 0;
    u64             padding0            : 8     = 0;
    void*           pUserData                   = nullptr;
    bitmap::hndl    hDmaAlloc                   = {};
    u32             padding1                    = 0;
};


// TODO: we use a lot of bitfields here, arbitrarily chosen, need to enforce them somehow
template<u64 DMA_SLOT_BYTES = 8 << 10>
struct io_queue
{
    static constexpr u64    FULL                    = ~0ull;
    static constexpr u64    AUTO_SUBMIT_THRESHOLD   = 2;

    static_assert( IsPowOf2( DMA_SLOT_BYTES ) && IsAlignedToPot( DMA_SLOT_BYTES, RAW_DISK_SECTOR_ALIGNMENT ) );


    std::span<u8>           dmaReadBuff             = {};
    bitmap                  dmaAllocBmp             = {};
    u64                     dmaMemInUseSzInBytes    = {};

    sys_io_ring             sysIORing               = {};
    u64                     sysReqsSubmitted : 32   = 0;
    u64                     sysReqsCompleted : 32   = 0;

    std::span<io_request>   ioReqsBuff              = {};
    simd256_slot_bitmap     freeReqBmp              = {};


    io_queue() = default;
    io_queue( void* hFile, u64 readBufferSzBytes ) :
        dmaReadBuff{ ht_virtual_new_array<u8>(
            FwdAlignPot( readBufferSzBytes, DMA_SLOT_BYTES ) ) },
        dmaAllocBmp{ ht_virtual_new_array<u64>(
            ( ( std::size( dmaReadBuff ) / DMA_SLOT_BYTES ) + 63 ) / 64 ) },
        sysIORing{ SysMakeIoRing( SYS_IO_RING_MAX_QUEUE_SIZE,
            SYS_IO_RING_MAX_QUEUE_SIZE, hFile, AsBytesWritable( dmaReadBuff ) ) },
        ioReqsBuff{ ht_virtual_new_array<io_request>( sysIORing.submissionQueueSize ) },
        freeReqBmp{ sysIORing.submissionQueueSize }
    {}
    // TODO: if multiple producers we want to "cache" read tails and heads
    io_queue_error TryEnqueue( u64 readOffset, u64 readSize, std::span<u8> dstMem, void* pUserData )
    {
        HT_ASSERT( std::size( dstMem ) >= readSize );

        // NOTE: like DirectStorage we submit when the actual OS IoRing is at a certain threshold
        if( ( sysReqsSubmitted * AUTO_SUBMIT_THRESHOLD + 1 ) > sysIORing.submissionQueueSize )
        {
            if( FULL == SysIoRingSubmit( sysIORing.hndl, 0 ) ) return io_queue_error::OS_CMP_QUEUE_FULL;
            sysReqsSubmitted = 0;
        }


        auto[ readBeg, bytesToRead
            ] = SysAlignReadToDiskSector( readOffset, readSize );
        HT_ASSERT( IsAlignedToPot( bytesToRead, RAW_DISK_SECTOR_ALIGNMENT ) );

        if( ( dmaMemInUseSzInBytes + bytesToRead ) > std::size( dmaReadBuff ) ) return io_queue_error::DMA_FULL;

        bitmap::hndl hAlloc = dmaAllocBmp.Alloc( ( bytesToRead + DMA_SLOT_BYTES - 1 ) / DMA_SLOT_BYTES );
        if( !hAlloc ) return io_queue_error::DMA_FULL; // NOTE: this can happen due to fragmentation

        u64 ioReqSlotIdx = freeReqBmp.Alloc();
        if( ~0ull == ioReqSlotIdx )
        {
            dmaAllocBmp.Free( hAlloc );
            return io_queue_error::OS_SUB_QUEUE_FULL;
        }

        u64 offsetInBytes = DMA_SLOT_BYTES * hAlloc.firstSlotIdx;
        HT_ASSERT( ( offsetInBytes + ( readOffset - readBeg ) < ( 1ull << 29 ) ) && ( readSize < ( 1ull << 27 ) ) );

        io_request& ioReqREf = ioReqsBuff[ ioReqSlotIdx ] = {
            .pDstMem                = &dstMem[ 0 ],
            .srcDmaOffsetInBytes    = offsetInBytes + ( readOffset - readBeg ),
            .dataSizeInBytes        = readSize,
            .pUserData              = pUserData,
            .hDmaAlloc              = hAlloc
        };

        // NOTE: this can't fail under proper usage
        HT_ASSERT( SysTryPushIoRingRequest( sysIORing.hndl, 0, offsetInBytes,
            readBeg, bytesToRead, &ioReqREf ) );

        dmaMemInUseSzInBytes += hAlloc.sizeInSlots * DMA_SLOT_BYTES;
        ++sysReqsSubmitted;

        return io_queue_error::NONE;
    }

    io_queue_error Submit()
    {
        if( FULL == SysIoRingSubmit( sysIORing.hndl, 0 ) ) return io_queue_error::OS_SUB_QUEUE_FULL;

        sysReqsSubmitted = 0;

        return io_queue_error::NONE;
    }

    u64 TryDrainCompletions()
    {
        u64 drainedCompletions = 0;
        for( io_request* pIoReq = nullptr; SysIoRingPollCompletion( sysIORing.hndl, ( void** ) &pIoReq ); )
        {
            std::span<const u8> bytesView = AsBytes( dmaReadBuff );
            std::memcpy( pIoReq->pDstMem, &bytesView[ pIoReq->srcDmaOffsetInBytes ], pIoReq->dataSizeInBytes );
            freeReqBmp.Free( pIoReq - &ioReqsBuff[ 0 ] );
            dmaAllocBmp.Free( pIoReq->hDmaAlloc );
            dmaMemInUseSzInBytes -= pIoReq->hDmaAlloc.sizeInSlots * DMA_SLOT_BYTES;

            ++drainedCompletions;
        }

        return drainedCompletions;
    }

    u64 GetSubmissionQueueSize() const { return sysIORing.submissionQueueSize; }
};

#endif //!HT_IO_QUEUE_H