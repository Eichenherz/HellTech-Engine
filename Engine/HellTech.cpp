#include <ht_core_types.h>
#include <ht_memory.h>
#include <ht_array.h>
#include <ht_math.h>
#include <ht_renderer_types.h>
#include <ht_io_queue.h>


#include <System/sys_disk_io.h>
#include <System/sys_sync.h>

#include "engine_platform_api.h"
#include "engine_types.h"
#include "im_gui.h"


//==================CONSTEXPR===================//
constexpr float YAW_SIGN        = FSignOf( ht::dot( ht::cross( WORLD_UP,    WORLD_FWD ), -WORLD_LEFT ) );
constexpr float PITCH_SIGN      = FSignOf( ht::dot( ht::cross( -WORLD_LEFT, WORLD_FWD ), -WORLD_UP ) );

constexpr float LOD_PIXEL_FOOTPRINT_TOLERANCE = 8;

constexpr u64   HT_JOB_CAP      = 8 << 10;
constexpr u64   STAGING_SZ_MB   = 128 * MB;

constexpr char ASSET_FILE_PATH[]= "D:/3d models/caldera.hpk";
//==============================================//

//===================GLOBALS====================//
static linear_arena g_GameArena     = {};
static linear_arena g_DebugArena    = {};
linear_arena*       pGameArena      = nullptr;
linear_arena*       pDebugArena     = nullptr;
renderer_interface* g_pRenderer		= nullptr;
//==============================================//

// Virtual camera
using PFN_LookAtCoord = float4x4 (*) ( float3 eyePos, float3 focusPos, float3 upDir );

struct virtual_camera
{
	static constexpr float3 CAM_FWD = { 0.0f, 0.0f, 1.0f };
	static constexpr float3 CAM_UP	= { 0.0f, 1.0f, 0.0f };

	float4x4			proj		= {};
	float4x4			view		= {};
	float4x4			prevView	= {};
	float3				worldPos	= { 0.0f, 0.0f, 0.0f }; // NOTE: we always start at the world origin ( if centered )
	float3				camViewDir	= {};
	float2				viewportDim	= {};
	PFN_LookAtCoord	    PfnLookAt	= nullptr;
	float				zNear		= NAN;
	// NOTE: pitch must be in [ -pi/2, pi/2 ]
	float				pitch		= 0.0f;
	float				yaw			= 0.0f;

    virtual_camera() = default;

    virtual_camera( float2 viewportDim, float radsYFov, float zNear, bool isRH ) :
        // NOTE: MUST use () here bc of  clang's float4x4 !!!
        proj( PerspRevZInfFarFromFovAndAspectRatio( radsYFov, viewportDim.x / viewportDim.y, zNear, isRH ) ),
        viewportDim{ viewportDim }, PfnLookAt{ isRH ? MatLookAtRH : MatLookAtLH }, zNear{ zNear }
    {}

	void Move( float3 camMove, float2 dRot )
	{
		yaw     = ht::mod_angle( yaw + dRot.x );
		pitch   = std::clamp( pitch + dRot.y, -HT_ALMOST_HALF_PI, HT_ALMOST_HALF_PI );

		float3x3   rot         = RotMatFromPitchYawRoll( pitch, yaw, 0 );
		float3     newWorldPos = worldPos + ht::mul( ht::normalize( camMove ), rot );
		float3     camLookAt   = ht::mul( WORLD_FWD, rot );

		prevView    = view;
		view        = PfnLookAt( newWorldPos, newWorldPos + camLookAt, WORLD_UP );
		worldPos    = newWorldPos;
		camViewDir  = -camLookAt;
	}
};

inline view_data ViewData( const virtual_camera& virtualCam )
{
    return {
        .proj			= virtualCam.proj,
        .mainView		= virtualCam.view,
        .prevView		= virtualCam.prevView,
        .mainViewProj	= virtualCam.view * virtualCam.proj,
        .prevViewProj	= virtualCam.prevView * virtualCam.proj,
        .worldPos		= ( pkd_fp32x3 ) virtualCam.worldPos,
        .zNear			= virtualCam.zNear,
        // NOTE: this must not be negative for LH coords
        .camViewDir		= ( pkd_fp32x3 ) virtualCam.camViewDir,
        .lodTarget		= LOD_PIXEL_FOOTPRINT_TOLERANCE *
            ( 2.0f / virtualCam.proj[ 1 ][ 1 ] ) * ( 1.0f / float( virtualCam.viewportDim.y ) )
    };
}

