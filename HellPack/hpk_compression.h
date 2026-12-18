#pragma once

#ifndef HPK_COMPRESSION_H
#define HPK_COMPRESSION_H

#include <ht_core_types.h>
#include <ht_error.h>
#include <ht_mem_arena.h>

#include <span>

#define ZSTD_STATIC_LINKING_ONLY
#include <zstd.h>

#define ZSTD_CHECK( zstdExpr )                                                          \
do {                                                                                    \
    constexpr char DEV_ERR_STR[] = RUNTIME_ERR_LINE_FILE_STR;                           \
    u64 zstdRes = zstdExpr;                                                             \
    if( ZSTD_isError( zstdRes ) )                                                       \
    {                                                                                   \
        HtPrintErrAndDie( "{} \nERR: {}", DEV_ERR_STR, ZSTD_getErrorName( zstdRes ) );  \
    }                                                                                   \
} while( 0 )


#include <libdeflate.h>

constexpr u64   ZSTD_INTERNAL_COMPRESSION_LEVEL      = 3;

inline ZSTD_CCtx* HpkMakeZSTDStaticContext( arena_t auto& arena, u64 compressionLevel )
{
    u64        zstdSz   = ZSTD_estimateCCtxSize( ( i32 ) compressionLevel );
    ZSTD_CCtx* pZstdCtx = ZSTD_initStaticCCtx( arena.Alloc( zstdSz, 8 ), zstdSz );
    HT_ASSERT( pZstdCtx );
    ZSTD_CHECK( ZSTD_CCtx_reset( pZstdCtx, ZSTD_reset_parameters ) );
    ZSTD_CHECK( ZSTD_CCtx_setParameter( pZstdCtx, ZSTD_c_compressionLevel, compressionLevel ) );
    return pZstdCtx;
}

inline ZSTD_CStream* HpkMakeZSTDStreamingContext( arena_t auto& arena, u64 compressionLevel )
{
    u64           zstdSz   = ZSTD_estimateCStreamSize( ( i32 ) compressionLevel );
    ZSTD_CStream* pZstdCtx = ZSTD_initStaticCStream( arena.Alloc( zstdSz, 8 ), zstdSz );
    HT_ASSERT( pZstdCtx );
    ZSTD_CHECK( ZSTD_CCtx_reset( pZstdCtx, ZSTD_reset_parameters ) );
    ZSTD_CHECK( ZSTD_CCtx_setParameter( pZstdCtx, ZSTD_c_compressionLevel, compressionLevel ) );
    return pZstdCtx;
}

inline std::span<u8> HpkZSTDCompressInVrtArray(
    ZSTD_CCtx *const    pZstdCtx,
    std::span<const u8> rawView,
    virtual_array<u8>&  vrtArray
) {
    u64         compBound   = ZSTD_compressBound( std::size( rawView ) );
    std::span   copyMem     = vrtArray.append_range( std::views::repeat( ( u8 ) 0, ( i64 ) compBound ) );
    u64         compSize    = ZSTD_compress2( pZstdCtx, &copyMem[ 0 ], compBound,
        &rawView[ 0 ], std::size( rawView ) );

    ZSTD_CHECK( compSize );

    return copyMem.subspan( 0, compSize );
}

inline std::span<u8> HpkZSTDDecompressInVrtArray( std::span<const u8> compView, virtual_array<u8>& vrtArray )
{
    u64         rawSize = ZSTD_getFrameContentSize( &compView[ 0 ], std::size( compView ) );
    std::span   rawMem  = vrtArray.append_range( std::views::repeat( ( u8 ) 0, ( i64 ) rawSize ) );

    ZSTD_CHECK( ZSTD_decompress( &rawMem[ 0 ], rawSize, &compView[ 0 ], std::size( compView ) ) );

    return rawMem;
}

inline std::span<u8> HpkZSTDDecompressInMem( std::span<const u8> compView, std::span<u8> mem )
{
    u64 rawSize = ZSTD_getFrameContentSize( &compView[ 0 ], std::size( compView ) );
    HT_ASSERT( std::size( mem ) >= rawSize );
    ZSTD_CHECK( ZSTD_decompress( &mem[ 0 ], std::size( mem ), &compView[ 0 ], std::size( compView ) ) );

    return mem.subspan( 0, rawSize );
}

inline u64 HpkZSTDCompressStream(
    ZSTD_CStream *const pZstdCtx,
    std::span<const u8> rawView,
    auto&               fileBuff,
    virtual_arena&      arena
) {
    auto            outChunk    = std::span{ ArenaNewArray<u8>( arena, ZSTD_CStreamOutSize() ) };
    ZSTD_inBuffer   in          = { .src = &rawView[ 0 ], .size = std::size( rawView ), .pos = 0 };

    u64             compSize    = 0;
    for( u64 remaining = 1; remaining; )
    {
        ZSTD_outBuffer out = { .dst = &outChunk[ 0 ], .size = std::size( outChunk ), .pos = 0 };
        remaining = ZSTD_compressStream2( pZstdCtx, &out, &in, ZSTD_e_end );
        ZSTD_CHECK( remaining );

        fileBuff.AppendBytesBlocking( outChunk.subspan( 0, out.pos ) );

        compSize += out.pos;
    }

    return compSize;
}

inline libdeflate_gdeflate_compressor* HpkMakeGDeflateContext( u64 compressionLevel )
{
    libdeflate_gdeflate_compressor* pGDeflateCtx = libdeflate_alloc_gdeflate_compressor( ( i32 ) compressionLevel );
    HT_ASSERT( pGDeflateCtx );
    return pGDeflateCtx;
}

inline std::span<u8> HpkGDeflateCompressToVrtArray(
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

#endif //!HPK_COMPRESSION_H