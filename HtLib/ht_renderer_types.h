#pragma once

#ifndef HT_RENDERER_TYPES_H
#define HT_RENDERER_TYPES_H

#include <ht_core_types.h>
#include <ht_vec_types.h>
#include <ht_macros.h>

//======================CONSTS======================//
// TODO: don't guess and actually get these numbers form the data; sure some of the numbers are gonna come off measurements
CONSTEXPR u64 MAX_PAYLOAD_SZ_IN_BYTES = 1000 << 20;
CONSTEXPR u64 MAX_INSTANCES_IN_SCENE  = 542 << 10;
CONSTEXPR u64 MAX_MESHES_IN_SCENE     = 87 << 10;
CONSTEXPR u64 MAX_MESHES_CAP          = 400 << 10;
CONSTEXPR u64 MAX_MESHLETS_IN_SCENE   = 709 << 10;
//=================================================//

#define MAX_DESCRIPTOR_COUNT ( 1 << 16 )

struct view_data
{
	float4x4	proj;
	float4x4	mainView;
	float4x4	prevView;
	float4x4	mainViewProj;
	float4x4    prevViewProj;
	pkd_fp32x3  worldPos;
	float		zNear;
	pkd_fp32x3	camViewDir;
	float		lodTarget;
};

CONSTEXPR u32 BIT_DEPTH_OCT_N = 11;
CONSTEXPR u32 BIT_DEPTH_TAN_A = 9;
CONSTEXPR u32 BIT_DEPTH_BTN_S = 1;

typedef u32 oct16x2;

// NOTE: octahedron encoded normal + tan angle + bitan sign; will alias bc we will select the bit depth in the enc/dec
typedef u32 oct11x2s_a9_s1;

// NOTE: the positions will be given as a bit stream of variable len
struct packed_vtx_attr
{
	oct11x2s_a9_s1	encodedTBN;
	u16x2			encodedUVs;  // NOTE: use f16tof32 in the shader
};

struct gpu_instance
{
	float4x3	toWorld;
	pkd_fp32x3	scale;
	u32			surfIdx;
};

STATIC_ASSERT( 64 == sizeof( gpu_instance ), "Size mismatch!" );

CONSTEXPR u64 MAX_LOD_LEVELS_COUNT  = 4;
CONSTEXPR u64 MAX_MESHLETS_PER_MESH = ~u16( 0 );

// NOTE: we can pack x4 bc we know the exact count of LODs; this is tailored to 4 lods only !!!!

struct gpu_surf_lod
{
    u32 firstByteOffset_4GB; // NOTE: 4 GBs of geometry is plenty i guess
    u32 meshletCount; // NOTE: the data the mlts point to is relative to the above field
};

struct gpu_pkd_surface
{
    pkd_fp32x3	    lod3Err; // NOTE: monotonically increasing x -> w; we never store x BC it is 0
    pkd_fp32x3	    aabbMin; // NOTE: we only quantize the meshlet aabbs bc they're the main "draw primitive"
    pkd_fp32x3	    aabbMax;

    gpu_surf_lod    lods[ MAX_LOD_LEVELS_COUNT ];
};

inline u32 HtGetSurfResidentLODMask( gpu_pkd_surface surf )
{
    u32 resLodMask = 0;
    resLodMask |= u32( 0u != surf.lods[ 0 ].meshletCount );
    resLodMask |= u32( 0u != surf.lods[ 1 ].meshletCount ) << 1;
    resLodMask |= u32( 0u != surf.lods[ 2 ].meshletCount ) << 2;
    resLodMask |= u32( 0u != surf.lods[ 3 ].meshletCount ) << 3;

    return resLodMask;
}

CONSTEXPR u64 MAX_VTX_PER_MLT	= 64;
CONSTEXPR u64 MAX_TRIS_PER_MLT	= 128;
CONSTEXPR u64 MLT_MAX_INDEX		= 1ull << 12;
// NOTE: this 2 level LOD scheme is inspired by https://x.com/zeuxcg/status/1810841187433205817

// NOTE: the payload will be LOCAL and laid as [ pos ][ attrs ][ idx ][ idxLOD1 ]
struct gpu_pkd_mlt
{
    pkd_fp32x3	aabbMin;
    pkd_fp32x3	aabbMax;
    u32         _word0;
    // offsetInBlob_8MB     : 21    // NOTE: always 4 bytes aligned; start wr to a parent's surface LOD start
    // vtxCountMinus1       : 6     // NOTE: minus 1 bc we hold in the range 1 - MAX_MLT_ smth _COUNT !!!
    // padding              : 5
    u32         _word1;
    // triCountMinus1       : 7
    // bitDepthX            : 5
    // bitDepthY            : 5
    // bitDepthZ            : 5
    // gridResInBits        : 5
};