// Input
#include <System/Win32/win32_kbd_scancodes.h>

// TODO: don't hardcode
struct ht_demo_action_map
{
	u16 fwd;
	u16 bwd;
	u16 left;
	u16 right;
	u16 up;
	u16 down;
	u16 slowDown;
    u16 sprint;
	u16 frustumDbg;
	u16 xrayDraw;
	u16 instCull;
	u16 mltCull;
	u16 toggleSurfLOD;
};

constexpr ht_demo_action_map GLOB_ACTION_MAP = {
	.fwd			= HT_SC_W,
	.bwd			= HT_SC_S,
	.left			= HT_SC_A,
	.right			= HT_SC_D,
	.up				= HT_SC_SPACE,
	.down			= HT_SC_C,
	.slowDown		= HT_SC_LCTRL,
    .sprint         = HT_SC_LSHIFT,
	.frustumDbg 	= HT_SC_F,
	.xrayDraw		= HT_SC_X,
	.instCull		= HT_SC_I,
	.mltCull		= HT_SC_M,
	.toggleSurfLOD	= HT_SC_L
};

struct move_cam_action
{
	float3 camMove;
	float2 dRot;
};

inline move_cam_action GetMoveCamAction(
	const ht_input_state&	inputState,
	float					elapsedTime,
	float					moveSpeed,
	float					mouseSensitivity
) {
	float3 camMove = {};
	if( inputState.IsButtonDown( GLOB_ACTION_MAP.fwd ) )    camMove += WORLD_FWD;
	if( inputState.IsButtonDown( GLOB_ACTION_MAP.left ) )   camMove += WORLD_LEFT;
	if( inputState.IsButtonDown( GLOB_ACTION_MAP.bwd ) )    camMove += -WORLD_FWD;
	if( inputState.IsButtonDown( GLOB_ACTION_MAP.right ) )  camMove += -WORLD_LEFT;
	if( inputState.IsButtonDown( GLOB_ACTION_MAP.up ) )     camMove += WORLD_UP;
	if( inputState.IsButtonDown( GLOB_ACTION_MAP.down ) )   camMove += -WORLD_UP;

	float mvSpeed = moveSpeed;
	if( inputState.IsButtonHeld( GLOB_ACTION_MAP.slowDown ) )
	{
		mvSpeed *= 0.4f;
	}
    else if( inputState.IsButtonHeld( GLOB_ACTION_MAP.sprint ) )
	{
        mvSpeed *= 2.4f;
	}

	if( ht::any( float3{} != camMove ) )
	{
		camMove = ht::normalize( camMove ) * ( mvSpeed * elapsedTime );
	}

	float2 yawPitch = YAW_SIGN * mouseSensitivity * ht::vec_cast<float2>( inputState.dPosMouse );
	return { .camMove = camMove, .dRot = yawPitch };
}

// Job system
job_system_ctx::job_system_ctx() : queue{ ArenaNewArray<ht_job_t>( *pPersistentArena, HT_JOB_CAP ) }
{}

void job_system_ctx::SubmitJob( ht_job_t job )
{
	HT_ASSERT( queue.TryPush( job ) );
	SysSemaphoreRelease( sema, 1 );
}


struct alignas( HT_CACHE_LINE_SZ ) upload_job_payload
{
    linear_arena                        jobArena                = {};
    // TODO: we might need to make this atomic for ARM;
    // but on x86 it would mean the actual result is drained a bit later, 8byte aligned load/store is atomic here
    u64                                 uploadDoneWaitVal       = ~0ull; // NOTE: bc we check it against the timeline sema
    atomic_u64                          deferredReqsDoneCount   = 0;
    std::span<dma_req>                  deferredDeviceDMAReqs   = {};
	std::span<const gpu_instance>       enttsToPromote          = {};
    std::span<const surf_upload_req>    surfsToPromote          = {};
};

#include <ht_compression.h>
struct ht_batch_streamer
{
    static constexpr u64 DISK_DMA_SLOT_BYTES    = 8 << 10;
    static constexpr u64 STAGING_SLOT_SZ_BYTES  = 8 << 10;
    // NOTE: this guarantees all our allocs will satisfy the raw disk reads
    static_assert( IsPowOf2( DISK_DMA_SLOT_BYTES )
        && IsAlignedToPot( DISK_DMA_SLOT_BYTES, RAW_DISK_SECTOR_ALIGNMENT ) );
    // NOTE: basically, can the dataSizeFit in at most 1 full bmpWord ?
    //static_assert( ( 64 * DISK_DMA_SLOT_BYTES ) < ( 1ull << io_request::DATA_SZ_BITS ) );

