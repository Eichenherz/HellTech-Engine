#include <filesystem>
namespace fs = std::filesystem;

#include <atomic>
#include <thread>
#include <print>
#include <span>
#include <ranges>
#include <chrono>

#include <ht_core_types.h>
#include <ht_error.h>
#include <ht_vec_types.h>
#include <ht_macros.h>
#include <ht_gfx_types.h>
#include <hell_pack.h>

#include <ht_math.h>
#include <System/sys_disk_io.h>

#include "hpk_containers.h"

#include "hpk_gltf_types.h"
#include "hpk_meshopt_pipeline.h"
#include "hp_encoding.h"
#include "hp_bcn_compression.h"
#include "gltf_loader.h"
#include "hp_types_internal.h"

#include "hpk_bvh.h"

#include <ittnotify.h>

struct itt_section
{
    itt_section(){ __itt_resume(); }
    ~itt_section(){ __itt_pause(); }

    NO_MOVE();
    NO_COPY();
};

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


static const u64 g_ThreadCount = 6;

thread_local static std::array g_ThreadArenas = {
    virtual_arena{ 2 * GB },
    virtual_arena{ 2 * GB },
    virtual_arena{ 2 * GB },
};

struct hpk_file_buffer
{
    void*       hFile   = nullptr;
    atomic_u64  cursor  = 0;

    hpk_file_buffer() = default;
    hpk_file_buffer( const sys_path& sysPath ) : hpk_file_buffer{ ( const char* ) sysPath } {}
    hpk_file_buffer( const char* filePath ) : hFile{ ht_os_create_file( filePath,
        file_permission_t::WRITE, file_create_t::OVERWRITE, file_access_t::CONCURRENT ) } {}
    hpk_file_buffer( std::string_view filePath ) : hpk_file_buffer{ &filePath[ 0 ] } {}

    u64 AppendBytesBlocking( std::span<const u8> rawBytes )
    {
        u64 offsetInBytes = SysAtomicAdd64<sys_fence_t::REL>( &cursor, std::size( rawBytes ) );
        SysFileWriteConcurrentBlocking( hFile, offsetInBytes, rawBytes );
        return offsetInBytes;
    }

    void RewindTo( u64 newCursorPosInBytes ) { cursor = newCursorPosInBytes; }
};

inline void HpkFileBufferClose( hpk_file_buffer& fileBuff )
{
    if( 0 == fileBuff.cursor ) { ht_delete_file_by_handle( fileBuff.hFile ); }
    ht_os_close_file( fileBuff.hFile );
}

struct hpk_ctx
{
    hpk_gltf_data           gltfData            = {};
    hpk_concurrent_cell_map concurrentCellMap   = {};
    std::span<atomic_u64>   atomicMeshSeenBmp   = {};
    sys_path                tmpDirSysPath       = {};
};

static hpk_ctx* g_pHpkCtx = nullptr;

alignas( HT_CACHE_LINE_SZ ) static std::atomic<u64> g_AtomicJobsCounter = 0;

constexpr bool validatePosEncoding      = true;
constexpr bool validateNormalEncoding   = true;

// NOTE: these are contiguous
struct hpk_quantized_mlts
{
    std::span<gpu_meshlet>  meshlets;
    std::span<u8>			payload;
};

