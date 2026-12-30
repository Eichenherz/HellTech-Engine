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

#include <ht_compression.h>

#include "hpk_algorithms.h"

#include <ittnotify.h>

struct itt_section
{
    itt_section(){ __itt_resume(); }
    ~itt_section(){ __itt_pause(); }

    NO_MOVE();
    NO_COPY();
};

struct hpk_timed_stage
{
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();

    hpk_timed_stage( std::string_view name ) { std::print( stdout, "Running Stage {}: ", name ); }
    ~hpk_timed_stage()
    {
        std::chrono::duration<double, std::milli> elapsedMs = std::chrono::steady_clock::now() - start;
        std::println( stdout, "Done in {:.2f} ms", elapsedMs.count() );
    }

    NO_MOVE();
    NO_COPY();
};


static const u64 g_ThreadCount = 6;

thread_local static std::array g_ThreadArenas = {
    virtual_arena{ 3 * GB },
    virtual_arena{ 3 * GB },
    virtual_arena{ 3 * GB },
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
    // NOTE: this is not a disk exclusive op unfortunately
    u64 AppendFileBytesBlocking( const sys_path& filePath )
    {
        void* hFile = ht_os_create_file( ( const char* ) filePath, file_permission_t::READ,
            file_create_t::OPEN_IF_EXISTS, file_access_t::SEQUENTIAL );

        std::span<const u8> rawFileBytes = HtOsCreateROFileMapping( hFile );

        defer { HtOSUnmapView( rawFileBytes ); ht_os_close_file( hFile ); };

        return AppendBytesBlocking( rawFileBytes );
    }

    void RewindTo( u64 newCursorPosInBytes ) { cursor = newCursorPosInBytes; }
};


struct hpk_ctx
{
    hpk_gltf_data                           gltfData                = {};
    hpk_concurrent_slot_map<raw_node>       sharedCellRawNodeMap    = {};
    std::span<atomic_u64>                   atomicMeshSeenBmp       = {};
    sys_path                                tmpDirSysPath           = {};
    hpk_concurrent_slot_map<hpk_surf_node>  sharedCellSurfNodeMap   = {};
    alignas( HT_CACHE_LINE_SZ )
    atomic_u64                              atomicJobsCounter       = 0;
};

static hpk_ctx* g_pHpkCtx = nullptr;

constexpr bool validatePosEncoding      = true;
constexpr bool validateNormalEncoding   = true;

// TODO: ideally i'd just call smth like __decl( no_asan ) on some func or smth
// but i'm not aware of any such behaviour
struct no_asan_arena
{
    virtual_arena&  arena;
    u8*             mem;

    no_asan_arena( virtual_arena& a ) : arena{ a }, mem{ a.mem } {}

    u64     Mark() const { return arena.Mark(); }
    u64     RewindBy( u64 bytes ) { return arena.RewindBy( bytes ); }
    void*   Alloc( u64 szInBytes, u64 alignment )
    {
        void* pMemAlloc = arena.Alloc( szInBytes, alignment );
        arena.offsetInBytes -= HT_ASAN_BORDER;
        return pMemAlloc;
    }
    u64     TryStretchAlloc( std::span<u8> alloc, u64 stretchInBytes )
    {
        return arena.TryStretchAlloc( alloc, stretchInBytes );
    }
};