struct gpu_mlt
{
    pkd_fp32x3	aabbMin;
    pkd_fp32x3	aabbMax;
    u32         offsetInBlob_8MB;
    u32         vtxCount;
    u32         triCount;
    u32         gridResInBits;
    pkd_u32x3   bitDepth;
};

inline gpu_pkd_mlt HtPackGpuMeshlet( gpu_mlt mlt )
{
    gpu_pkd_mlt pkdMlt = {
        mlt.aabbMin,
        mlt.aabbMax,
        ( mlt.offsetInBlob_8MB >> 2 ) | ( ( mlt.vtxCount - 1 ) << 21 ),
        ( mlt.triCount - 1 ) | ( mlt.bitDepth.x << 7 ) | ( mlt.bitDepth.y << 12 ) | ( mlt.bitDepth.z << 17 )
            | ( mlt.gridResInBits << 22 )
    };
    return pkdMlt;
}

inline gpu_mlt HtUnpackGpuMeshlet( gpu_pkd_mlt pkdMlt )
{
    gpu_mlt mlt = {
        pkdMlt.aabbMin,
        pkdMlt.aabbMax,
        ( pkdMlt._word0 & 0x1FFFFF ) << 2,
        ( ( pkdMlt._word0 >> 21 ) & 0x3F ) + 1,
        ( pkdMlt._word1 & 0x7F ) + 1,
        ( pkdMlt._word1 >> 22 ) & 0x1F,
        pkd_u32x3(
            ( pkdMlt._word1 >> 7 ) & 0x1F,
            ( pkdMlt._word1 >> 12 ) & 0x1F,
            ( pkdMlt._word1 >> 17 ) & 0x1F )
    };
    return mlt;
}

inline u32 HtGetMltPosStreamFirstByte_Rel( gpu_mlt mlt )
{
    return mlt.offsetInBlob_8MB;
}

inline u32 HtGetMltAttrStreamFirstByte_Rel( gpu_mlt mlt )
{
    u32 posBytes = ( ( mlt.bitDepth.x + mlt.bitDepth.y + mlt.bitDepth.z ) * mlt.vtxCount + 63 ) / 64 * 8;
    return mlt.offsetInBlob_8MB + posBytes;
}

inline u32 HtGetMltIdxBuffFirstByte_Rel( gpu_mlt mlt )
{
    u32 posBytes = ( ( mlt.bitDepth.x + mlt.bitDepth.y + mlt.bitDepth.z ) * mlt.vtxCount + 63 ) / 64 * 8;
    return mlt.offsetInBlob_8MB + posBytes + sizeof( oct16x2 ) * mlt.vtxCount;
}

STATIC_ASSERT( 32 == sizeof( gpu_pkd_mlt ), "Size mismatch!" );

struct dispatch_command
{
#if defined( __cplusplus ) && defined( __VK )
	VkDispatchIndirectCommand cmd;
#else
	u32 localSizeX;
	u32 localSizeY;
	u32 localSizeZ;
#endif
};

struct draw_meshlet_command
{
#if defined( __cplusplus ) && defined( __VK )
	VkDrawIndexedIndirectCommand cmd;
#else
	u32    indexCount;
	u32    instanceCount;
	u32    firstIndex;
	u32    vertexOffset;
	u32    firstInstance;
#endif
};

struct draw_instanced_indexed_indirect
{
#if defined( __cplusplus ) && defined( __VK )
	VkDrawIndexedIndirectCommand cmd;
#else
	u32    indexCount;
	u32    instanceCount;
	u32    firstIndex;
	u32    vertexOffset;
	u32    firstInstance;
#endif
};

struct downsample_info
{
	float2	invRes;
	u32		mips;
	u32		workGroupCount;
};

struct avg_luminance_info
{
	float minLogLum;
	float invLogLumRange;
	float dt;
};

struct dbg_vertex
{
	pkd_fp32x3 pos;
};

struct dbg_aabb_instance
{
	float4x4	toWorld; // NOTE: 4x4 so we can cram in the frustum transfrom too
	float4		color;
	pkd_fp32x3	minAabb;
	pkd_fp32x3	maxAabb;
};