static hpk_quantized_mlts HpkQuantizeMeshlets( std::span<const hpk_meshlet> meshlets, virtual_arena& backingArena )
{
    constexpr u64 vtxPosBound   = MAX_VTX_PER_MLT * QUANT_POS_BIT_DEPTH_BOUND;
    constexpr u64 vtxNormBound  = MAX_VTX_PER_MLT;
    constexpr u64 idxBuffBound  = MLT_MAX_INDEX * LODS_PER_MESHLET;
    constexpr u64 payloadBound  = vtxPosBound + vtxNormBound + idxBuffBound;

    u64  mltCount   = std::size( meshlets );

    auto gpuMlts    = borrowed_array{ ArenaNewArray<gpu_meshlet>( backingArena, mltCount ) };
    auto gpuPayload = borrowed_array{ ArenaNewArray<u8>( backingArena, payloadBound * mltCount ) };

	for( const hpk_meshlet& m : meshlets )
	{
	    HT_ASSERT( std::size( m.pos ) == std::size( m.norm ) );

		auto[ aabbMin, aabbMax ] = ComputeAabb( m.pos );
        // NOTE: skip meshlets that collapse to a point
	    if( ht::all( float3{} == ( aabbMax - aabbMin ) ) ) continue;

		mlt_quantized_grid mltEncodingGrid = HpkMakeMltQuantizedGrid( aabbMin, aabbMax );

		u32 packed8888_XYZ_Grid_BitDepth = mltEncodingGrid.bitDepthPerAxis.x
			| ( mltEncodingGrid.bitDepthPerAxis.y << 8 )
			| ( mltEncodingGrid.bitDepthPerAxis.z << 16 )
			| ( mltEncodingGrid.gridResInBits << 24 );

		u32 packed8_12_12_VtxCount_Lod_01_IdxCount = u32( std::size( m.pos ) )
			| ( u32( std::size( m.indices ) ) << 8 )
			| ( u32( std::size( m.idxLod ) ) << 20 ); // TODO: check this !

		HT_ASSERT( ( std::size( m.pos ) < 256 )
		    && ( std::size( m.idxLod ) < MLT_MAX_INDEX )
		    && ( std::size( m.indices ) < MLT_MAX_INDEX ) );

	    u64 posBitstreamBackingMem[ vtxPosBound ] = {};
	    auto posBuff = bit_stream{ { posBitstreamBackingMem } };

		for( pkd_fp32x3 p : m.pos )
		{
			u32x3 enc = HpkEncodeMltVertexPosition( mltEncodingGrid, p );

			posBuff.AppendBits( enc.x, mltEncodingGrid.bitDepthPerAxis.x );
			posBuff.AppendBits( enc.y, mltEncodingGrid.bitDepthPerAxis.y );
			posBuff.AppendBits( enc.z, mltEncodingGrid.bitDepthPerAxis.z );

			//if constexpr( validatePosEncoding ) HT_ASSERT( HpkDecodeVerifyQuantized( p, enc, mltEncodingGrid ) );
		}

	    inline_array<oct16x2, vtxNormBound> vtxNormals = {};
	    for( pkd_fp32x3 n : m.norm )
	    {
	        float2  octN        = EncodeOctaNormal( n );
	        oct16x2 encNormal   = SnormBits<16>( octN.x ) | ( SnormBits<16>( octN.y ) << 16 );

	        vtxNormals.push_back( encNormal );

	        if constexpr( validateNormalEncoding )
	        {
	            //HT_ASSERT( HpkDecodeVerifyQuantized( p, enc, mltEncodingGrid ) );
	        }
	    }

	    inline_array<u8, idxBuffBound> idxBuff = {};
		idxBuff.append_range( m.indices );
	    idxBuff.append_range( ( FLT_MAX != m.lodError ) ? std::span{ m.idxLod } : std::span<const u8>{} );

	    HT_ASSERT( std::ranges::size( posBuff ) && std::size( vtxNormals ) && std::size( idxBuff ) );

	    gpuMlts.push_back( {
	        .aabbMin								= ( pkd_fp32x3 ) mltEncodingGrid.quantAabbMin,
            .aabbMax								= ( pkd_fp32x3 ) mltEncodingGrid.quantAabbMax,
            .offsetInPayload                          = std::size( gpuPayload ),
            .packed8888_XYZ_Grid_BitDepth			= packed8888_XYZ_Grid_BitDepth,
            .packed8_12_12_VtxCount_Lod_01_IdxCount	= packed8_12_12_VtxCount_Lod_01_IdxCount,
            .lodError								= m.lodError
        } );

	    gpuPayload.append_range( AsBytes( posBuff ) );
	    // NOTE: on the gpu we need to read the indices and vertices aligned !
	    HT_ASSERT( IsAlignedToPot( std::size( gpuPayload ), sizeof( u32 ) ) );

	    gpuPayload.append_range( AsBytes( vtxNormals ) );
	    gpuPayload.append_range( AsBytes( idxBuff ) );

	    gpuPayload.resize( FwdAlignPot( std::size( gpuPayload ), sizeof( u32 ) ), 0 );
	    // NOTE: on the gpu we need to read the indices and vertices aligned !
	    HT_ASSERT( IsAlignedToPot( std::size( gpuPayload ), sizeof( u32 ) ) );
	}

    HT_ASSERT( std::size( gpuMlts ) );

    return { .meshlets = gpuMlts, .payload = gpuPayload };
}

// TODO: add one in sys_sync
inline void AtomicWait( const std::atomic<u64>& waitAddr, u64 waitVal )
{
    for( ;; )
    {
        u64 seenVal = waitAddr.load( std::memory_order_acquire );
        if( seenVal >= waitVal ) break;
        waitAddr.wait( seenVal );
    }
}
inline void HpkExitWithMsg( std::string_view msg )
{
    std::println( stderr, "{}", msg );
    std::exit( -1 );
}

inline ZSTD_CCtx* HpkMakeZSTDContext()
{
    u64        zstdSz   = ZSTD_estimateCCtxSize( ZSTD_COMPRESSION_LEVEL );
    ZSTD_CCtx* pZstdCtx = ZSTD_initStaticCCtx( g_ThreadArenas[ 2 ].Alloc( zstdSz, 8 ), zstdSz );
    HT_ASSERT( pZstdCtx );
    return pZstdCtx;
}

inline std::span<u8> HpkZSTDCompress( ZSTD_CCtx *const pZstdCtx, std::span<const u8> rawView, virtual_arena& arena )
{
    u64     compBound   = ZSTD_compressBound( std::size( rawView ) );
    auto    copyMem     = std::span{ ( u8* ) arena.Alloc( compBound, 8 ), compBound };
    u64     compSize    = ZSTD_compressCCtx( pZstdCtx, &copyMem[ 0 ], compBound, std::data( rawView ),
        std::size( rawView ), ZSTD_COMPRESSION_LEVEL );
    ZSTD_CHECK( compSize );
    HT_ASSERT( std::size( rawView ) > compSize );
    return copyMem.subspan( 0, compSize );
}