static auto HpkPackAndQuantizeMeshletsPerSurface(
    std::span<const hpk_meshlet>    inMlts,
    u32                             parentGridResInBits,
    virtual_arena&                  arena
) {
    constexpr u64 vtxPosBound   = MAX_VTX_PER_MLT * QUANT_POS_BIT_DEPTH_BOUND;
    constexpr u64 vtxAttrBound  = MAX_VTX_PER_MLT;
    constexpr u64 idxBuffBound  = MLT_MAX_INDEX * LODS_PER_MESHLET;
    constexpr u64 payloadBound  = vtxPosBound + vtxAttrBound + idxBuffBound;

    static_assert( sizeof( u32 ) == alignof( gpu_pkd_mlt ) );

    HT_ASSERT( std::size( inMlts ) );

    auto contigArena = no_asan_arena{ arena };
    // NOTE: we don't need a borrowed_array here bc in : out is 1 : 1
    auto gpuMlts = std::span{ ArenaNewArray<gpu_pkd_mlt>( contigArena, std::size( inMlts ) ) };
    auto gpuPld = borrowed_array{ ArenaNewArray<u8>( contigArena, payloadBound * std::size( inMlts ) ) };

    u64 mltHeadersNumBytes  = BYTE_COUNT( gpuMlts );

	for( auto[ hpkMlt, gpuMlt ] : std::views::zip( inMlts, gpuMlts ) )
	{
	    HT_ASSERT( std::size( hpkMlt.pos ) == std::size( hpkMlt.norm ) );

		auto[ aabbMin, aabbMax ] = ComputeAabb( hpkMlt.pos );
        // NOTE: we should not get meshlets that collapse to a point at this stage
	    HT_ASSERT( ht::any( float3{} != ( aabbMax - aabbMin ) ) );

		hpk_quantized_grid mltEncodingGrid = HpkMakeQuantizedGrid( aabbMin, aabbMax, parentGridResInBits );

	    // header
	    HT_ASSERT( IsAlignedToPot( std::size( gpuPld ), sizeof( u32 ) ) );
	    gpu_mlt rawGpuMlt = {
	        .aabbMin            = ( pkd_fp32x3 ) mltEncodingGrid.quantAabbMin,
	        .aabbMax            = ( pkd_fp32x3 ) mltEncodingGrid.quantAabbMax,
	        .offsetInBlob_8MB   = ( u32 ) ( mltHeadersNumBytes + std::size( gpuPld ) ),
	        .vtxCount           = ( u32 ) std::size( hpkMlt.pos ),
	        .triCount           = ( u32 ) std::size( hpkMlt.indices ) / 3,
	        .gridResInBits      = mltEncodingGrid.gridResInBits,
	        .bitDepth           = ( pkd_u32x3 ) mltEncodingGrid.bitDepthPerAxis
	    };

	    gpuMlt = HtPackGpuMeshlet( rawGpuMlt );

	    // payload
	    u64 posBitstreamBackingMem[ vtxPosBound ] = {};
	    auto posBuff = bit_stream{{ posBitstreamBackingMem }};

		for( pkd_fp32x3 p : hpkMlt.pos )
		{
			u32x3 enc = HpkEncodeMltVertexPosition( mltEncodingGrid, p );

			posBuff.AppendBits( enc.x, mltEncodingGrid.bitDepthPerAxis.x );
			posBuff.AppendBits( enc.y, mltEncodingGrid.bitDepthPerAxis.y );
			posBuff.AppendBits( enc.z, mltEncodingGrid.bitDepthPerAxis.z );

			//if constexpr( validatePosEncoding ) HT_ASSERT( HpkDecodeVerifyQuantized( p, enc, mltEncodingGrid ) );
		}

	    inline_array<oct16x2, vtxAttrBound> vtxNormals = {};
	    for( pkd_fp32x3 n : hpkMlt.norm )
	    {
	        float2  octN        = EncodeOctaNormal( n );
	        oct16x2 encNormal   = SnormBits<16>( octN.x ) | ( SnormBits<16>( octN.y ) << 16 );

	        vtxNormals.push_back( encNormal );

	        //if constexpr( validateNormalEncoding ) HT_ASSERT( HpkDecodeVerifyQuantized( p, enc, mltEncodingGrid ) );
	    }

	    u64 idxBitstreamBackingMem[ idxBuffBound ] = {};
	    auto idxBuff = bit_stream{{ idxBitstreamBackingMem }};

	    u32 idxBitDepth = ( u32 ) std::bit_width( std::size( hpkMlt.pos ) - 1 );
	    for( u8 idx : hpkMlt.indices )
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

    auto outBlob = std::span{ ( u8* ) &gpuMlts[ 0 ], ht::end_ptr( gpuPld ) };
    HT_ASSERT( std::size( outBlob ) > 0 );

    return std::tuple{ outBlob, std::size( gpuMlts ) };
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
        float3  aabbCenter  = ( raw.aabbMax + raw.aabbMin ) * 0.5;
        float3  aabbExtent  = ( raw.aabbMax - raw.aabbMin ) * 0.5;
        float3  worldCenter = ht::vec_rot( aabbCenter * raw.toWorld.s, raw.toWorld.r ) + raw.toWorld.t;
        float   worldRadius = ht::length( aabbExtent * raw.toWorld.s );
        i16x4   hiCellID    = HpkBinToHierarchicalGridCell( worldCenter, worldRadius );
        u64     key         = std::bit_cast<u64>( hiCellID );

        concurrent_virtual_array<raw_node>& nodes = g_pHpkCtx->sharedCellRawNodeMap.GetOrClaimSlot( key );
        nodes.push_back( raw );
    }
}

