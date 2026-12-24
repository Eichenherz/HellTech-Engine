#pragma once

#ifndef ENGINE_TYPES_H
#define ENGINE_TYPES_H

#include <ht_core_types.h>
#include <ht_vec_types.h>
#include <hell_pack.h>
#include <ht_renderer_types.h>

#include <ht_fixed_string.h>
#include <ht_array.h>
#include <ht_math.h>

#include <ht_slot_array.h>

// CONVENTIONS -----------------------------------------------------------------
// -----------------------------------------------------------------------------
// WORLD BASIS
// NOTE: gltf world coord frame: RH, +X right( -X left ), +Y up, -Z forward
constexpr float3 WORLD_FWD	= { 0.0f,  0.0f, -1.0f };
constexpr float3 WORLD_LEFT = { -1.0f, 0.0f,  0.0f };
constexpr float3 WORLD_UP	= { 0.0f,  1.0f,  0.0f };

constexpr bool IS_WORLD_RH = ht::all( ht::cross( WORLD_FWD, WORLD_LEFT ) == WORLD_UP );
static_assert( IS_WORLD_RH, "Current convention is RH !!! But basis doesn't match" );
// -----------------------------------------------------------------------------


struct renderer_dbg_flags
{
	u64 vBuffPixelHash  : 1 = false;
	u64 vBuffMeshletId  : 1 = false;
	u64 freezeMainView  : 1 = false;
	u64 dbgDraw         : 1 = false;
	u64 drawXRayMode    : 1 = false;
	u64 toggleInstCull  : 1 = true;
	u64 toggleMltCull   : 1 = true;
	u64 toggleSurfLOD   : 1 = true;
	u64 toggleMltLOD    : 1 = true;
    u64 unused          : 55 = 0;
};

struct ht_pipeline_stats
{
    static constexpr u64 INVALID_QUERY = ~0ull;

	fixed_string<64>	name;
	u64 				inputAssemblyVtxNum			= INVALID_QUERY;
	u64 				inputAssemblyPrimitiveNum	= INVALID_QUERY;
	u64 				vsInvocationNum				= INVALID_QUERY;
	u64 				clipInvocationNum			= INVALID_QUERY;
	u64 				clipPrimitiveNum			= INVALID_QUERY;
	u64 				psInvocationCount			= INVALID_QUERY;
	u64 				csInvocationCount			= INVALID_QUERY;
};

struct ht_timed_zone
{
	fixed_string<64>	name    = {};
	float				timeMs  = 0.0f;
};

struct gpu_data
{
	borrowed_array<ht_timed_zone>&		timedZones;
	borrowed_array<ht_pipeline_stats>&  pipelinesStats;
};

// TODO: move this
#include <offsetAllocator.hpp>
using offset_alloc_t = OffsetAllocator::Allocation;

using ht_lod_alloc_t = offset_alloc_t;


struct ht_surf_alloc
{
    ht_lod_alloc_t    hLodAllocs[ MAX_LOD_LEVELS_COUNT ] = {};
};

using HSURF32 = soa_slot_array<ht_surf_alloc, gpu_pkd_surface>::hndl_t;

struct surf_upload_req
{
    gpu_pkd_surface htSurf  = {};
    u64             surfIdx = 0;
    ht_surf_alloc   hAlloc  = {};
};

struct dma_req
{
    u64 srcFirstByte    : 32 = 0;
    u64 dstFirstByte    : 32 = 0;
    u64 compSize        : 32 = 0;
    u64 rawSize         : 32 = 0;
};

struct frame_data
{
    std::span<const view_data>		    views           = {};
    std::span<const gpu_instance>	    instances       = {};
    std::span<const gpu_pkd_surface>    gpuPkdSurfaces  = {};
    float4x4						    frustMatrix     = {};
    float                               elapsedSeconds  = {};
    renderer_dbg_flags				    dbgDrawFlags    = {};
};

#endif // !ENGINE_TYPES_H