    static constexpr u64 N_SLOTS = 256;

    fixed_mpmc_ringbuff<upload_job_payload, N_SLOTS> batchesRing = {};

    spsc_byte_ring<false>   deviceDMARing   = {};
    spsc_byte_ring<true>    cpuStagingRing  = {};
    io_queue                diskQueue       = {};
    atomic_lock             streamerLock    = {}; // NOTE: SysIORing is not thread safe; nor our allocator

} *g_pHtBatchStreamer = nullptr;


struct ht_request_handle
{
    static constexpr u64 REQ_IDX_BITS           = 8;
    static constexpr u64 BATCH_IDX_BITS         = 8;
    static constexpr u64 STAGING_OFFSET_BITS    = 27;
    static constexpr u64 COMP_SIZE_BITS         = 21;

    static constexpr u64 MAX_REQS_PER_BATCH = 1ull << REQ_IDX_BITS;

    static_assert( ht_batch_streamer::N_SLOTS <= ( 1ull << BATCH_IDX_BITS ) );
    static_assert( STAGING_SZ_MB <= ( 1ull << STAGING_OFFSET_BITS ) );
    static_assert( ( 1 * MB ) < ( 1ull << COMP_SIZE_BITS ) );

    u64 ioReqIdx        : REQ_IDX_BITS          = 0; // NOTE: 1:1 with the decompression job
    u64 batchIdx        : BATCH_IDX_BITS        = 0; // NOTE: this is fine be we hold the slot until completion
    u64 stagingOffset   : STAGING_OFFSET_BITS   = 0;
    u64 compressedSize  : COMP_SIZE_BITS        = 0;

    bool operator==( const ht_request_handle& ) const = default;
};

static_assert( sizeof( ht_request_handle ) == sizeof( u64 ) );

void HtDecompressPayloadAndTryIssueDeviceDma( const ht_request_handle hRequest )
{
    // NOTE: yeah yeah, using rust won't make it safe !!!!! fight me !
    upload_job_payload* pThisJob = &g_pHtBatchStreamer->batchesRing.mem[ hRequest.batchIdx ].data;
    // NOTE: this shit sucks but we're TOO lazy to alloc another one
    // so we'll patch in the src in the decompressor thread
    const dma_req& thisDMAReq = pThisJob->deferredDeviceDMAReqs[ hRequest.ioReqIdx ];

    auto memScope = scoped_arena{ pThreadCtx->scratchArenas[ 0 ] };

    auto compAsset = std::span<const u8>{ &g_pHtBatchStreamer->cpuStagingRing.mem[ hRequest.stagingOffset ],
        hRequest.compressedSize };
    std::span<u8> rawAsset = HtZXCDecompressInMem( compAsset, pThreadCtx->scratchArenas[ 0 ] );

    auto deviceStaging = std::span<u8>{ &g_pHtBatchStreamer->deviceDMARing.mem[ thisDMAReq.srcFirstByte ], thisDMAReq.compSize };
    std::ranges::copy( rawAsset, &deviceStaging[ 0 ] );

    // NOTE: seq bc we write to the DMA req and might miss it
    u64 thisReqIdx = SysAtomicAdd64<sys_fence_t::SEQ_CST>( &pThisJob->deferredReqsDoneCount, 1 );
    // TODO: last worker who finishes runs the deviceDMA part
    if( thisReqIdx == ( std::size( pThisJob->deferredDeviceDMAReqs ) - 1 ) ) [[ unlikely ]]
    {
        pThisJob->uploadDoneWaitVal = g_pRenderer->UploadMeshes( pThisJob->deferredDeviceDMAReqs,
            pThreadCtx->scratchArenas[ 0 ] );
    }
}


// Engine
struct helltech final : helltech_interface
{
    virtual_camera                          mainActiveCam   = {};
    virtual_camera                          debugCam        = {};

	im_gui_ctx							    imGuiCtx		= {};

	renderer_dbg_flags					    rndDbgFlags		= {};

    void*                                   diskAssetStore  = nullptr;

