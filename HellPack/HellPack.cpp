#include <filesystem>
namespace fs = std::filesystem;

#include <atomic>
#include <thread>
#include <print>
#include <span>
#include <ranges>
#include <chrono>

#include <ankerl/unordered_dense.h>

#include <ht_core_types.h>
#include <ht_error.h>
#include <ht_vec_types.h>
#include <ht_macros.h>
#include <ht_gfx_types.h>
#include <hell_pack.h>

#include <ht_math.h>
#include <System/sys_disk_io.h>

#include "hpk_gltf_types.h"
#include "hpk_meshopt_pipeline.h"
#include "hp_encoding.h"
#include "hp_bcn_compression.h"
#include "gltf_loader.h"
#include "hp_types_internal.h"

#define ZSTD_STATIC_LINKING_ONLY
#include <zstd.h>

#define ZSTD_CHECK( zstdExpr )                                                          \
do{                                                                                     \
	constexpr char DEV_ERR_STR[] = RUNTIME_ERR_LINE_FILE_STR;                           \
	u64 zstdRes = zstdExpr;                                                             \
	if( ZSTD_isError( zstdRes ) )                                                       \
    {                                                                                   \
        HtPrintErrAndDie( "{} \nERR: {}", DEV_ERR_STR, ZSTD_getErrorName( zstdRes ) );  \
    }                                                                                   \
}while( 0 )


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
        file_permission_t::READ | file_permission_t::WRITE, file_create_t::OVERWRITE, file_access_t::CONCURRENT ) } {}
    hpk_file_buffer( std::string_view filePath ) : hpk_file_buffer{ &filePath[ 0 ] } {}

    u64 AppendBytesBlocking( std::span<const u8> rawBytes )
    {
        u64 offsetInBytes = SysAtomicAdd64<sys_fence_t::REL>( &cursor, std::size( rawBytes ) );
        SysFileWriteConcurrentBlocking( hFile, offsetInBytes, rawBytes );
        return offsetInBytes;
    }

    std::span<u8> ReadSpan( u64 offsetInBytes, u64 szInBytes, std::span<u8> readBuff )
    {
        return SysFileReadConcurrentBlocking( hFile, offsetInBytes, szInBytes, readBuff );
    }

    void RewindTo( u64 newCursorPosInBytes ) { cursor = newCursorPosInBytes; }
};

inline void HpkFileBufferClose( hpk_file_buffer& fileBuff )
{
    if( 0 == fileBuff.cursor ) { ht_delete_file_by_handle( fileBuff.hFile ); }
    ht_os_close_file( fileBuff.hFile );
}

template<TRIVIAL_T T>
struct concurrent_virtual_array
{
    void*       mem             = nullptr;
    u64         maxCapInBytes   = 0;
    atomic_u64  elemCount       = 0;

    concurrent_virtual_array( u64 capInBytes ) : mem{ ht_os_virtual_reserve( capInBytes ) }, maxCapInBytes{ capInBytes } {}

    T& append_range( this concurrent_virtual_array& self, std::span<const T> r )
    {
        u64 firstIdx = SysAtomicAdd64<sys_fence_t::REL>( &self.elemCount, std::size( r ) );
        HT_ASSERT( ( ( firstIdx + std::size( r ) ) * sizeof( T ) ) <= self.maxCapInBytes );
        T* pDst = ( T* ) self.mem + firstIdx;
        ht_os_virtual_commit( pDst, std::size( r ) * sizeof( T ) );
        std::ranges::copy( r, pDst );
        return *pDst;
    }
    T& push_back( this concurrent_virtual_array& self, const T& v ) { return self.append_range( { &v, 1 } ); }
};

struct hpk_ctx
{
    hpk_gltf_data                               gltfData        = {};
    std::span<atomic_u64>                       gltfMeshSeenBmp = {};

    concurrent_virtual_array<raw_node>          nodes           = {1 * GB };
    concurrent_virtual_array<hpk_meshlet_span>  mltSpans        = {1 * GB };
    hpk_file_buffer                             mltsFile        = {};
};

static hpk_ctx* g_pHpkCtx = nullptr;

alignas( HT_CACHE_LINE_SZ ) static std::atomic<u64> g_AtomicJobsCounter = 0;

struct bit_stream
{
    borrowed_array<u64>	qwords          = {};
    u64					cursorInBits    = 0;  // NOTE: lsb

    auto begin( this auto&& self ) { return std::data( self.qwords ); }
    auto end( this auto&& self ) { return std::data( self.qwords ) + ( ( self.cursorInBits + 63 ) >> 6 ); }