static void HpkBinNodesParallelJob( const CONTIGUOUS_RANGE_T auto& subtrees )
{
    auto localNodesBuff = virtual_array<raw_node>{{ 1 * GB }};

    defer {
        ht_os_virtual_release( localNodesBuff.arena.mem );
    };

    for( ;; )
    {
        u64 currJobIdx = g_AtomicJobsCounter.fetch_add( 1, std::memory_order_relaxed );
        if( currJobIdx >= std::size( subtrees ) ) break;

        const auto[ uidKeyStr, rootNodeIdx ] = subtrees[ currJobIdx ];

        HpkGltfWalkDrawablesSubtree( g_pHpkCtx->gltfData, g_pHpkCtx->gltfData.nodes[ rootNodeIdx ], localNodesBuff );
    }

    for( const raw_node& raw : localNodesBuff )
    {
        float3  center      = ht::vec_rot( raw.aabbCenter * raw.toWorld.s, raw.toWorld.r ) + raw.toWorld.t;
        float   radius      = ht::length( raw.aabbExtent * raw.toWorld.s );
        i16x4   hiCellID    = HpkBinToHierarchicalGridCell( center, radius );
        u64     key         = std::bit_cast<u64>( hiCellID );

        concurrent_virtual_array<raw_node>& nodes = *g_pHpkCtx->concurrentCellMap.GetOrClaimSlot( key );
        nodes.push_back( raw );
    }
}

struct hpk_surf_chunk // NOTE: payload is laid as [ pos ][ attrs ][ idx ]
{
    trs_t   xform                   = {};

    u64     pldFirstByte    : 32    = 0;
    u64     posNumElems     : 32    = 0;
    u64     posPldSz        : 32    = 0;
    u64     attrNumElems    : 32    = 0;
    u64     attrPldSz       : 32    = 0;
    u64     idxNumElems     : 32    = 0;
    u64     idxPldSz        : 32    = 0;
};

struct hpk_raw_cell_file_desc
{
    u64     surfFirstByte   : 32    = 0;
    u64     surfBuffSz      : 32    = 0;
    i16x4   id                      = 0;
};

constexpr char HPK_RAW_CELL_FILE_FMT[] = "{}\\hpk_raw_cell_surfaces_{}_{}_{}_{}.in";