struct hpk_delta_tri
{
    u64 base    : 26 = 0;
    u64 d1      : 19 = 0;
    u64 d2      : 19 = 0;
};

auto HpkAssembleSurfFromTris(
    std::span<const pkd_fp32x3>     cellPosBuff,
    std::span<const pkd_fp32x3>     cellAttrBuff,
    std::span<const hpk_delta_tri>  cellTriBuff,
    virtual_arena&                  arena
){
    u64     maxElemCount    = std::size( cellTriBuff ) * 3;
    auto    surfPosBuff     = borrowed_array{ ArenaNewArray<pkd_fp32x3>( arena, maxElemCount ) };
    auto    surfAttrBuff    = borrowed_array{ ArenaNewArray<pkd_fp32x3>( arena, maxElemCount ) };
    auto    surfIdxBuff     = borrowed_array{ ArenaNewArray<u32>( arena, maxElemCount ) };
    for( hpk_delta_tri tri : cellTriBuff )
    {
        u64 i0 = tri.base;
        u64 i1 = tri.base + tri.d1;
        u64 i2 = tri.base + tri.d2;

        u32 firstVtx = ( u32 ) std::size( surfPosBuff );
        surfIdxBuff.push_back( firstVtx );
        surfIdxBuff.push_back( firstVtx + 1 );
        surfIdxBuff.push_back( firstVtx + 2 );

        surfPosBuff.push_back( cellPosBuff[ i0 ] );
        surfPosBuff.push_back( cellPosBuff[ i1 ] );
        surfPosBuff.push_back( cellPosBuff[ i2 ] );

        surfAttrBuff.push_back( cellAttrBuff[ i0 ] );
        surfAttrBuff.push_back( cellAttrBuff[ i1 ] );
        surfAttrBuff.push_back( cellAttrBuff[ i2 ] );
    }
    // NOTE: need to re index stuff
    MeshoptReindexMesh( surfPosBuff, surfAttrBuff, surfIdxBuff, arena );

    return std::tuple{ surfPosBuff, surfAttrBuff, surfIdxBuff };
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
    std::span<u8> encNorm   = MeshoptEncodeVtxStream( surfAttrBuff, encBuff.subspan( std::size( encPos ) ) );
    std::span<u8> encIdx    = MeshoptEncodeIdxStream( surfIdxBuff,
        encBuff.subspan( std::size( encPos ) + std::size( encNorm ) ) );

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


constexpr char HPK_QUANT_LOD_CELL_FILE_FMT[] = "{}\\hpk_quant_LOD_cell_{}_{}_{}_{}.in";

constexpr u64 CELL_PARTITION_TARGET_TRIS   = 16 << 10;
constexpr u64 CELL_PARTITION_MAX_TRIS      = 20 << 10;

static void HpkSplitAndMergeCellStaticGeometryParallelJob( TRIVIAL_RANGE_T auto cellsSlots )
{
    virtual_arena&      outArena        = g_ThreadArenas[ 0 ];
    virtual_arena&      tmpArena        = g_ThreadArenas[ 1 ];
    virtual_arena&      meshoptArena    = g_ThreadArenas[ 2 ];

    //libdeflate_gdeflate_compressor* pGDeflateCtx = HpkMakeGDeflateContext( 8 );
    zxc_cctx *const     pThreadZxcCtx   = HtMakeZXCStaticContext( g_ThreadArenas[ 2 ], ZXC_LEVEL_DENSITY );

    // NOTE: keep as `pkd_fp32x3` bc of limited mem
    auto                cellPosBuff     = virtual_array<pkd_fp32x3>{{ 256 * MB }};
    auto                cellAttrBuff    = virtual_array<pkd_fp32x3>{{ 256 * MB }};
    auto                cellTriBuff     = virtual_array<hpk_delta_tri>{{ 512 * MB }};

    auto                cellSurfaces    = virtual_array<hpk_surf_chunk>{{ 128 * MB }};
    auto                cellStorage     = virtual_array<u8>{{ 512 * MB }};
    auto                cellCompressed  = virtual_array<u8>{{ 1 * GB }};

    defer {
        // NOTE: to save more mem
        for( auto& arena : g_ThreadArenas )
        {
            arena.RewindBy( arena.Mark() );
        }

        ht_os_virtual_release( cellPosBuff.arena.mem );
        ht_os_virtual_release( cellAttrBuff.arena.mem );
        ht_os_virtual_release( cellTriBuff.arena.mem );

        ht_os_virtual_release( cellSurfaces.arena.mem );
        ht_os_virtual_release( cellStorage.arena.mem );
        ht_os_virtual_release( cellCompressed.arena.mem );
    };

    for( ;; )
    {
        u64 currJobIdx = SysAtomicAdd64<sys_fence_t::NONE>( &g_pHpkCtx->atomicJobsCounter, 1 );
        if( currJobIdx >= std::size( cellsSlots ) ) break;

        cellPosBuff.clear();
        cellAttrBuff.clear();
        cellTriBuff.clear();

        cellSurfaces.clear();
        cellStorage.clear();
        cellCompressed.clear();

        scoped_arena<virtual_arena> memScopesJob[] = { outArena, tmpArena, meshoptArena };

        const auto& thisCell = cellsSlots[ currJobIdx ];

        u64     cellKey     = std::bit_cast<u64>( thisCell.key );
        // NOTE: we wanna do this first so we get a better quant gird for the morton sort later
        i16x4   cellID      = std::bit_cast<i16x4>( cellKey );
        float   cellScale   = float( MIN_GRID_CELL_DIM_IN_METERS << cellID.w );
        float3  cellCenter  = ( ht::vec_cast<float3>( cellID.xyz ) + 0.5f ) * cellScale;


        for( const raw_node& raw : thisCell.elems )
        {
            scoped_arena<virtual_arena> memScopesSec[] = { outArena, tmpArena, meshoptArena };

            // TODO: make this explicit
            u32x2 meshPrinIdx = std::bit_cast<u32x2>( raw.meshKey );

            const hpk_gltf_mesh&        gltfMesh = g_pHpkCtx->gltfData.meshes[ meshPrinIdx.x ];
            const hpk_gltf_primitive&   gltfPrim = gltfMesh.primitives[ meshPrinIdx.y ];

            raw_mesh rawMesh = HpkProcessGltfPrim( g_pHpkCtx->gltfData, gltfMesh, gltfPrim, outArena );

            MeshoptNormalize( rawMesh.pos, rawMesh.norm, rawMesh.idx, tmpArena );
            MeshoptReindexMesh( rawMesh.pos, rawMesh.norm, rawMesh.idx, tmpArena );

            auto toCell = trs_t{ .t = raw.toWorld.t - cellCenter, .r = raw.toWorld.r, .s = raw.toWorld.s };

            u64 globalVtxIdOffset = std::size( cellPosBuff );
            std::span<pkd_fp32x3> currMeshPos = cellPosBuff.append_range( rawMesh.pos );

            for( pkd_fp32x3& pos : currMeshPos )
            {
                pos = pkd_fp32x3( toCell.t + ht::vec_rot( float3( pos ) * toCell.s, toCell.r ) );
            }

            std::span<pkd_fp32x3> currMeshNorm = cellAttrBuff.append_range( rawMesh.norm );
            HT_ASSERT( std::size( cellPosBuff ) == std::size( cellAttrBuff ) );
            for( pkd_fp32x3& norm : currMeshNorm )
            {
                norm = pkd_fp32x3( ht::normalize( ht::vec_rot( float3( norm ) / toCell.s, toCell.r ) ) );
            }

            cellTriBuff.reserve( std::size( cellTriBuff ) + std::size( rawMesh.idx ) / 3 );
            for( auto tri : std::span{ rawMesh.idx } | std::views::chunk( 3 ) )
            {
                std::ranges::rotate( tri, std::ranges::min_element( tri ) );

                u64 base    = globalVtxIdOffset + tri[ 0 ];
                u64 d1      = tri[ 1 ] - tri[ 0 ];
                u64 d2      = tri[ 2 ] - tri[ 0 ];

                HT_ASSERT( ( base < ( 1ull << 26 ) ) && ( d1 < ( 1ull << 19 ) ) && ( d2 < ( 1ull << 19 ) ) );

                cellTriBuff.push_back( { .base = base, .d1 = d1, .d2 = d2 } );
            }
        }
        // NOTE: bc we're tight on memory, we can safely release
        // the raw_nodes of this cell after "expanding" the geometry
        ht_os_virtual_release( thisCell.elems.mem );


        std::span<u64> cellPartitions = {};
        // NOTE: sort the chunks wrt to a Space Filling Curve
        {
            scoped_arena<virtual_arena> memScopesMerge[] = { tmpArena };

            std::span triCenterKeys = ArenaNewArray<u64>( tmpArena, std::size( cellTriBuff ) );
            for( auto[ deltaTri, triKey ] : std::views::zip( cellTriBuff, triCenterKeys ) )
            {
                u64     i0  = deltaTri.base;
                u64     i1  = deltaTri.base + deltaTri.d1;
                u64     i2  = deltaTri.base + deltaTri.d2;

                float3  p0 = cellPosBuff[ i0 ];
                float3  p1 = cellPosBuff[ i1 ];
                float3  p2 = cellPosBuff[ i2 ];

                float3  center          = ( p0 + p1 + p2 ) * ( 1.0f / 3.0f );
                float3  scaledCenter    = ( ( center / cellScale ) + 1.0f ) * 0.5f;
                // NOTE: bc we can't use floats directly for morton encoding we'll use the max available range
                u32x3   quantCenter     = ht::vec_cast<u32x3>( ht::round( scaledCenter * ( float ) ( ( 1u << 21 ) - 1 ) ) );

                        triKey          = HpkMortonToHilbert3D( MortonEncode3D<u64>( quantCenter ) );
            }

            static_assert( sizeof( hpk_delta_tri ) == sizeof( u64 ) );
            ht::kv_qsort( &triCenterKeys[ 0 ], ( u64* ) &cellTriBuff[ 0 ], std::size( triCenterKeys ) );

            cellPartitions = HpkPartitionSortedPrims( triCenterKeys, CELL_PARTITION_TARGET_TRIS,
                CELL_PARTITION_MAX_TRIS, outArena );
        }

        hpk_quantized_grid cellQuantGrid = HpkMakeQuantizedGrid( cellCenter - ( 0.5f * cellScale ),
            cellCenter + ( 0.5f * cellScale ), MLT_MAX_BIT_DEPTH );

        // NOTE: quantizing removes lower bits entropy and should help compressors do a better job
        float cellQuantGridInvStep = 1.0f / ( float ) cellQuantGrid.gridStep;
        for( auto& vtx : cellPosBuff )
        {
            // NOTE: + 0.0f turns -0.0f into 0.0f;
            // meshopt compares raw bytes, so it would treat them as different positions
            vtx = ht::round( ( float3 ) vtx * ( float ) cellQuantGrid.gridStep ) * cellQuantGridInvStep + 0.0f;
        }
        for( auto& n : cellAttrBuff )
        {
            n = ht::round( ( float3 ) n * 65536.0f ) * ( 1.0f / 65536.0f );
        }

        cellSurfaces.reserve( std::size( cellPartitions ) - 1  );
        for( const auto[ firstTri, endTri ] : cellPartitions | std::views::pairwise )
        {
            scoped_arena<virtual_arena> memScopesSurf[] = { outArena, tmpArena, meshoptArena };

            auto surfTriSpan = std::span{ cellTriBuff }.subspan( firstTri, endTri - firstTri );

            auto[ surfPos, surfAttr, surfIdx
                ] = HpkAssembleSurfFromTris( cellPosBuff, cellAttrBuff, surfTriSpan, outArena );

            // NOTE: filter out degen triangles; and we filter AFTER the grid snap to remove ny "destroyed" tris too
            surfIdx.resize( meshopt_filterIndexBuffer( &surfIdx[ 0 ], &surfIdx[ 0 ],
                std::size( surfIdx ), &surfPos[ 0 ].x, std::size( surfPos ),
                sizeof( surfPos[ 0 ] ), sizeof( surfPos[ 0 ] ) ) );

            auto xform = trs_t{ .t = cellCenter, .r = IDENTITY_TRS.r, .s = IDENTITY_TRS.s };
            cellSurfaces.push_back( HpkMakeSurfChunk( surfPos, surfAttr, surfIdx, xform, cellStorage ) );
        }
        // NOTE: need to save some mem here
        cellPosBuff.clear();
        cellAttrBuff.clear();
        cellTriBuff.clear();

        // NOTE: this is surface `major` currently
        auto cellFileBuff = hpk_file_buffer{ sys_path{ HPK_QUANT_LOD_CELL_FILE_FMT, g_pHpkCtx->tmpDirSysPath,
            ( i16 ) cellID.x, ( i16 ) cellID.y, ( i16 ) cellID.z, ( i16 ) cellID.w } };
        defer { ht_os_close_file( cellFileBuff.hFile ); };

        concurrent_virtual_array<hpk_surf_node>& surfNodes = g_pHpkCtx->sharedCellSurfNodeMap.GetOrClaimSlot( cellKey );

        // TODO: if we get meshlet weirdness we'd prolly need to protect some attrs during simplification
        for( const hpk_surf_chunk& surf : cellSurfaces )
        {
            scoped_arena<virtual_arena> memScopesSurf[] = { outArena, tmpArena, meshoptArena };

            auto[ srcPosBuff, srcAttrBuff, srcIdxBuff
                ] = HpkSurfChunkDecodePayload( surf, &cellStorage[ 0 ], outArena );

            auto[ surfAabbMin, surfAabbMax ] = ComputeAabb( srcPosBuff );

            float surfDiameter = ht::length( surfAabbMax - surfAabbMin );

            inline_array<hpk_lod_desc, MAX_LOD_LEVELS_COUNT> surfLODs = {};
            float3 lod3Errs = { FLT_MAX, FLT_MAX, FLT_MAX };

            for( u64 lodIdx = 0; lodIdx < MAX_LOD_LEVELS_COUNT; ++lodIdx )
            {
                scoped_arena<virtual_arena> memScopesLOD[] = { outArena, tmpArena, meshoptArena };

                std::span<hpk_meshlet> hpkMlts = MeshoptClusterizeAndSimplify( srcPosBuff, srcAttrBuff, srcIdxBuff,
                    meshlet_config{}, tmpArena, outArena );

                HT_ASSERT( std::size( hpkMlts ) < MAX_MESHLETS_PER_MESH );
                auto[ lodBlob, outMltCount
                    ] = HpkPackAndQuantizeMeshletsPerSurface( hpkMlts, cellQuantGrid.gridResInBits, outArena );

                std::span<u8> compressedOut = HtZXCCompressFitInVrtArray( pThreadZxcCtx, lodBlob, cellCompressed );

                surfLODs.push_back( {
                    .firstByteOffset_64GB   = ( u64 )( &compressedOut[ 0 ] - &cellCompressed[ 0 ] ),
                    .meshletCount           = outMltCount,
                    .byteCountRaw           = std::size( lodBlob ),
                    .byteCountCompressed    = std::size( compressedOut )
                } );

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

                lod3Errs[ lodIdx ] = lodErr;
            }

            surfNodes.push_back( {
                .xform      = surf.xform,
                .aabbMin    = surfAabbMin,
                .aabbMax    = surfAabbMax,
                .lod3Errors = lod3Errs + float3{ 0.0f, lod3Errs.x, lod3Errs.x + lod3Errs.y },
                .surfLODs   = surfLODs
            } );
        }

        cellFileBuff.AppendBytesBlocking( cellCompressed );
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

    hpk_gltf_data gltfData = {};
    {
        auto stage = hpk_timed_stage{ "HpkGltfParseFromBytes" };
        gltfData = HpkGltfParseFromBytes( rawGlbBytes, g_ThreadArenas[ 0 ] );
    }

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

    g_pHpkCtx = new hpk_ctx{
        .gltfData           = MOV( gltfData ),
        .tmpDirSysPath      = sys_path{ "{}\\tmpDir", SysPathParentDir( srcFile ) }
    };

    std::filesystem::create_directories( ( const char* ) g_pHpkCtx->tmpDirSysPath );

    // NOTE: this is global but our hook call thread local data, so safe
    meshopt_setAllocator(
        []( size_t szInBytes ) -> void* { return g_ThreadArenas[ 2 ].Alloc( szInBytes, 16 ); },
        []( void* ) {}
    );
    libdeflate_set_memory_allocator(
        []( size_t szInBytes ) -> void* { return g_ThreadArenas[ 2 ].Alloc( szInBytes, 16 ); },
        []( void* ) {}
    );


    //if( false )
    {
        auto stage = hpk_timed_stage{ "HpkBinNodesParallelJob" };

        // NOTE: DON'T forget to reset the counter
        g_pHpkCtx->atomicJobsCounter = 0;

        std::vector<std::jthread> workers = {};
        for( u64 _ : std::views::iota( 0u, g_ThreadCount ) )
        {
            workers.emplace_back( HpkBinNodesParallelJob<decltype( subsceneTrees )>,
                std::cref( subsceneTrees ) );
        }
    }

    //if( false )
    {
        auto stage = hpk_timed_stage{ "HpkSplitAndMergeCellStaticGeometryParallelJob" };

        auto itt_cellMergeAndSplit_section = itt_section{};

        // NOTE: partition works in place
        using raw_node_map_t = decltype( g_pHpkCtx->sharedCellRawNodeMap );
        auto validCells = std::span{ std::ranges::partition( g_pHpkCtx->sharedCellRawNodeMap.slots,
            []( u64 k ){ return ~0ull == k; }, &raw_node_map_t::slot_t::key ) };

        // NOTE: DON'T forget to reset the counter
        g_pHpkCtx->atomicJobsCounter = 0;

        std::vector<std::jthread> workers = {};
        for( u64 _ : std::views::iota( 0u, g_ThreadCount ) )
        {
            workers.emplace_back( HpkSplitAndMergeCellStaticGeometryParallelJob<decltype( validCells )>, validCells );
        }
    }

    // NOTE: at this point we don't need the glb file anymore
    HtOSUnmapView( rawGlbBytes ); ht_os_close_file( hGlb );

    // NOTE: partition works in place
    using surf_node_map_t = decltype( g_pHpkCtx->sharedCellSurfNodeMap );
    auto outSurfNodeCells = std::span{ std::ranges::partition( g_pHpkCtx->sharedCellSurfNodeMap.slots,
        []( u64 k ){ return ~0ull == k; }, &surf_node_map_t::slot_t::key ) };

    std::ranges::sort( outSurfNodeCells, std::ranges::less{}, &surf_node_map_t::slot_t::key );

    std::println( stdout, "Writing .hkp file" );
    auto hpkFileOut = hpk_file_buffer{ cliArgs[ 1 ] }; // TODO: don't hardcode
    // NOTE: reserve header
    hpkFileOut.AppendBytesBlocking( std::array<u8, sizeof( hpk_file_header )>{} );

    auto worldCells     = std::vector<hpk_cell_desc>{};
    auto renderNodes    = std::vector<gpu_instance>{};
    auto renderSurfs    = std::vector<hpk_surf_desc>{};

    for( const auto& surfSlot : outSurfNodeCells )
    {
        i16x4   cellID          = std::bit_cast<i16x4>( surfSlot.key );
        auto    cellFileSysPath = sys_path{ HPK_QUANT_LOD_CELL_FILE_FMT, g_pHpkCtx->tmpDirSysPath,
            ( i16 ) cellID.x, ( i16 ) cellID.y, ( i16 ) cellID.z, ( i16 ) cellID.w };

        u64 hpkFileFirstByteOffset = hpkFileOut.AppendFileBytesBlocking( cellFileSysPath );

        fs::remove( ( const char* ) cellFileSysPath );

        worldCells.push_back( {
            .firstNodeIdx   = std::size( renderNodes ),
            .nodeCount      = std::size( surfSlot.elems ),
            .hiCellID       = cellID
        } );

        renderNodes.reserve( std::size( surfSlot.elems ) );
        for( const auto[ si, surfNode ] : surfSlot.elems | std::views::enumerate )
        {
            renderNodes.push_back( {
                .toWorld    = ( float4x3 ) surfNode.xform,
                .scale      = surfNode.xform.s,
                .surfIdx    = ( u32 )( std::size( renderSurfs ) + si )
            } );
        }

        renderSurfs.reserve( std::size( surfSlot.elems ) );
        for( const auto& surfNode : surfSlot.elems )
        {
            decltype( surfNode.surfLODs ) hpkLODs = surfNode.surfLODs;
            for( auto& lod : hpkLODs ) { lod.firstByteOffset_64GB += hpkFileFirstByteOffset; };

            renderSurfs.push_back( {
                .lods       = hpkLODs.mem,
                .numLODs    = ( u32 ) std::size( hpkLODs ),
                .aabbMin    = surfNode.aabbMin,
                .aabbMax    = surfNode.aabbMax,
                .lod3Errs   = surfNode.lod3Errors
            } );
        }
    }

    // NOTE: DO NOT MOVE THE ORDER !!!!! otherwise the offset code breaks
    u64 surfDescOffset  = hpkFileOut.AppendBytesBlocking( AsBytes( renderSurfs ) );
    u64 nodesOffset     = hpkFileOut.AppendBytesBlocking( AsBytes( renderNodes ) );
    u64 cellDescOffset  = hpkFileOut.AppendBytesBlocking( AsBytes( worldCells ) );

    hpk_file_header fileHeader = {
        .magic                      = std::bit_cast<u64>( HPK_MAGIC ),
        .fileFormatVersion          = HPK_FORMAT_VERSION,
        .contentVersion             = HPK_CONTENT_VERSION,

        .firstCellOffsetInBytes     = cellDescOffset,
        .cellsCount                 = std::size( worldCells ),

        .firstNodeOffsetInBytes     = nodesOffset,
        .nodeCount                  = std::size( renderNodes ),

        .firstSurfDescOffsetInBytes = surfDescOffset,
        .surfDescCount              = std::size( renderSurfs )
    };

    hpkFileOut.RewindTo( 0 );
    hpkFileOut.AppendBytesBlocking( { ( const u8* ) &fileHeader, sizeof( fileHeader ) } );

    std::chrono::duration<double, std::milli> elapsedMs = std::chrono::steady_clock::now() - timeStart;
    std::println( stdout, "Total: Done in {:.2f} ms", elapsedMs.count() );

    return 0;
}