    void Reset() { qwords.resize( 0 ); cursorInBits = 0; }

    void AppendBits( u32 inBitStream, u32 bitDepth )
    {
        HT_ASSERT( bitDepth < 64 );
        u64     bitStream           = u64( inBitStream ) & ( ( 1ull << bitDepth ) - 1 );

        u64     qwBucket            = cursorInBits >> 6;
        u32     bitOffset           = cursorInBits & 63;
        u32     howManyBitWillFit   = 64 - bitOffset;
        bool    carryOver           = bitDepth > howManyBitWillFit;

        if( u64 sz = std::size( qwords ); sz <= ( qwBucket + u64( carryOver ) ) )
        {
            qwords.resize( sz + 64, 0 );
        }

        qwords[ qwBucket ] |= bitStream << bitOffset;
        if( carryOver )
        {
            qwords[ qwBucket + 1 ] |= ( bitStream >> howManyBitWillFit );
        }

        cursorInBits += bitDepth;
    }
};

/*
static std::vector<packed_vtx_attr> HpkMeshletPackVtxAttributes( const hpk_meshlet& mlt )
{
	std::vector<packed_vtx_attr> packedVtxAttrs( mlt.vtxCount );
	for( u64 vai = 0; vai < mlt.vtxCount; ++vai )
	{
		pkd_fp32x3 n = mlt.norm[ vai ];
		float4 t	= mlt.tan[ vai ];
		float2 uv	= mlt.uvs[ vai ];

		packedVtxAttrs[ vai ] = {
			.encodedTBN = EncodeTanFrame( n, { t.x, t.y, t.z }, t.w ),
			.encodedUVs = { meshopt_quantizeHalf( uv.x ), meshopt_quantizeHalf( uv.y ) }
		};
	}

	return packedVtxAttrs;
}
*/

constexpr bool validatePosEncoding      = true;
constexpr bool validateNormalEncoding   = true;

// NOTE: these are contiguous
struct hpk_quantized_lod
{
    std::span<gpu_meshlet>  meshlets;
    std::span<u8>			payload;
};