    // NOTE: these are hard capped, we don't care to grow free the mem OS will do it for us on program exit
    borrowed_array<gpu_instance>		    drawables		= {};

	borrowed_array<ht_timed_zone>		    timedZones		= {};
	borrowed_array<ht_pipeline_stats>	    pipelinesStats	= {};

    std::span<hpk_cell_desc>                cellsSpan       = {};
    std::span<gpu_instance>                 gpuInstSpan     = {};
    std::span<hpk_surf_desc>                surfDescSpan    = {};
    // NOTE: ideally we'd not want to pay for all surfaces;
    // but this is simplest AND allows us to use BAKED node references
    std::span<gpu_pkd_surface>              gpuPkdSurfaces  = {};
    std::span<u32>                          surfRefCounts   = {};

	float								    moveSpeed		= 1.2f;
	float								    mouseSensitivity = 0.002f;


	void Init( u64 hInst, u64 hWnd, u16 width, u16 height ) override;
	void RunLoop( double elapsedTime, bool isRunning, linear_arena& scratchArena, const ht_input_state& inputState ) override;
	void UploadAssets();
    void DrainDMABatches();
};

void helltech::Init( u64 hInst, u64 hWnd, u16 width, u16 height )
{
    g_GameArena     = linear_arena{ g_pVirtualAllocator->AllocVirtualBlock( 1 * GB, HtCurrentThreadIdx() ) };
    g_DebugArena    = linear_arena{ g_pVirtualAllocator->AllocVirtualBlock( 4 * MB, HtCurrentThreadIdx() ) };
    pGameArena      = &g_GameArena;
    pDebugArena     = &g_DebugArena;

    constexpr float fovRads     = ht::to_rads( 70.0f );
    constexpr float zNear	    = 0.5f;
    float2          viewportDim = ht::vec_cast<float2>( u16x2{ width, height } );

    mainActiveCam	= virtual_camera{ viewportDim, fovRads, zNear, IS_WORLD_RH };
    debugCam		= virtual_camera{ viewportDim, fovRads, zNear, IS_WORLD_RH };
    g_pRenderer     = MakeRenderer( *pPersistentArena );
    // NOTE: need to init before the renderer which inits the render pass
    imGuiCtx        = im_gui_ctx{ width, height };
    g_pRenderer->InitBackend( hInst, hWnd );

    diskAssetStore  = ht_os_create_file( ASSET_FILE_PATH, file_permission_t::READ, file_create_t::OPEN_IF_EXISTS,
        file_access_t::RAW_CONCURRENT );

    drawables       = borrowed_array{ ArenaNewArray<gpu_instance>( *pGameArena, MAX_INSTANCES_IN_SCENE ) };
    // NOTE: arbitrary sized for now
    timedZones      = borrowed_array{ ArenaNewArray<ht_timed_zone>( *pDebugArena, 256 ) };
    pipelinesStats  = borrowed_array{ ArenaNewArray<ht_pipeline_stats>( *pDebugArena, 64 ) };


    std::span ioReadBuff = g_pVirtualAllocator->AllocVirtualBlock( 128 * MB, HtCurrentThreadIdx() );
    defer { g_pVirtualAllocator->FreeVirtualBlock( ioReadBuff ); };

    HT_ASSERT( IsAlignedToPot( ( u64 ) &ioReadBuff[ 0 ], RAW_DISK_SECTOR_ALIGNMENT ) );

    // NOTE: hpk open func
    hpk_file_header hpkHeader = {};
    {
        u64 readSize = FwdAlignPot( sizeof( hpk_file_header ), RAW_DISK_SECTOR_ALIGNMENT );
        SysFileRawReadNBytesBlocking( diskAssetStore, 0, readSize, ioReadBuff );
        std::memcpy( &hpkHeader, &ioReadBuff[ 0 ], sizeof( hpk_file_header ) );
    }

    HT_ASSERT( std::bit_cast<u64>( HPK_MAGIC ) == hpkHeader.magic );
    HT_ASSERT( HPK_FORMAT_VERSION == hpkHeader.fileFormatVersion );
    // TODO: wtf ?
    //HT_ASSERT( HPK_CONTENT_VERSION == hpkHeader.contentVersion );

    // NOTE: this serves as a CPU dupe for our mesh refs;  u32 idxOfMeshDesc = meshRefs[ node.meshID ];
    gpuPkdSurfaces  = ArenaNewArray<gpu_pkd_surface>( *pGameArena, hpkHeader.surfDescCount );
    std::ranges::fill( gpuPkdSurfaces, gpu_pkd_surface{} );
    surfRefCounts   = ArenaNewArray<u32>( *pGameArena, hpkHeader.surfDescCount );
    std::ranges::fill( surfRefCounts, 0u );

    auto LmbdReadHpkBuff = [ & ]<TRIVIAL_T T>( u64 dataOffset, u64 elemCount ) HT_LAMBDA_FORCEINLINE -> std::span<T>
    {
        std::span out   = ArenaNewArray<T>( *pGameArena, elemCount );
        std::span<u8> data = SysFileRawReadNBytesBlocking( diskAssetStore, dataOffset,
            BYTE_COUNT( out ), ioReadBuff );
        std::ranges::copy( data, ( u8* ) &out[ 0 ] );

        return out;
    };

    cellsSpan       = LmbdReadHpkBuff.operator()<hpk_cell_desc>( hpkHeader.firstCellOffsetInBytes, hpkHeader.cellsCount );
    gpuInstSpan     = LmbdReadHpkBuff.operator()<gpu_instance>( hpkHeader.firstNodeOffsetInBytes, hpkHeader.nodeCount );
    surfDescSpan    = LmbdReadHpkBuff.operator()<hpk_surf_desc>( hpkHeader.firstSurfDescOffsetInBytes, hpkHeader.surfDescCount );

    std::span<u8> cpuStagingMem = g_pVirtualAllocator->AllocVirtualBlock( STAGING_SZ_MB, 0 );
    g_pHtBatchStreamer = ArenaMake<ht_batch_streamer>( *pPersistentArena, ht_batch_streamer{
        .deviceDMARing  = spsc_byte_ring<false>{ g_pRenderer->GetDMABuffer() },
        .cpuStagingRing = spsc_byte_ring<true>{ cpuStagingMem },
        .diskQueue      = io_queue{ diskAssetStore, cpuStagingMem }
    } );
}