struct luminance_histogram
{
	u32 finalLumSum;
	u32 finalTailValsCount;
};

struct visible_instance
{
    u32 surfFirstByteOffset_4GB;
	u32 instId : 28;
	u32 lodIdx : 4;
	u32 meshletCount;
};

struct meshlet_work_item
{
    u32 surfFirstByteOffset_4GB;
	u32 instId : 28;
	u32 lodIdx : 4;
	u32 mltIdSurfLocal;
};

struct culling_pass_params
{
    u64 visibleInstAddr;
    u64 visibleInstCounterAddr;
    u64 occludedInstAddr;
    u64 occludedInstCounterAddr;

    u64 mltToTestAddr;
    u64 mltToTestCounterAddr;

    u64 visibleMltAddr;
    u64 visibleMltCounterAddr;
    u64 occludedMltAddr;
    u64 occludedMltCounterAddr;

    u64 mltExpansionTriCounterAddr;
    u64 mergedMltIndexBuffAddr;

    u64 mltDrawsBuffAddr;

    u64 dispatchCmdsAddr;

    u64 lodReadbackBmpAddr;

    u32 isLatePass;
    u32 instCount;
    u32 instCullWorkGrX;

    u32 camIdx;
    u32 hizTexIdx;
    u32 hizSamplerIdx;

    // DBG
    u32 enableInstCull;
    u32 enableSurfLod;
    u32 enableMltCull;
};

struct vbuffer_params
{
	u64 mltDrawAddr;
	u32 camIdx;
};

struct depth_prepass_params
{
	u64 drawDataAddr;
	u32 camIdx;
};
struct meshlet_pass_params
{
    u64 drawDataAddr;
    u32 camIdx;
};

// NOTE: src and dst assumed to be the same dimensions, asserted on the host
struct vbuffer_dbg_draw_params
{
	u32x2	vbuffRes;
	u32 	srcIdx;
	u32 	dstIdx;
};

struct lambertian_clay_params
{
	u32x2	vbuffRes;
	u32		vbuffIdx; // NOTE: asserted in the renderer that they're eq size
	u32		dstIdx;
	u32		camIdx;
};

struct dbg_box_params
{
	u64 instBuffAddr;
	u64 vtxBuffAddr;
	u32 camIdx;
};

struct record_dbg_draw_params
{
	u64 gpuInstCountAddr;
	u64 dbgDrawCmdsAddr;
	u64 dbgDrawCountAddr;
	// TODO: use a dbg obj table or smth
	u32 indexCount;
	u32 firstIndex;
	u32 vertexOffset;
};

CONSTEXPR u32x2  MIP0_TILE_SIZE = { 32, 32 };

struct downsampler_params
{
	u32x2   srcResolution;
	u32x2	mip0Resolution;
	// u32x2 numWorkgroups; // NOTE: only for DX12-hlsl
	u32     mipCount;
	u32     reductionSamplerIdx;
	u32		srcSrvIdx;
	u32		dstMipsIdx[ 12 ];
	u32		atomicWgCounterIdx;
	u32     isMip0FromNonPot;
};

struct multi_pass_downsampler_params
{
	u32x2	srcSize;
	u32x2	dstSize;
	u32     reductionSamplerIdx;
	u32		pointSamplerIdx;
	u32     inImgIdx;
	u32     inImgLod;
	u32     outImgIdx;
	u32     isMip0FromNonPot;
};

struct indirect_dispatcher_params
{
    u64 dispatchCmdBuffAddr;
    u64 counterBufferAddr;
    u32 cullShaderWorkGrX;
};

struct draw_merged_init_params
{
    u64 drawIndirectCmdsAddr;
    u64 mltExpansionTriCounterAddr;
};

struct imgui_vertex
{
    float   x, y;
    float   u, v;
    u32     rgba8Unorm;
};

struct imgui_pass_args
{
    float2  scale;
    float2  translate;
    u64     vtxAddr;
    u32     texAtlasIdx;
    u32     samplerIdx;
};

struct global_data
{
	u64 geomDataAddr;
    // NOTE: ideally we'd not want to pay for all surfaces;
    // but this is simplest AND allows us to use BAKED node references
	u64 surfTableAddr;
	u64 instAddr;
    u64 viewsAddr;
    // TODO: fix this on the CPU size
    u64 padding0;
    u64 padding1;
    u64 padding2;
    u64 padding3;
};

STATIC_ASSERT( 64 == sizeof( global_data ), "" );

#endif // !HT_RENDERER_TYPES_H