static void HpkCreateCellsStaticSurfacesParallelJob( std::span<const hpk_cell_slot> cellsSlots )
{
    virtual_arena& outArena     = g_ThreadArenas[ 0 ];
    virtual_arena& tmpArena     = g_ThreadArenas[ 1 ];
    virtual_arena& meshoptArena = g_ThreadArenas[ 2 ];

    // NOTE: keep as `pkd_fp32x3` bc of limited mem
    auto cellPosBuff    = virtual_array<pkd_fp32x3>{{ 256 * MB }};
    auto cellAttrBuff   = virtual_array<pkd_fp32x3>{{ 256 * MB }};
    auto cellMltHdrs    = virtual_array<hpk_mlt_header>{{ 32 * MB }};
    auto cellMltPool    = virtual_array<u8>{{ 128 * MB }};

    defer {
        // NOTE: to save more mem
        for( auto& arena : g_ThreadArenas )
        {
            arena.RewindBy( arena.Mark() );
        }

        ht_os_virtual_release( cellPosBuff.arena.mem );
        ht_os_virtual_release( cellAttrBuff.arena.mem );
        ht_os_virtual_release( cellMltHdrs.arena.mem );
        ht_os_virtual_release( cellMltPool.arena.mem );
    };

    for( ;; )
    {
        u64 currJobIdx = g_AtomicJobsCounter.fetch_add( 1, std::memory_order_relaxed );
        if( currJobIdx >= std::size( cellsSlots ) ) break;

        cellPosBuff.clear();
        cellAttrBuff.clear();
        cellMltHdrs.clear();
        cellMltPool.clear();

        scoped_arena<virtual_arena> memScopesJob[] = { outArena, tmpArena, meshoptArena };

        const hpk_cell_slot& thisCell = cellsSlots[ currJobIdx ];
        // NOTE: we wanna do this first so we get a better quant gird for the morton sort later
        i16x4   cellKey         = std::bit_cast<i16x4>( thisCell.cellKey );
        float   cellScale       = float( MIN_GRID_CELL_DIM_IN_METERS << cellKey.w );
        float3  cellWorldCenter = ( ht::vec_cast<float3>( cellKey.xyz ) + 0.5f ) * cellScale;

        for( const raw_node& raw : thisCell.nodes )
        {
            scoped_arena<virtual_arena> memScopesSec[] = { outArena, tmpArena, meshoptArena };

            // TODO: make this explicit
            u32x2 meshPrinIdx = std::bit_cast<u32x2>( raw.meshHash );

            const hpk_gltf_mesh&        gltfMesh = g_pHpkCtx->gltfData.meshes[ meshPrinIdx.x ];
            const hpk_gltf_primitive&   gltfPrim = gltfMesh.primitives[ meshPrinIdx.y ];

            raw_mesh rawMesh = HpkProcessGltfPrim( g_pHpkCtx->gltfData, gltfMesh, gltfPrim, outArena );

            MeshoptNormalize( rawMesh.pos, rawMesh.norm, rawMesh.idx, tmpArena );
            MeshoptReindexMesh( rawMesh.pos, rawMesh.norm, rawMesh.idx, tmpArena );

            trs_t toCell = { .t = raw.toWorld.t - cellWorldCenter, .r = raw.toWorld.r, .s = raw.toWorld.s };

            u32 globalVtxIdOffset = ( u32 ) std::size( cellPosBuff );
            std::span<pkd_fp32x3> currMeshPos = cellPosBuff.append_range( rawMesh.pos );

            for( pkd_fp32x3& pos : currMeshPos )
            {
                pos = pkd_fp32x3( toCell.t + ht::vec_rot( float3( pos ) * toCell.s, toCell.r ) );
            }

            std::span<pkd_fp32x3> currMeshNorm = cellAttrBuff.append_range( rawMesh.norm );
            for( pkd_fp32x3& norm : currMeshNorm )
            {
                norm = pkd_fp32x3( ht::normalize( ht::vec_rot( float3( norm ) / toCell.s, toCell.r ) ) );
            }

            // NOTE: ideally we'd do the initial clusterization after the whole cell is assembled;
            // but my current machine is pretty low tier; that is why we compress the meshlets too
            MeshoptClusterizeCompressed<pkd_fp32x3>( currMeshPos, rawMesh.idx, meshlet_config{}, globalVtxIdOffset,
                tmpArena, cellMltHdrs, cellMltPool );

        }
        // NOTE: bc we're tight on memory, we can safely release
        // the raw_nodes of this cell after "expanding" the geometry
        ht_os_virtual_release( thisCell.nodes.mem );

        std::span<hpk_surf_node> cellSurfaces = {};
        {
            scoped_arena<virtual_arena> memScopesMerge[] = { outArena, tmpArena };

            std::span mltsToSort = ArenaNewArray<hpk_sortable_mlt>( tmpArena, std::size( cellMltHdrs ) );
            for( auto[ mltHdr, sortableMlt ] : std::views::zip( cellMltHdrs, mltsToSort ) )
            {
                auto[ vtxIds, _ ] = MeshoptDecodeMeshlet( cellMltPool, mltHdr );
                auto[ aabbMin, aabbMax ] = ComputeAabb( ht::permuted_view( cellPosBuff, vtxIds ) );

                sortableMlt = { .aabbMin = aabbMin, .aabbMax = aabbMax, .mltHdr = mltHdr };
            }

            // TODO: maybe we wanna shuffle less data around
            std::span mortonSortedMlts = HpkMortonSortPrims_PLOC( mltsToSort, cellScale, tmpArena, outArena );

            auto LmdbSurfStopHeuristic = [ cellScale ]( float3 mergedAabb ) -> bool
            {
                return ht::any( ( 4.0f * mergedAabb ) > cellScale );
            };
            auto[ bvh2Nodes, numRoots ] = HpkBuildBvh2_PLOC( mortonSortedMlts,
                outArena, LmdbSurfStopHeuristic );

            cellMltHdrs.clear();
            cellSurfaces = ArenaNewArray<hpk_surf_node>( g_ThreadArenas[ 2 ], numRoots );
            for( u32 ri = 0; ri < numRoots; ++ri )
            {
                inline_array<u32, 64> bvhStack = { ri };

                u32 firstMltIdx = std::size( cellMltHdrs );

                while( std::size( bvhStack ) )
                {
                    hpk_ploc_bhv_node node = bvh2Nodes[ bvhStack.pop_back() ];
                    if( node.isLeaf )
                    {
                        cellMltHdrs.push_back( mortonSortedMlts[ node.firstIdx ].mltHdr );
                        continue;
                    }
                    bvhStack.append_range( std::array{ node.firstIdx + 1u, node.firstIdx } );
                }

                cellSurfaces[ ri ] = {
                    .aabbMin    = bvh2Nodes[ ri ].aabbMin,
                    .aabbMax    = bvh2Nodes[ ri ].aabbMax,
                    .firstMlt   = firstMltIdx,
                    .mltCount   = ( u32 ) ( std::size( cellMltHdrs ) - firstMltIdx )
                };
            }
        }

        auto cellFileBuff = hpk_file_buffer{ sys_path{ HPK_RAW_CELL_FILE_FMT, g_pHpkCtx->tmpDirSysPath,
             ( i16 ) cellKey.x, ( i16 ) cellKey.y, ( i16 ) cellKey.z, ( i16 ) cellKey.w } };
        defer { ht_os_close_file( cellFileBuff.hFile ); };

        hpk_raw_cell_file_desc rawCellFileHdr = {};
        cellFileBuff.AppendBytesBlocking( std::array<u8, sizeof( rawCellFileHdr )>{} );


        std::span hpkSurfChunks = ArenaNewArray<hpk_surf_chunk>( outArena, std::size( cellSurfaces ) );
        for( auto[ surfNode, surfChunk ] : std::views::zip( cellSurfaces, hpkSurfChunks ) )
        {
            scoped_arena<virtual_arena> memScopesSurf[] = { outArena, tmpArena, meshoptArena };

            auto    surfMltHdrs= std::span{ cellMltHdrs }.subspan( surfNode.firstMlt, surfNode.mltCount );

            // NOTE: we'll rerun clusterization on the assembled surfaces current mlts don't cross mesh boundaries
            // the reason we do this is bc we have to move less data tho
            u64     maxVtxElemCount = surfNode.mltCount * MAX_VTX_PER_MLT;
            u64     maxIdxElemCount = surfNode.mltCount * MAX_TRIS_PER_MLT * 3;
            auto    surfPos         = borrowed_array{ ArenaNewArray<pkd_fp32x3>( outArena, maxVtxElemCount ) };
            auto    surfAttr        = borrowed_array{ ArenaNewArray<pkd_fp32x3>( outArena, maxVtxElemCount ) };
            auto    surfIdx         = borrowed_array{ ArenaNewArray<u32>( outArena, maxIdxElemCount ) };
            // NOTE: bring the meshlets to surf space
            for( const auto& mltHdr : surfMltHdrs )
            {
                auto[ vtxIds, mltTris
                    ] = MeshoptDecodeMeshlet( cellMltPool, mltHdr );

                u32 vtxIDOffset = ( u32 ) std::size( surfPos );

                surfPos.append_range( ht::permuted_view( cellPosBuff, vtxIds ) );
                surfAttr.append_range( ht::permuted_view( cellAttrBuff, vtxIds ) );
                surfIdx.append_range( mltTris | std::views::transform( [ vtxIDOffset ]( auto idx ) -> u32
                {
                    return idx + vtxIDOffset;
                } ) );
            }
            // NOTE: need to re index stuff
            MeshoptReindexMesh( surfPos, surfAttr, surfIdx, tmpArena );

            float3 surfCenter = ( surfNode.aabbMax + surfNode.aabbMin ) * 0.5f;
            for( auto& vtx : surfPos ) { vtx = ( float3 ) vtx - surfCenter; }

            // NOTE: compress bc we don't have enough disk space
            u64 vtxCap  = meshopt_encodeVertexBufferBound( std::size( surfPos ), sizeof( surfPos[ 0 ] ) );
            u64 attrCap = meshopt_encodeVertexBufferBound( std::size( surfAttr ), sizeof( surfAttr[ 0 ] ) );
            u64 idxCap  = meshopt_encodeIndexBufferBound( std::size( surfIdx ), std::size( surfPos ) );

            std::span encBuff = ArenaNewArray<u8>( tmpArena, std::max( { vtxCap, attrCap, idxCap } ) );

            u64 encBuffSize = std::size( encBuff );

            u64 encPosSz = meshopt_encodeVertexBufferLevel( &encBuff[ 0 ], encBuffSize, &surfPos[ 0 ],
                std::size( surfPos ), sizeof( surfPos[ 0 ] ), 3 );
            u64 payloadFistByte = cellFileBuff.AppendBytesBlocking( encBuff.subspan( 0, encPosSz ) );

            u64 encNormSz = meshopt_encodeVertexBufferLevel( &encBuff[ 0 ], encBuffSize, &surfAttr[ 0 ],
                std::size( surfAttr ), sizeof( surfAttr[ 0 ] ), 3 );
            cellFileBuff.AppendBytesBlocking( encBuff.subspan( 0, encNormSz ) );

            u64 encIdxSz = meshopt_encodeIndexBuffer( &encBuff[ 0 ], encBuffSize, &surfIdx[ 0 ], std::size( surfIdx ) );
            cellFileBuff.AppendBytesBlocking( encBuff.subspan( 0, encIdxSz ) );

            surfChunk = {
                .xform          = trs_t{ .t = cellWorldCenter + surfCenter, .r = IDENTITY_TRS.r, .s = IDENTITY_TRS.s },
                .pldFirstByte   = payloadFistByte,
                .posNumElems    = std::size( surfPos ),
                .posPldSz       = encPosSz,
                .attrNumElems   = std::size( surfAttr ),
                .attrPldSz      = encNormSz,
                .idxNumElems    = std::size( surfIdx ),
                .idxPldSz       = encIdxSz
            };
        }

        rawCellFileHdr = {
            .surfFirstByte  = cellFileBuff.AppendBytesBlocking( AsBytes( hpkSurfChunks ) ),
            .surfBuffSz     = std::size( hpkSurfChunks ),
            .id             = cellKey
        };

        cellFileBuff.RewindTo( 0 );
        cellFileBuff.AppendBytesBlocking( { ( const u8* ) &rawCellFileHdr, sizeof( rawCellFileHdr ) } );

        //u64     meshBitInBkMask = 1ull << ( meshIdx & 63 );
        //u64     preAtomicOrVal  = SysAtomicOr64<sys_fence_t::REL>( &meshSeenBmp[ meshIdx >> 6 ],  meshBitInBkMask );
        //bool    processPrims    = !( preAtomicOrVal & meshBitInBkMask );
    }
}