void helltech::UploadAssets()
{
    hpk_cell_desc mostBytesCell = *std::ranges::find_if( cellsSpan, []( const auto& s ) {
        return ht::all( i16x4{ 0,0,-8,0 } == s.hiCellID );
    } );

    std::span<const gpu_instance> nodes = gpuInstSpan.subspan( mostBytesCell.firstNodeIdx, mostBytesCell.nodeCount );

    g_pJobSys->SubmitJob( [ this, nodes = nodes ]() -> void
    {
        upload_job_payload* pUpJob = nullptr;
        for( ;; )
        {
            pUpJob = g_pHtBatchStreamer->batchesRing.TryPush( upload_job_payload{} );
            if( pUpJob ) break;
        }

        *pUpJob = upload_job_payload{
            .jobArena       = g_pVirtualAllocator->AllocVirtualBlock( 16 * MB, HtCurrentThreadIdx() ),
            .enttsToPromote = nodes,
        };

        auto surfReqs   = borrowed_array{ ArenaNewArray<surf_upload_req>(
            pUpJob->jobArena, std::size( nodes ) ) };

        // NOTE: for now the nodes and surfaces are 1 : 1
        for( const gpu_instance& node : nodes )
        {
            // TODO: wanna to sync this somehow when we get more threads working on uploads
            if( u32 refCount = surfRefCounts[ node.surfIdx ]++; refCount > 0 ) continue;

            // NOTE: for now we only need to upload lod 0 as we're testing stuff out
            const hpk_surf_desc&    surfDesc    = surfDescSpan[ node.surfIdx ];
            const hpk_lod_desc&     hpkLodLevel = surfDesc.lods[ 0 ];

            ht_lod_alloc_t  lodAlloc    = g_pRenderer->AllocMeshletsMem( hpkLodLevel.byteCountRaw );
            gpu_surf_lod    lod         = {
                .firstByteOffset_4GB    = lodAlloc.offset,
                .meshletCount           = ( u32 ) hpkLodLevel.meshletCount
            };

            surfReqs.push_back( {
               .htSurf  = gpu_pkd_surface{
                   .lod3Err = surfDesc.lod3Errs,
                   .aabbMin = surfDesc.aabbMin,
                   .aabbMax = surfDesc.aabbMax,
                   .lods    = { lod }
               },
               .surfIdx = node.surfIdx,
               .hAlloc  = { lodAlloc }
            } );
        }


        auto dmaReqs    = borrowed_array{ ArenaNewArray<dma_req>(
            pUpJob->jobArena, std::size( nodes ) ) };

        u64 diskDMAReservation      = 0;
        u64 deviceDMAReservation    = 0;

        // TODO: maybe we'd wanna unlock in between ops or smth ?
        g_pHtBatchStreamer->streamerLock.lock();
        defer{ g_pHtBatchStreamer->streamerLock.unlock(); };

        // NOTE: for now the nodes and surfaces are 1 : 1
        for( const surf_upload_req& surfReq : surfReqs )
        {
            // NOTE: for now we only need to upload lod 0 as we're testing stuff out


            auto[ firstByteToRead, readSizeInBytes ] = SysAlignReadToDiskSector(
                hpkLodLevel.firstByteOffset_64GB, hpkLodLevel.byteCountCompressed );

            diskDMAReservation      += readSizeInBytes;
            deviceDMAReservation    += hpkLodLevel.byteCountRaw;

            std::span<u8> readMem   = g_pHtBatchStreamer->cpuStagingRing.TryReserve( readSizeInBytes );
            if( !std::size( readMem ) )
            {
                // issue batch
                readMem   = g_pHtBatchStreamer->cpuStagingRing.TryReserve( readSizeInBytes );
            }
            u64 firstDMAByteOffset  = &readMem[ 0 ] - &g_pHtBatchStreamer->cpuStagingRing.mem[ 0 ];
            HT_ASSERT( IsAlignedToPot( firstDMAByteOffset, RAW_DISK_SECTOR_ALIGNMENT ) );

            auto hRequest = ht_request_handle{
                .ioReqIdx       = std::size( dmaReqs ),
                .batchIdx       = HtRingSlotIdx( g_pHtBatchStreamer->batchesRing, pUpJob ),
                .stagingOffset  = firstDMAByteOffset,
                .compressedSize = hpkLodLevel.byteCountCompressed
            };
            HT_ASSERT( !g_pHtBatchStreamer->diskQueue.TryEnqueue( firstByteToRead, readSizeInBytes, firstDMAByteOffset,
                readSizeInBytes, std::bit_cast<u64>( hRequest ) ) );

            u64 slotSrcFirstByteOffset = hpkLodLevel.firstByteOffset_64GB & ( RAW_DISK_SECTOR_ALIGNMENT - 1 );
            // NOTE: this shit sucks but we're TOO lazy to alloc another one so we'll patch in the src in the
            // decompressor thread
            dmaReqs.push_back( {
                .srcFirstByte   = firstDMAByteOffset + slotSrcFirstByteOffset,
                .dstFirstByte   = lodAlloc.offset,
                .compSize       = hpkLodLevel.byteCountCompressed,
                .rawSize        = ( u32 ) hpkLodLevel.byteCountRaw
            } );
        }

        pUpJob->surfsToPromote          = surfReqs;
        pUpJob->deferredDeviceDMAReqs   = dmaReqs;

        HT_ASSERT( !g_pHtBatchStreamer->diskQueue.Submit() );

        inline_array<ht_request_handle, 4> decompJobBatch = {};
        for( u64 ji = 0; ji < std::size( dmaReqs ); )
        {
            u64 hUserData = g_pHtBatchStreamer->diskQueue.TryDrainCompletion();
            if( !hUserData )
            {
                SysThreadSleep( 4 );
                continue;
            }
            ++ji;

            decompJobBatch.push_back( std::bit_cast<ht_request_handle>( hUserData ) );
            if( ( std::size( decompJobBatch ) < decompJobBatch.capacity() ) && ( ji < std::size( dmaReqs ) ) ) continue;

            g_pJobSys->SubmitJob( [ hReqBatch = decompJobBatch ]() -> void
            {
                HT_ASSERT( std::size( hReqBatch ) );
                for( ht_request_handle hReq : hReqBatch )
                {
                    HtDecompressPayloadAndTryIssueDeviceDma( hReq );
                }
            } );

            decompJobBatch.clear();
        }
    } );

}