static hpk_quantized_lod HpkQuantizeLODLevel( std::span<const hpk_meshlet2> meshlets, virtual_arena& backingArena )
{
    constexpr u64 vtxPosBound   = MAX_VTX_PER_MLT * QUANT_POS_BIT_DEPTH_BOUND;
    constexpr u64 vtxNormBound  = MAX_VTX_PER_MLT;
    constexpr u64 idxBuffBound  = MLT_MAX_INDEX * LODS_PER_MESHLET;
    constexpr u64 payloadBound  = vtxPosBound + vtxNormBound + idxBuffBound;

    u64  mltCount   = std::size( meshlets );

    auto gpuMlts    = borrowed_array{ ArenaNewArray<gpu_meshlet>( backingArena, mltCount ) };
    auto gpuPayload = borrowed_array{ ArenaNewArray<u8>( backingArena, payloadBound * mltCount ) };

	for( const hpk_meshlet2& m : meshlets )
	{
		auto[ aabbMin, aabbMax ] = ComputeAabb( m.pos );
        // NOTE: skip meshlets that collapse to a point
	    if( ht::all( float3{} == ( aabbMax - aabbMin ) ) ) continue;

		mlt_quantized_grid mltEncodingGrid = HpkMakeMltQuantizedGrid( aabbMin, aabbMax );

		u32 packed8888_XYZ_Grid_BitDepth = mltEncodingGrid.bitDepthPerAxis.x
			| ( mltEncodingGrid.bitDepthPerAxis.y << 8 )
			| ( mltEncodingGrid.bitDepthPerAxis.z << 16 )
			| ( mltEncodingGrid.gridResInBits << 24 );

		u32 packed8_12_12_VtxCount_Lod_01_IdxCount = u32( m.vtxCount )
			| ( u32( std::size( m.indices ) ) << 8 )
			| ( u32( std::size( m.idxLod ) ) << 20 ); // TODO: check this !

		HT_ASSERT( ( m.vtxCount < 256 )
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

static void HpkClusterizeMeshesParallelJob( const CONTIGUOUS_RANGE_T auto& subtrees )
{
    virtual_arena& outArena = g_ThreadArenas[ 0 ];
    virtual_arena& tmpArena = g_ThreadArenas[ 1 ];

    defer {
        // NOTE: to save more mem
        ht_os_virtual_release( g_ThreadArenas[ 0 ].mem );
        ht_os_virtual_release( g_ThreadArenas[ 1 ].mem );
        ht_os_virtual_release( g_ThreadArenas[ 2 ].mem );
    };

    for( ;; )
    {
        u64 currJobIdx = g_AtomicJobsCounter.fetch_add( 1, std::memory_order_relaxed );
        if( currJobIdx >= std::size( subtrees ) ) break;

        scoped_arena<virtual_arena> memScopes[] = { outArena, tmpArena };

        const auto[ uidKeyStr, rootNodeIdx ] = subtrees[ currJobIdx ];

        auto LmbdVisitGltfPrim = [ & ](
            const hpk_gltf_data&        gltfDataIn,
            const hpk_gltf_primitive&   gltfPrim,
            const hpk_mesh_name&        meshKey
        ) -> void {
            scoped_arena<virtual_arena> memScopesLmbd[] = { outArena, tmpArena, g_ThreadArenas[ 2 ] };
            // NOTE: gltf can have shared accessors ! BUT that case is uninteresting and i made my pre export do "atomic" prims
            raw_mesh rawMesh = HpkProcessGltfPrim( gltfDataIn, gltfPrim, meshKey, outArena );

            MeshoptReindexAndOptimizeMesh( rawMesh.pos, rawMesh.idx, rawMesh.norm, outArena );

            std::span<hpk_meshlet> meshlets = MeshoptClusterize( rawMesh.pos, rawMesh.norm, rawMesh.idx,
                meshlet_config{}, outArena, tmpArena );

            std::span<aabb_fp32x2> mltBounds = ArenaNewArray<aabb_fp32x2>( tmpArena, std::size( meshlets ) );
            for( auto[ mlt, bounds ] : std::views::zip( meshlets, mltBounds ) )
            {
                bounds = std::make_from_tuple<aabb_fp32x2>( ComputeAabb( mlt.pos ) );
            }

            u64 fileOffsetInBytes = g_pHpkCtx->mltsFile.AppendBytesBlocking( AsBytes( meshlets ) );
            HT_ASSERT( 0 == ( fileOffsetInBytes % sizeof( hpk_meshlet ) ) );
            outMlts.push_back( {
                .hashed     = HpkHashMeshKey( rawMesh.name ),
                .firstIdx   = fileOffsetInBytes / sizeof( hpk_meshlet ),
                .mltCount   = std::size( meshlets )
            } );
        };

        HpkGltfProcessDrawablesHierarchy( g_pHpkCtx->gltfData, uidKeyStr, tmpArena, outNodes,
            LmbdVisitGltfPrim );
    }
}

auto HpkSortNodes( std::vector<raw_node>&& rawNodes )
{
    HT_ASSERT( std::size( rawNodes ) );

    using key_t = u64;

    auto nodeBinKeys = std::vector<key_t>( std::size( rawNodes ), {} );
    for( auto[ raw, key ] : std::views::zip( rawNodes, nodeBinKeys ) )
    {
        float3 center   = ht::vec_rot( raw.aabbCenter * raw.toWorld.s, raw.toWorld.r ) + raw.toWorld.t;
        float  radius   = ht::length( raw.aabbExtent * raw.toWorld.s );
        i16x4  hiSecID  = HpkBinToHierarchicalGridSector( center, radius );

                key     = std::bit_cast<key_t>( hiSecID );
    }

    auto nodeIdxBuff = std::vector<u32>{ std::from_range, std::views::iota( 0u, std::size( rawNodes ) ) };

    ht::kv_qsort( &nodeBinKeys[ 0 ], &nodeIdxBuff[ 0 ], std::size( nodeBinKeys ) );

    auto sortedNodes = std::vector<raw_node>{ std::from_range, ht::permuted_view( rawNodes, nodeIdxBuff ) };

    std::vector<hpk_sector_desc> sectorsVec = {};
    for( std::span<const key_t> secKeyRage : nodeBinKeys | std::views::chunk_by( std::ranges::equal_to{} ) )
    {
        sectorsVec.push_back( {
            .firstNodeIdx   = u64( &secKeyRage[ 0 ] - &nodeBinKeys[ 0 ] ),
            .nodeCount      = std::size( secKeyRage ),
            .hiSecID        = std::bit_cast<i16x4>( secKeyRage[ 0 ] )
        } );
    }

    return std::tuple{ MOV( sortedNodes ), MOV( sectorsVec ) };
}

// NOTE: instanced, cluttered and skinned geom does NOT part take here
void HpkMergeMeshletsIntoSurfacesParallelJob(
    std::span<const hpk_sector_desc>                hpkSectors,
    std::span<const raw_node>                       hpkNodeSpan,
    const ankerl::unordered_dense::map<u64, u32>&   refMeshHashToIdxMap,
    std::span<const hpk_meshlet_span>               hpkMltSpan,
    const hpk_file_buffer&                          hpkMeshletsFile
) {
    virtual_arena& outArena = g_ThreadArenas[ 0 ];
    virtual_arena& tmpArena = g_ThreadArenas[ 1 ];

    defer {
        // NOTE: to save more mem
        ht_os_virtual_release( g_ThreadArenas[ 0 ].mem );
        ht_os_virtual_release( g_ThreadArenas[ 1 ].mem );
        ht_os_virtual_release( g_ThreadArenas[ 2 ].mem );
    };

    for( ;; )
    {
        u64 currJobIdx = g_AtomicJobsCounter.fetch_add( 1, std::memory_order_relaxed );
        if( currJobIdx >= std::size( hpkSectors ) ) break;

        scoped_arena<virtual_arena> memScopes[] = { outArena, tmpArena };

        auto vrtMeshletBuffer = arena_array<aabb_fp32x2, virtual_arena>{ tmpArena };

        const hpk_sector_desc secDesc = hpkSectors[ currJobIdx ];

        std::span<const raw_node> thisSecNodes = hpkNodeSpan.subspan( secDesc.firstNodeIdx, secDesc.nodeCount );



    }
}

i32 main( i32 argc, char** argv  )
{
    std::setvbuf( stdout, nullptr, _IONBF, 0 );

    auto timeStart = std::chrono::steady_clock::now();

    auto cliArgs = std::vector<std::string_view>{ argv + 1, argv + argc };

	if( std::size( cliArgs ) < 2 ) HpkExitWithMsg( "Missing arguments\n" );

    std::string_view srcFile = cliArgs[ 0 ];
    if( !fs::exists( srcFile ) ) HpkExitWithMsg( "Scr file does not exist\n" );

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

    std::println( stdout, "Starting HpkClusterizeMeshesParallelJob" );

    // NOTE: this is global but our hook call thread local data, so safe
    meshopt_setAllocator(
        []( size_t szInBytes ) -> void* { return g_ThreadArenas[ 2 ].Alloc( szInBytes, 16 ); },
        []( void* ) {}
    );

    auto tmpDir = sys_path{ "{}\\tmpDir", SysPathParentDir( srcFile ) };
    std::filesystem::create_directories( ( const char* ) tmpDir );

    g_pHpkCtx = new hpk_ctx{
        .gltfData           = MOV( gltfData ),
        .gltfMeshSeenBmp    = meshSeenBitset,
        .mltsFile           = hpk_file_buffer{ sys_path{ "{}\\hpk_clusters_tmp.in", tmpDir } }
    };

    {
        std::vector<std::jthread> workers = {};
        for( u64 _ : std::views::iota( 0u, g_ThreadCount ) )
        {
            workers.emplace_back( HpkClusterizeMeshesParallelJob, std::cref( subsceneTrees ) );
        }
    }
/*
        std::println( stdout, "Running HpkSortNodes" );
        std::vector<hpk_meshlet_span>   mltSpans    = HpkFlattenAndRelease( MOV( hpkMltSpan ) );
        std::vector<raw_node>           rawNodes    = HpkFlattenAndRelease( MOV( hpkNodes ) );

        auto[ sortedNodes, sectorsVec ] = HpkSortNodes( MOV( rawNodes ) );

        ankerl::unordered_dense::map<u64, u32> meshHashToIdxMap = {};
        meshHashToIdxMap.reserve( std::size( mltSpans ) );
        for( const auto[ mi, md ] : mltSpans | std::views::enumerate )
        {
            HT_ASSERT( meshHashToIdxMap.emplace( md.hashed, mi ).second );
        }

        // NOTE: DON'T forget to reset the counter
        g_AtomicJobsCounter = 0;

        {
            std::vector<std::jthread> workers = {};

            for( u64 _ : std::views::iota( 0u, g_ThreadCount ) )
            {
                workers.emplace_back( HpkMergeMeshletsIntoSurfacesParallelJob, std::span{ sectorsVec },
                    std::span{ sortedNodes }, std::cref( meshHashToIdxMap ), std::span{ mltSpans },
                    std::cref( hpkMeshletsFile ) );
            }
        }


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

