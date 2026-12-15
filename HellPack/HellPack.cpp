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
#include "hpk_quantization.h"
#include "hp_bcn_compression.h"
#include "gltf_loader.h"
#include "hp_types_internal.h"

#include "hpk_compression.h"

#include "hpk_algorithms.h"

#include <ittnotify.h>

struct itt_section
{
    itt_section(){ __itt_resume(); }
    ~itt_section(){ __itt_pause(); }

    NO_MOVE();
    NO_COPY();
};


static const u64 g_ThreadCount = 6;

thread_local static std::array g_ThreadArenas = {
    virtual_arena{ 2 * GB },
    virtual_arena{ 2 * GB },
    virtual_arena{ 2 * GB },
};

thread_local static ZSTD_CCtx* g_pThreadZstdCtx = nullptr;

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
    alignas( HT_CACHE_LINE_SZ )
    atomic_u64              atomicJobsCounter   = 0;
};

static hpk_ctx* g_pHpkCtx = nullptr;

constexpr bool validatePosEncoding      = true;
constexpr bool validateNormalEncoding   = true;

// NOTE: these are contiguous
struct hpk_quant_mlts
{
    std::span<gpu_pkd_mlt>  meshlets;
    std::span<u8>			payload;
};

static hpk_quant_mlts HpkQuantizeMeshletsPerSurface( std::span<const hpk_meshlet> meshlets, virtual_arena& arena )
{
    constexpr u64 vtxPosBound   = MAX_VTX_PER_MLT * QUANT_POS_BIT_DEPTH_BOUND;
    constexpr u64 vtxAttrBound  = MAX_VTX_PER_MLT;
    constexpr u64 idxBuffBound  = MLT_MAX_INDEX * LODS_PER_MESHLET;
    constexpr u64 payloadBound  = vtxPosBound + vtxAttrBound + idxBuffBound;

    auto gpuMlts = borrowed_array{ ArenaNewArray<gpu_pkd_mlt>( arena, std::size( meshlets ) ) };
    auto gpuPld = borrowed_array{ ArenaNewArray<u8>( arena, payloadBound * std::size( meshlets ) ) };

	for( const hpk_meshlet& m : meshlets )
	{
	    HT_ASSERT( std::size( m.pos ) == std::size( m.norm ) );

		auto[ aabbMin, aabbMax ] = ComputeAabb( m.pos );
        // NOTE: skip meshlets that collapse to a point
	    if( ht::all( float3{} == ( aabbMax - aabbMin ) ) ) continue;

		hpk_quantized_grid mltEncodingGrid = HpkMakeQuantizedGrid( aabbMin, aabbMax, MLT_MAX_BIT_DEPTH );

	    // header
	    HT_ASSERT( IsAlignedToPot( std::size( gpuPld ), sizeof( u32 ) ) );
	    gpu_mlt rawGpuMlt = {
	        .aabbMin                = ( pkd_fp32x3 ) mltEncodingGrid.quantAabbMin,
	        .aabbMax                = ( pkd_fp32x3 ) mltEncodingGrid.quantAabbMax,
	        .offsetInPayload_4MB    = ( u32 ) std::size( gpuPld ),
	        .vtxCount               = ( u32 ) std::size( m.pos ),
	        .triCount               = ( u32 ) std::size( m.indices ),
	        .lodTriCount            = ( u32 ) std::size( m.idxLod ),
	        .gridResInBits          = mltEncodingGrid.gridResInBits,
	        .bitDepth               = pkd_u32x3{
	                                    mltEncodingGrid.bitDepthPerAxis.x,
	                                    mltEncodingGrid.bitDepthPerAxis.y,
	                                    mltEncodingGrid.bitDepthPerAxis.z
	                                },
	        .lodError               = m.lodError
	    };

	    gpuMlts.push_back( HtPackGpuMeshlet( rawGpuMlt ) );

	    // payload
	    u64 posBitstreamBackingMem[ vtxPosBound ] = {};
	    auto posBuff = bit_stream{{ posBitstreamBackingMem }};

		for( pkd_fp32x3 p : m.pos )
		{
			u32x3 enc = HpkEncodeMltVertexPosition( mltEncodingGrid, p );

			posBuff.AppendBits( enc.x, mltEncodingGrid.bitDepthPerAxis.x );
			posBuff.AppendBits( enc.y, mltEncodingGrid.bitDepthPerAxis.y );
			posBuff.AppendBits( enc.z, mltEncodingGrid.bitDepthPerAxis.z );

			//if constexpr( validatePosEncoding ) HT_ASSERT( HpkDecodeVerifyQuantized( p, enc, mltEncodingGrid ) );
		}

	    inline_array<oct16x2, vtxAttrBound> vtxNormals = {};
	    for( pkd_fp32x3 n : m.norm )
	    {
	        float2  octN        = EncodeOctaNormal( n );
	        oct16x2 encNormal   = SnormBits<16>( octN.x ) | ( SnormBits<16>( octN.y ) << 16 );

	        vtxNormals.push_back( encNormal );

	        //if constexpr( validateNormalEncoding ) HT_ASSERT( HpkDecodeVerifyQuantized( p, enc, mltEncodingGrid ) );
	    }

	    u64 idxBitstreamBackingMem[ idxBuffBound ] = {};
	    auto idxBuff = bit_stream{{ idxBitstreamBackingMem }};

	    u32 idxBitDepth = ( u32 ) std::bit_width( std::size( m.pos ) - 1 );
	    for( u8 idx : m.indices )
	    {
	        idxBuff.AppendBits( idx, idxBitDepth );
	    }
	    for( u8 idx : ( FLT_MAX != m.lodError ) ? std::span{ m.idxLod } : std::span<const u8>{} )
	    {
	        idxBuff.AppendBits( idx, idxBitDepth );
	    }

	    HT_ASSERT( std::ranges::size( posBuff ) && std::size( vtxNormals ) && std::ranges::size( idxBuff ) );
	    // NOTE: since we put them in the same buffer we want to make sure these are aligned too !!
	    HT_ASSERT( IsAlignedToPot( std::size( gpuPld ), sizeof( u32 ) ) );

	    gpuPld.append_range( AsBytes( posBuff ) );
	    // NOTE: on the gpu we need to read the indices and vertices aligned !
	    HT_ASSERT( IsAlignedToPot( std::size( gpuPld ), sizeof( u32 ) ) );

	    gpuPld.append_range( AsBytes( vtxNormals ) );
	    gpuPld.append_range( AsBytes( idxBuff ) );

	    gpuPld.resize( FwdAlignPot( std::size( gpuPld ), sizeof( u32 ) ), 0 );
	}

    HT_ASSERT( std::size( gpuMlts ) );

    return { .meshlets = gpuMlts, .payload = gpuPld };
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

static void HpkBinNodesParallelJob( const CONTIGUOUS_RANGE_T auto& subtrees )
{
    auto localNodesBuff = virtual_array<raw_node>{{ 1 * GB }};

    defer {
        ht_os_virtual_release( localNodesBuff.arena.mem );
    };

    for( ;; )
    {
        u64 currJobIdx = SysAtomicAdd64<sys_fence_t::NONE>( &g_pHpkCtx->atomicJobsCounter, 1 );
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

struct hpk_sortable_mlt
{
    float3          aabbMin = {};
    float3          aabbMax = {};
    hpk_mlt_header  mltHdr  = {};
};

struct hpk_surf_node
{
    trs_t                           xform       = {};
    std::span<const hpk_mlt_header> mltSpan     = {};
    float3                          aabbMin     = {};
    float3                          aabbMax     = {};
};

auto HpkAssembleSurfFromMlts(
    std::span<const hpk_mlt_header> mltSpan,
    std::span<const pkd_fp32x3>     cellPosBuff,
    std::span<const pkd_fp32x3>     cellAttrBuff,
    std::span<const u8>             cellMltPool,
    virtual_arena&                  arena
){
    // NOTE: we'll rerun clusterization on the assembled surfaces current mlts don't cross mesh boundaries
    // the reason we do this is bc we have to move less data tho
    u64     maxVtxElemCount = std::size( mltSpan ) * MAX_VTX_PER_MLT;
    u64     maxIdxElemCount = std::size( mltSpan ) * MAX_TRIS_PER_MLT * 3;
    auto    surfPosBuff     = borrowed_array{ ArenaNewArray<pkd_fp32x3>( arena, maxVtxElemCount ) };
    auto    surfAttrBuff    = borrowed_array{ ArenaNewArray<pkd_fp32x3>( arena, maxVtxElemCount ) };
    auto    surfIdxBuff     = borrowed_array{ ArenaNewArray<u32>( arena, maxIdxElemCount ) };
    // NOTE: bring the meshlets to surf space
    for( const auto& mltHdr : mltSpan )
    {
        auto[ vtxIds, mltTris
            ] = MeshoptDecodeMeshlet( cellMltPool, mltHdr );

        u32 vtxIDOffset = ( u32 ) std::size( surfPosBuff );

        surfPosBuff.append_range( ht::permuted_view( cellPosBuff, vtxIds ) );
        surfAttrBuff.append_range( ht::permuted_view( cellAttrBuff, vtxIds ) );
        surfIdxBuff.append_range( mltTris | std::views::transform( [ vtxIDOffset ]( auto idx ) -> u32
        {
            return idx + vtxIDOffset;
        } ) );
    }
    // NOTE: need to re index stuff
    MeshoptReindexMesh( surfPosBuff, surfAttrBuff, surfIdxBuff, arena );

    return std::tuple{ surfPosBuff, surfAttrBuff, surfIdxBuff };
}

struct hpk_surf_chunk // NOTE: payload is laid as [ pos ][ attrs ][ idx ]
{
    trs_t   xform                   = {};
    float3  aabbMin                 = {};
    float3  aabbMax                 = {};

    u64     pldFirstByte    : 32    = 0;
    u64     posNumElems     : 32    = 0;
    u64     posPldSz        : 32    = 0;
    u64     attrNumElems    : 32    = 0;
    u64     attrPldSz       : 32    = 0;
    u64     idxNumElems     : 32    = 0;
    u64     idxPldSz        : 32    = 0;
};

auto HpkSurfChunkDecodePayload( const hpk_surf_chunk& self, const u8* pPayload, virtual_arena& arena )
{
    auto srcPosBuff     = std::span{ ArenaNewArray<pkd_fp32x3>( arena, self.posNumElems ) };
    auto srcAttrBuff    = std::span{ ArenaNewArray<pkd_fp32x3>( arena, self.attrNumElems ) };
    auto srcIdxBuff     = std::span{ ArenaNewArray<u32>( arena, self.idxNumElems ) };

    MeshoptDecodeVtxStream( srcPosBuff, { ( pPayload += self.pldFirstByte ), self.posPldSz } );
    MeshoptDecodeVtxStream( srcAttrBuff, { ( pPayload += self.posPldSz ), self.attrPldSz } );
    MeshoptDecodeIdxStream( srcIdxBuff, { ( pPayload += self.attrPldSz ), self.idxPldSz } );

    return std::tuple{ srcPosBuff, srcAttrBuff, srcIdxBuff };
}

hpk_surf_chunk HpkMakeSurfChunk(
    std::span<const pkd_fp32x3> surfPosBuff,
    std::span<const pkd_fp32x3> surfAttrBuff,
    std::span<const u32>        surfIdxBuff,
    const trs_t&                xform,
    virtual_array<u8>&          cellStorage
) {
    // NOTE: compress bc we don't have enough disk space
    u64 vtxCap  = MeshoptVtxStreamEncodingSizeBound( surfPosBuff );
    u64 attrCap = MeshoptVtxStreamEncodingSizeBound( surfAttrBuff );
    u64 idxCap  = meshopt_encodeIndexBufferBound( std::size( surfIdxBuff ), std::size( surfPosBuff ) );
    u64 maxSz   = vtxCap + attrCap + idxCap;

    std::span<u8> encBuff   = cellStorage.append_range( std::views::repeat( ( u8 ) 0, ( i64 ) maxSz ) );

    std::span<u8> encPos    = MeshoptEncodeVtxStream( surfPosBuff, encBuff );
    std::span<u8> encNorm   = MeshoptEncodeVtxStream( surfAttrBuff,
        std::span( std::end( encPos ), std::end( encBuff ) ) );
    std::span<u8> encIdx    = MeshoptEncodeIdxStream( surfIdxBuff,
        std::span( std::end( encNorm ), std::end( encBuff ) ) );

    cellStorage.shrink_by( maxSz - std::size( encPos ) - std::size( encNorm ) - std::size( encIdx ) );

    return {
        .xform          = xform,
        .pldFirstByte   = u64( &encBuff[ 0 ] - &cellStorage[ 0 ] ),
        .posNumElems    = std::size( surfPosBuff ),
        .posPldSz       = std::size( encPos ),
        .attrNumElems   = std::size( surfAttrBuff ),
        .attrPldSz      = std::size( encNorm ),
        .idxNumElems    = std::size( surfIdxBuff ),
        .idxPldSz       = std::size( encIdx )
    };
}

struct hpk_raw_cell_file_desc
{
    i16x4   id              = 0;
    u32     surfFirstByte   = 0;
    u32     surfBuffSz      = 0;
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

    auto cellStorage    = virtual_array<u8>{{ 512 * MB }};
    auto cellCompressed = virtual_array<u8>{{ 512 * MB }};

    // TODO: init somewhere else
    g_pThreadZstdCtx = HpkMakeZSTDStaticContext( meshoptArena );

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
        ht_os_virtual_release( cellStorage.arena.mem );
        ht_os_virtual_release( cellCompressed.arena.mem );
    };

    for( ;; )
    {
        u64 currJobIdx = SysAtomicAdd64<sys_fence_t::NONE>( &g_pHpkCtx->atomicJobsCounter, 1 );
        if( currJobIdx >= std::size( cellsSlots ) ) break;

        cellPosBuff.clear();
        cellAttrBuff.clear();
        cellMltHdrs.clear();
        cellMltPool.clear();
        cellStorage.clear();
        cellCompressed.clear();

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

        // NOTE: sort the mlts wrt to a Space Filling Curve; this variable here is just symbolic
        std::span<hpk_mlt_header> spatiallySortedMlts = {};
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
            std::span mortonSortedMlts = HpkHilbertSortPrimsByAABBCenter( mltsToSort, cellScale, tmpArena, outArena );
            std::ranges::copy( mortonSortedMlts | std::views::transform( &hpk_sortable_mlt::mltHdr ), &cellMltHdrs[ 0 ] );

            spatiallySortedMlts = cellMltHdrs;
        }

        std::span<u64> cellPartitions = {};
        {
            scoped_arena<virtual_arena> memScopesMerge[] = { outArena, tmpArena };

            std::span<u32> dynaCost = ArenaNewArray<u32>( tmpArena, std::size( spatiallySortedMlts ) );
            // NOTE: apply cost func
            for( auto[ mlt, cost ] : std::views::zip( spatiallySortedMlts, dynaCost ) )
            {
                cost = ( u32 ) mlt.triCount;
            }
            constexpr u64 TARGET_TRIS   = 16 << 10;
            constexpr u64 MAX_TRIS      = 20 << 10;

            cellPartitions = HpkPartitionSortedPrims( dynaCost, TARGET_TRIS, MAX_TRIS, g_ThreadArenas[ 2 ] );
        }

        hpk_quantized_grid cellQuantGrid = HpkMakeQuantizedGrid( cellWorldCenter - ( 0.5f * cellScale ),
            cellWorldCenter + ( 0.5f * cellScale ), MLT_MAX_BIT_DEPTH );

        std::span hpkSurfChunks = ArenaNewArray<hpk_surf_chunk>( outArena, std::size( cellPartitions ) - 1 );
        for( auto[ firstMlt, surfChunk ] : std::views::zip( cellPartitions, hpkSurfChunks ) )
        {
            scoped_arena<virtual_arena> memScopesSurf[] = { outArena, tmpArena, meshoptArena };

            auto surfMltSpan = std::span{ spatiallySortedMlts }.subspan( firstMlt, ( &firstMlt )[ 1 ] - firstMlt );

            auto[ surfPos, surfAttr, surfIdx
                ] = HpkAssembleSurfFromMlts( surfMltSpan, cellPosBuff, cellAttrBuff, cellMltPool, outArena );

            // NOTE: quantizing removes lower bits entropy and should help compressors do a better job
            float cellQuantGridInvStep = 1.0f / ( float ) cellQuantGrid.gridStep;
            for( auto& vtx : surfPos )
            {
                vtx = ht::round( ( float3 ) vtx * ( float ) cellQuantGrid.gridStep ) * cellQuantGridInvStep;
            }
            for( auto& n : surfAttr )
            {
                n = ht::round( ( float3 ) n * 65536.0f ) * ( 1.0f / 65536.0f );
            }

            auto xform = trs_t{ .t = cellWorldCenter, .r = IDENTITY_TRS.r, .s = IDENTITY_TRS.s };
            surfChunk = HpkMakeSurfChunk( surfPos, surfAttr, surfIdx, xform, cellStorage );
        }
        // NOTE: need to save some mem here
        cellPosBuff.clear();
        cellAttrBuff.clear();
        cellMltHdrs.clear();
        cellMltPool.clear();

        std::span<u8> compressedOut = HpkZSTDCompressInMem( g_pThreadZstdCtx, cellStorage, cellCompressed );

        auto cellFileBuff = hpk_file_buffer{ sys_path{ HPK_RAW_CELL_FILE_FMT, g_pHpkCtx->tmpDirSysPath,
             ( i16 ) cellKey.x, ( i16 ) cellKey.y, ( i16 ) cellKey.z, ( i16 ) cellKey.w } };
        defer { ht_os_close_file( cellFileBuff.hFile ); };

        // NOTE: the ORDER MUST NOT CHANGE
        cellFileBuff.AppendBytesBlocking( std::array<u8, sizeof( hpk_raw_cell_file_desc )>{} );
        u64 surfFirstByte = cellFileBuff.AppendBytesBlocking( AsBytes( hpkSurfChunks ) );
        cellFileBuff.AppendBytesBlocking( compressedOut );

        hpk_raw_cell_file_desc rawCellFileHdr = {
            .id             = cellKey,
            .surfFirstByte  = ( u32 ) surfFirstByte,
            .surfBuffSz     = ( u32 ) std::size( hpkSurfChunks )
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

    auto cellStorage    = virtual_array<u8>{{ 512 * MB }};

    defer {
        // NOTE: to save more mem
        for( auto& arena : g_ThreadArenas )
        {
            arena.RewindBy( arena.Mark() );
        }

        ht_os_virtual_release( cellStorage.arena.mem );
    };

    for( ;; )
    {
        u64 currJobIdx = SysAtomicAdd64<sys_fence_t::NONE>( &g_pHpkCtx->atomicJobsCounter, 1 );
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

        cellStorage.clear();

        hpk_raw_cell_file_desc cellFileHdr = *( ( hpk_raw_cell_file_desc* ) &rawCellFileBytes[ 0 ] );

        std::span surfChunks    = ArenaNewArray<hpk_surf_chunk>( outArena, cellFileHdr.surfBuffSz );
        std::memcpy( &surfChunks[ 0 ], &rawCellFileBytes[ 0 ] + cellFileHdr.surfFirstByte, BYTE_COUNT( surfChunks ) );

        std::span zstdData      = rawCellFileBytes.subspan( cellFileHdr.surfFirstByte + BYTE_COUNT( surfChunks ) );
        std::span rawCellData   = HpkZSTDDecompressInMem( zstdData, cellStorage );

        i16x4 cellID    = cellFileHdr.id;
        float cellScale = float( MIN_GRID_CELL_DIM_IN_METERS << cellID.w );

        // NOTE: this is surface `major` currently
        auto cellFileBuff = hpk_file_buffer{ sys_path{ "{}\\hpk_quant_LOD_cell_{}_{}_{}_{}.in",
            g_pHpkCtx->tmpDirSysPath, ( i16 ) cellID.x, ( i16 ) cellID.y, ( i16 ) cellID.z, ( i16 ) cellID.w } };
        defer { ht_os_close_file( cellFileBuff.hFile ); };

        for( const hpk_surf_chunk& surf : surfChunks )
        {
            scoped_arena<virtual_arena> memScopesSurf[] = { outArena, tmpArena, meshoptArena };

            auto[ srcPosBuff, srcAttrBuff, srcIdxBuff
                ] = HpkSurfChunkDecodePayload( surf, &rawCellData[ 0 ], outArena );

            auto[ surfMin, surfMax ] = ComputeAabb( srcPosBuff );

            float surfDiameter = ht::length( surfMax - surfMin );

            float parentLODError = 0.0f;
            for( u64 lodIdx = 0; lodIdx < MAX_LOD_LEVELS_COUNT; ++lodIdx )
            {
                scoped_arena<virtual_arena> memScopesLOD[] = { outArena, tmpArena, meshoptArena };

                std::span<hpk_meshlet> hpkMlts = MeshoptClusterizeAndSimplify( srcPosBuff, srcAttrBuff, srcIdxBuff,
                    meshlet_config{}, parentLODError, tmpArena, outArena );

                HT_ASSERT( std::size( hpkMlts ) < MAX_MESHLETS_PER_MESH );
                hpk_quant_mlts quantLODMlts = HpkQuantizeMeshletsPerSurface( hpkMlts, outArena );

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
        // TODO: add the backdrop back lol
        if( std::string_view{ uidKeyStr }.ends_with( "~map_vista" ) ) continue;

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


    //if( false )
    {
        std::println( stdout, "Starting HpkBinNodesParallelJob" );

        // NOTE: DON'T forget to reset the counter
        g_pHpkCtx->atomicJobsCounter = 0;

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

    //if( false )
    {
        std::println( stdout, "Starting HpkProcessCellsStaticParallelJob" );

        auto itt_cellMergeAndSplit_section = itt_section{};

        // NOTE: DON'T forget to reset the counter
        g_pHpkCtx->atomicJobsCounter = 0;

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

    //if( false )
    {
        std::println( stdout, "Starting HpkSurfaceLODChainAndQuantizationParallelJob" );

        // NOTE: DON'T forget to reset the counter
        g_pHpkCtx->atomicJobsCounter = 0;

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