// TODO: if we get meshlet weirdness we'd prolly need to protect some attrs during simplification
static void HpkSurfaceLODChainAndQuantizationParallelJob( std::span<const sys_path> cellFilePaths )
{
    virtual_arena& outArena     = g_ThreadArenas[ 0 ];
    virtual_arena& tmpArena     = g_ThreadArenas[ 1 ];
    virtual_arena& meshoptArena = g_ThreadArenas[ 2 ];

    defer {
        // NOTE: to save more mem
        for( auto& arena : g_ThreadArenas )
        {
            arena.RewindBy( arena.Mark() );
        }
    };

    for( ;; )
    {
        u64 currJobIdx = g_AtomicJobsCounter.fetch_add( 1, std::memory_order_relaxed );
        if( currJobIdx >= std::size( cellFilePaths ) ) break;

        scoped_arena<virtual_arena> memScopesJob[] = { outArena, tmpArena, meshoptArena };

        void* hCellFile = ht_os_create_file( ( const char* ) cellFilePaths[ currJobIdx ],
            file_permission_t::READ | file_permission_t::DELETABLE, file_create_t::OPEN_IF_EXISTS, file_access_t::SEQUENTIAL );
        std::span<const u8> rawCellFileBytes = HtOsCreateROFileMapping( hCellFile );
        defer {
            HtOSUnmapView( rawCellFileBytes );
            ht_delete_file_by_handle( hCellFile );
            ht_os_close_file( hCellFile );
        };

        hpk_raw_cell_file_desc cellFileHdr = *( ( hpk_raw_cell_file_desc* ) &rawCellFileBytes[ 0 ] );

        i16x4 cellID    = cellFileHdr.id;
        float cellScale = float( MIN_GRID_CELL_DIM_IN_METERS << cellID.w );

        // NOTE: this is surface `major` currently
        auto cellFileBuff = hpk_file_buffer{ sys_path{ "{}\\hpk_quant_LOD_cell_{}_{}_{}_{}.in",
            g_pHpkCtx->tmpDirSysPath, ( i16 ) cellID.x, ( i16 ) cellID.y, ( i16 ) cellID.z, ( i16 ) cellID.w } };
        defer { ht_os_close_file( cellFileBuff.hFile ); };

        std::span surfChunks = ArenaNewArray<hpk_surf_chunk>( outArena, cellFileHdr.surfBuffSz );
        std::memcpy( &surfChunks[ 0 ], &rawCellFileBytes[ 0 ] + cellFileHdr.surfFirstByte, BYTE_COUNT( surfChunks ) );

        for( const auto& surf : surfChunks )
        {
            scoped_arena<virtual_arena> memScopesSurf[] = { outArena, tmpArena, meshoptArena };

            auto        srcPosBuff  = std::span{ ArenaNewArray<pkd_fp32x3>( outArena, surf.posNumElems ) };
            auto        srcAttrBuff = std::span{ ArenaNewArray<pkd_fp32x3>( outArena, surf.attrNumElems ) };
            auto        srcIdxBuff  = std::span{ ArenaNewArray<u32>( outArena, surf.idxNumElems ) };

            const u8*   pPayload    = &rawCellFileBytes[ 0 ];

            MeshoptDecodeVtxStream( srcPosBuff, { ( pPayload += surf.pldFirstByte ), surf.posPldSz } );
            MeshoptDecodeVtxStream( srcAttrBuff, { ( pPayload += surf.posPldSz ), surf.attrPldSz } );
            MeshoptDecodeIdxStream( srcIdxBuff, { ( pPayload += surf.attrPldSz ), surf.idxPldSz } );

            auto[ surfMin, surfMax ] = ComputeAabb( srcPosBuff );

            float surfDiameter = ht::length( surfMax - surfMin );

            float parentLODError = 0.0f;
            for( u64 lodIdx = 0; lodIdx < MAX_LOD_LEVELS_COUNT; ++lodIdx )
            {
                scoped_arena<virtual_arena> memScopesLOD[] = { outArena, tmpArena, meshoptArena };

                std::span<hpk_meshlet> hpkMlts = MeshoptClusterizeAndSimplify( srcPosBuff, srcAttrBuff, srcIdxBuff,
                    meshlet_config{}, parentLODError, tmpArena, outArena );

                HT_ASSERT( std::size( hpkMlts ) < MAX_MESHLETS_PER_MESH );
                hpk_quantized_mlts quantLODMlts = HpkQuantizeMeshlets( hpkMlts, outArena );

                cellFileBuff.AppendBytesBlocking( AsBytes( quantLODMlts.meshlets ) );
                cellFileBuff.AppendBytesBlocking( AsBytes( quantLODMlts.payload ) );

                float viewErrAtLodMeters = LOD_CUTOFF_ANGLE_RATIO * cellScale * float( lodIdx + 1 );

                const bool stopLodChain = ( viewErrAtLodMeters >= surfDiameter )
                    || ( std::size( hpkMlts ) <= MIN_MLT_COUNT_FOR_LOD_STEP )
                    || ( ( MAX_LOD_LEVELS_COUNT - 1 ) == lodIdx );

                if( stopLodChain ) break;

                auto[ lodIdxBuff, lodErr ] = MeshoptSimplifyMeshSparse( srcPosBuff,
                    srcAttrBuff, srcIdxBuff, LOD_MESH_LEVEL_RATIO, tmpArena );

                // TODO: we might want to use a different simplification procedure
                if( ( float( std::size( lodIdxBuff ) ) / float( std::size( srcIdxBuff ) ) ) >= MAX_LOD_STEP_IDX_RATIO
                    || ( 0 == std::size( lodIdxBuff ) ) ) break;

                // NOTE: copy data to save mem
                std::ranges::copy( lodIdxBuff, &srcIdxBuff[ 0 ] );
                srcIdxBuff = srcIdxBuff.subspan( 0, std::size( lodIdxBuff ) );

                parentLODError += lodErr;
            }
        }
    }
}

