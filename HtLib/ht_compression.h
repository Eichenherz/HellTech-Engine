#pragma once

#ifndef HT_COMPRESSION_H
#define HT_COMPRESSION_H

#include <ht_core_types.h>
#include <ht_error.h>
#include <ht_mem_arena.h>

#include <span>

#include <zxc.h>

#define ZXC_CHECK( zxcExpr )                                                                \
do {                                                                                        \
    constexpr char DEV_ERR_STR[] = RUNTIME_ERR_LINE_FILE_STR;                               \
    i64 zxcRes = zxcExpr;                                                                   \
    if( zxcRes < 0 )                                                                        \
    {                                                                                       \
        HtPrintErrAndDie( "{} \nERR: {}", DEV_ERR_STR, zxc_error_name( ( i32 ) zxcRes ) );  \
    }                                                                                       \
} while( 0 )


#include <libdeflate.h>

constexpr u64   ZXC_INTERNAL_COMPRESSION_LEVEL      = 3;

inline zxc_cctx* HtMakeZXCStaticContext( arena_t auto& arena, u64 compressionLevel )
{
    u64       zxcSz   = zxc_static_cctx_workspace_size( ZXC_BLOCK_SIZE_MAX, ( i32 ) compressionLevel );
    zxc_cctx* pZxcCtx = zxc_init_static_cctx( arena.Alloc( zxcSz, 64 ),
        zxcSz, ZXC_BLOCK_SIZE_MAX, ( i32 ) compressionLevel );
    HT_ASSERT( pZxcCtx );
    return pZxcCtx;
}

inline std::span<u8> HtZXCCompressFitInVrtArray(
    zxc_cctx *const     pZxcCtx,
    std::span<const u8> rawView,
    virtual_array<u8>&  vrtArray
) {
    u64         compBound   = zxc_compress_bound( std::size( rawView ) );
    std::span   copyMem     = vrtArray.append_range( std::views::repeat( ( u8 ) 0, ( i64 ) compBound ) );
    i64         compSize    = zxc_compress_cctx( pZxcCtx, &rawView[ 0 ], std::size( rawView ),
        &copyMem[ 0 ], compBound );

    ZXC_CHECK( compSize );

    vrtArray.shrink_by( compBound - compSize );

    return copyMem.subspan( 0, compSize );
}

inline std::span<u8> HtZXCDecompressInVrtArray( std::span<const u8> compView, virtual_array<u8>& vrtArray )
{
    u64         rawSize = zxc_get_decompressed_size( &compView[ 0 ], std::size( compView ) );
    std::span   rawMem  = vrtArray.append_range( std::views::repeat( ( u8 ) 0, ( i64 ) rawSize ) );

    ZXC_CHECK( zxc_decompress( &compView[ 0 ], std::size( compView ), &rawMem[ 0 ], rawSize ) );

    return rawMem;
}

inline std::span<u8> HtZXCDecompressInMem( std::span<const u8> compView, arena_t auto& arena )
{
    u64             rawSize = zxc_get_decompressed_size( &compView[ 0 ], std::size( compView ) );
    std::span<u8>   rawMem  = ArenaNewArray<u8>( arena, rawSize );

    ZXC_CHECK( zxc_decompress( &compView[ 0 ], std::size( compView ), &rawMem[ 0 ], rawSize ) );

    return rawMem;
}

inline libdeflate_gdeflate_compressor* HtMakeGDeflateContext( u64 compressionLevel )
{
    libdeflate_gdeflate_compressor* pGDeflateCtx = libdeflate_alloc_gdeflate_compressor( ( i32 ) compressionLevel );
    HT_ASSERT( pGDeflateCtx );
    return pGDeflateCtx;
}

inline std::span<u8> HtGDeflateCompressToVrtArray(
    libdeflate_gdeflate_compressor* pGDeflateCtx,
    std::span<const u8>             src,
    virtual_array<u8>&              vrtArray
) {
    constexpr u64 GD_PAGE_SZ = 64 * KB;

    u64 gDflPageCount       = 0;
    u64 gDflBoundInBytes    = libdeflate_gdeflate_compress_bound( pGDeflateCtx, std::size( src ), &gDflPageCount );
    u64 gDflPageNumBound    = gDflBoundInBytes / gDflPageCount;

    u64 blobBoundInBytes    = gDflPageCount * sizeof( u32 ) + gDflBoundInBytes;

    std::span<u8>  outBlob  = vrtArray.append_range( std::views::repeat( ( u8 ) 0, ( i64 ) blobBoundInBytes ) );

    std::span<u32>  gdPages = { ( u32* ) &outBlob[ 0 ], gDflPageCount };
    u8*             pOut    = &outBlob[ gDflPageCount * sizeof( u32 ) ];

    for( auto[ srcPage, pageSz ]
        : std::views::zip( std::views::chunk( src, ( i64 ) GD_PAGE_SZ ), gdPages ) )
    {
        libdeflate_gdeflate_out_page outPage = { pOut, gDflPageNumBound };

        pageSz = ( u32 ) libdeflate_gdeflate_compress( pGDeflateCtx, &srcPage[ 0 ],
            std::size( srcPage ), &outPage, 1 );
        HT_ASSERT( pageSz );

        pOut += pageSz;
    }

    vrtArray.shrink_by( blobBoundInBytes - ( pOut - &outBlob[ 0 ] ) );

    return outBlob.subspan( 0, pOut - &outBlob[ 0 ] );
}

#endif //!HT_COMPRESSION_H