void helltech::DrainDMABatches()
{
    auto LmbdDeviceDMADone = []( const upload_job_payload& uploadPayload )
    {
        return g_pRenderer->PollUploadDone( uploadPayload.uploadDoneWaitVal );
    };

    for( upload_job_payload upJob = {}; g_pHtBatchStreamer->batchesRing.TryPopIf( upJob, LmbdDeviceDMADone ); )
    {
        for( const auto& surf : upJob.surfsToPromote )
        {
            gpuPkdSurfaces[ surf.surfIdx ] = surf.htSurf;
        }
        drawables.append_range( upJob.enttsToPromote );

        g_pVirtualAllocator->FreeVirtualBlock( { upJob.jobArena.mem, upJob.jobArena.sizeInBytes } );
    }
}

void helltech::RunLoop( double elapsedTime, bool isRunning, linear_arena& scratchArena, const ht_input_state& inputState )
{
	auto scope = ht_mem_scope{ scratchArena };

	static bool vfsMounted = false;
	if( !vfsMounted )
	{
		UploadAssets();
		vfsMounted = true;
	}

	auto[ camMove, dRot ] = GetMoveCamAction( inputState, ( float ) elapsedTime, moveSpeed, mouseSensitivity );

	rndDbgFlags.freezeMainView	= inputState.IsButtonHeld( GLOB_ACTION_MAP.frustumDbg );
	rndDbgFlags.drawXRayMode	= inputState.IsButtonHeld( GLOB_ACTION_MAP.xrayDraw );

	if( inputState.IsButtonPressed( GLOB_ACTION_MAP.instCull ) )
	{
		rndDbgFlags.toggleInstCull = !rndDbgFlags.toggleInstCull;
	}
	if( inputState.IsButtonPressed( GLOB_ACTION_MAP.mltCull ) )
	{
		rndDbgFlags.toggleMltCull = !rndDbgFlags.toggleMltCull;
	}
	if( inputState.IsButtonPressed( GLOB_ACTION_MAP.toggleSurfLOD ) )
	{
		rndDbgFlags.toggleSurfLOD = !rndDbgFlags.toggleSurfLOD;
	}

	mainActiveCam.Move( camMove, dRot );
	if( !rndDbgFlags.freezeMainView ) [[ likely ]] { debugCam = mainActiveCam; }

    /*
    inline_array<hpk_sector_desc, 256> inViewSectors = {};
    for( const hpk_sector_desc& sector : sectorsSpan )
    {
        constexpr float PLAYER_VIEW_RAD = PLAYER_LOAD_RADIUS_METERS + 0.5f * GRID_SECTOR_DIM_IN_METERS;
        float2 secCenter = ( ht::vec_cast<float2>( sector.secID ) + 0.5f ) * GRID_SECTOR_DIM_IN_METERS;
        // NOTE: .xz bc of the conventions
        if( ht::all( ht::abs( mainActiveCam.worldPos.xz - secCenter ) <= PLAYER_VIEW_RAD ) )
        // NOTE: must "unload" when we cross the "frontier" + 1 / RAD + 1 --> evict
        {
            inViewSectors.push_back( sector );
        }
    }

    for( const hpk_sector_desc& sec : inViewSectors )
    {
        std::span<world_node> secNodes = worldNodesSpan.subspan( sec.firstNodeIdx, sec.nodeCount );
    }
    */

	view_data dbgViewData   = ViewData( debugCam );
	view_data views[]       = { ViewData( mainActiveCam ), dbgViewData };

	float4x4 frustumMat     = DX_XMStoreFloat4x4A(
	    FrustumMatrixFromViewProj( DX_XMLoadFloat4x4A( dbgViewData.mainViewProj ) ) );

	imGuiCtx.UpdateTimeAndInputState( ( float ) elapsedTime, inputState );

	this->DrainDMABatches();

	timedZones.push_back( { .name = "CPU FrameMs: ", .timeMs = ( float )( elapsedTime * 1000.0 ) } );

	HTAssembleUI( rndDbgFlags, &timedZones, &pipelinesStats );

	timedZones.resize( 0 );
	pipelinesStats.resize( 0 );

	frame_data frameData = {
		.views 			= views,
		.instances 		= drawables,
	    .gpuPkdSurfaces = gpuPkdSurfaces,
		.frustMatrix	= frustumMat,
		.elapsedSeconds = ( float ) elapsedTime,
		.dbgDrawFlags	= rndDbgFlags
	};

	gpu_data gpuData = { timedZones, pipelinesStats };
	g_pRenderer->HostFrames( frameData, scratchArena, gpuData );
}

helltech_interface* MakeHelltech( linear_arena& arena ) { return ArenaNew<helltech>( arena ); }