i32 main( i32 argc, char** argv  )
{
    std::setvbuf( stdout, nullptr, _IONBF, 0 );

    auto cliArgs = std::vector<std::string_view>{ argv + 1, argv + argc };

	if( std::size( cliArgs ) < 2 ) HpkExitWithMsg( "Missing arguments\n" );

    std::string_view srcFile = cliArgs[ 0 ];
    if( !fs::exists( srcFile ) ) HpkExitWithMsg( "Scr file does not exist\n" );

    auto timeStart = std::chrono::steady_clock::now();

    void* hGlb = ht_os_create_file( &srcFile[ 0 ], file_permission_t::READ,
        file_create_t::OPEN_IF_EXISTS, file_access_t::CONCURRENT );
    std::span<const u8> rawGlbBytes = HtOsCreateROFileMapping( hGlb );
    defer { HtOSUnmapView( rawGlbBytes ); ht_os_close_file( hGlb ); };

    std::println( stdout, "Starting HpkGltfParseFromBytes" );

    hpk_gltf_data gltfData = HpkGltfParseFromBytes( rawGlbBytes, g_ThreadArenas[ 0 ] );

    HT_ASSERT( 1 == std::size( gltfData.scenes ) );

    std::vector<decltype( HpkGltfParseUniqueId( {} ) )> subsceneTrees = {};

    for( const auto[ uidKeyStr, rootNodeIdx ]
        : gltfData.uniqueIds | std::views::transform( HpkGltfParseUniqueId ) )
    {
        if( std::ranges::contains( gltfData.scenes[ gltfData.scene ].nodes, rootNodeIdx ) )
        {
            subsceneTrees.emplace_back( uidKeyStr, rootNodeIdx );
        }
    }

    std::span meshSeenBitset = ArenaNewArray<atomic_u64>( g_ThreadArenas[ 0 ],
        ( std::size( gltfData.meshes ) + 63 ) / 64 );
    std::ranges::fill( meshSeenBitset, 0 );

    g_pHpkCtx = new hpk_ctx{
        .gltfData           = MOV( gltfData ),
        .atomicMeshSeenBmp  = meshSeenBitset,
        .tmpDirSysPath      = sys_path{ "{}\\tmpDir", SysPathParentDir( srcFile ) }
    };

    std::filesystem::create_directories( ( const char* ) g_pHpkCtx->tmpDirSysPath );

    // NOTE: this is global but our hook call thread local data, so safe
    meshopt_setAllocator(
        []( size_t szInBytes ) -> void* { return g_ThreadArenas[ 2 ].Alloc( szInBytes, 16 ); },
        []( void* ) {}
    );



    std::println( stdout, "Starting HpkBinNodesParallelJob" );
    if( false )
    {
        // NOTE: DON'T forget to reset the counter
        g_AtomicJobsCounter = 0;

        std::vector<std::jthread> workers = {};
        for( u64 _ : std::views::iota( 0u, g_ThreadCount ) )
        {
            workers.emplace_back( HpkBinNodesParallelJob<decltype( subsceneTrees )>,
                std::cref( subsceneTrees ) );
        }
    }

    // NOTE: partition works in place
    auto validCells = std::span{ std::ranges::partition( g_pHpkCtx->concurrentCellMap.slots,
        []( u64 k ){ return ~0ull == k; }, &hpk_cell_slot::cellKey ) };

    std::println( stdout, "Starting HpkProcessCellsStaticParallelJob" );
    if( false )
    {
        auto itt_cellMergeAndSplit_section = itt_section{};

        // NOTE: DON'T forget to reset the counter
        g_AtomicJobsCounter = 0;

        std::vector<std::jthread> workers = {};
        for( u64 _ : std::views::iota( 0u, g_ThreadCount ) )
        {
            workers.emplace_back( HpkCreateCellsStaticSurfacesParallelJob, validCells );
        }
    }

    constexpr auto rawCellFileFormat = SysPathFileName( HPK_RAW_CELL_FILE_FMT );
    constexpr auto rawCellFilePrefix = rawCellFileFormat.substr( 0, rawCellFileFormat.find( '{' ) );

    auto rawCellFilePaths = std::vector<sys_path>{};
    for( const auto& file : fs::directory_iterator{ ( const char* ) g_pHpkCtx->tmpDirSysPath } )
    {
        auto path = sys_path{ file.path().string().c_str() };
        if( SysPathFileName( path ).starts_with( rawCellFilePrefix ) )
        {
            rawCellFilePaths.push_back( path );
        }
    }

    std::println( stdout, "Starting HpkSurfaceLODChainAndQuantizationParallelJob" );
    //if( false )
    {
        // NOTE: DON'T forget to reset the counter
        g_AtomicJobsCounter = 0;

        std::vector<std::jthread> workers = {};
        for( u64 _ : std::views::iota( 0u, g_ThreadCount ) )
        {
            workers.emplace_back( HpkSurfaceLODChainAndQuantizationParallelJob, std::span{ rawCellFilePaths } );
        }
    }
    /*
        std::println( stdout, "Writing .hkp file" );

        auto hpkFileOut = hpk_file_buffer{ cliArgs[ 1 ] }; // TODO: don't hardcode
        // NOTE: reserve header
        hpkFileOut.AppendBytesBlocking( std::array<u8, sizeof( hpk_file_header )>{} );

        for( u64 lodIdx = 0; lodIdx < MAX_LOD_LEVELS_COUNT; ++lodIdx )
        {
            for( auto[ batchIdx, batch ] : hpkMeshes | std::views::enumerate )
            {
                auto partPath = sys_path{ "{}\\__blob_{}_lod_{}.hpk", tmpDir, batchIdx, lodIdx };
                if( !fs::exists( ( const char* ) partPath ) ) continue;

                void* hPartFile = ht_os_create_file( ( const char* ) partPath, file_permission_t::READ,
                    file_create_t::OPEN_IF_EXISTS, file_access_t::SEQUENTIAL );
                std::span<const u8> partMMapped = HtOsCreateROFileMapping( hPartFile );
                // NOTE: technically we can leak the handles, but then we won't be able to delete the folder
                defer { HtOSUnmapView( partMMapped ); ht_os_close_file( hPartFile ); };

                u64 fileOffsetInBytes = hpkFileOut.AppendBytesBlocking( partMMapped );
                for( hpk_mesh_desc& mesh : batch )
                {
                    hpk_lod_desc& lod = mesh.lods[ lodIdx ];
                    if( 0 == lod.mltCount ) continue; // NOTE: bc once we hit "0" lod we're done basically
                    lod.dataBeginInBytes += fileOffsetInBytes;
                }
            }
        }

        std::vector<hpk_mesh_desc>  meshDescVec = HpkFlattenAndRelease( MOV( hpkMeshes ) );
        std::vector<raw_node>       rawNodes    = HpkFlattenAndRelease( MOV( hpkNodes ) );

        HT_ASSERT( std::size( meshDescVec ) < u64( ~0u ) );



        // TODO: maybe rename to render_node ??
        // TODO: when we will add more stuff we'll need to keep a proxy/world_node{ renderNodeIdx; physicsNodeIdx, etc };
        auto renderNodes = std::vector<gpu_instance>( std::size( sortedNodes ) );
        for( auto[ n, raw ] : std::views::zip( renderNodes, sortedNodes ) )
        {
            auto it = meshHashToIdxMap.find( raw.meshHash );
            HT_ASSERT( std::cend( meshHashToIdxMap ) != it );
            n = { .toWorld = ( float4x3 ) raw.toWorld, .scale = raw.toWorld.s, .meshIdx = it->second };
        }

        // NOTE: DO NOT MOVE THE ORDER !!!!! otherwise the offset code breaks
        u64 meshDescOffset  = hpkFileOut.AppendBytesBlocking( AsBytes( meshDescVec ) );

        u64 nodesOffset     = hpkFileOut.AppendBytesBlocking( AsBytes( renderNodes ) );

        u64 secDescOffset   = hpkFileOut.AppendBytesBlocking( AsBytes( sectorsVec ) );

        hpk_file_header fileHeader = {
            .magic                      = std::bit_cast<u64>( HPK_MAGIC ),
            .fileFormatVersion          = HPK_FORMAT_VERSION,
            .contentVersion             = HPK_CONTENT_VERSION,

            .firstSectorsOffsetInBytes  = secDescOffset,
            .sectorsCount               = std::size( sectorsVec ),

            .firstNodeOffsetInBytes     = nodesOffset,
            .nodeCount                  = std::size( renderNodes ),

            .firstMeshDescOffsetInBytes = meshDescOffset,
            .meshDescCount              = std::size( meshDescVec )
        };

        hpkFileOut.RewindTo( 0 );
        hpkFileOut.WriteBlocking( { ( const u8* ) &fileHeader, sizeof( fileHeader ) } );
        */

        std::chrono::duration<double, std::milli> elapsedMs = std::chrono::steady_clock::now() - timeStart;
        std::println( stdout, "Done in {:.2f} ms", elapsedMs.count() );

        return 0;
}

