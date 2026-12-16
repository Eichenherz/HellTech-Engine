#pragma once

#ifndef HELLTECH_HP_TYPES_INTERNAL_H
#define HELLTECH_HP_TYPES_INTERNAL_H

#include <ht_core_types.h>
#include <ht_vec_types.h>

#include <ht_fixed_string.h>

#include <ankerl/unordered_dense.h>

#include "ht_renderer_types.h"

using hpk_mesh_name = fixed_string<128>;

enum class raw_mesh_topology_t : u32
{
    INVALID = 0,
    MESH,
    POINTS
};

struct raw_mesh
{
    // NOTE: either vec or pkd_ types would be fine but since we're not exactly doing math we're opting for the latter
    borrowed_array<pkd_fp32x3>  pos     = {};
    borrowed_array<pkd_fp32x3>  norm    = {};
    borrowed_array<u32>         idx     = {};
    float3                      aabbMin = {};
    float3                      aabbMax = {};
    u64                         hashed  = 0;
    raw_mesh_topology_t         topo    = {};
};

enum class image_channels_t : u8
{
	UNKNOWN = 0,
	R = 1,
	RG = 2,
	RGB = 3,
	RGBA = 4
};

enum class image_bit_depth_t : u8
{
	UNKNOWN = 0,
	B8  = 8,
	B16 = 16,
	B32 = 32
};

enum class image_pixel_type : u8
{
	UNKNOWN = 0,
	UBYTE,
	USHORT,
	FLOAT32
};

struct image_metadata
{
	u16					width;
	u16					height;
	image_channels_t	component;
	image_bit_depth_t	bits;
	image_pixel_type	pixelType;
};

struct raw_image_view
{
	std::span<const u8> data;
	image_metadata		metadata;
};

struct raw_material_info
{
    fixed_string<512>   name;

	float4		        baseColFactor;
	float		        metallicFactor;
	float		        roughnessFactor;
	float		        alphaCutoff;
	pkd_fp32x3	        emissiveFactor;

	u16 		        baseColorIdx;
	u16 		        metallicRoughnessIdx;
	u16 		        normalIdx;
	u16 		        occlusionIdx;
	u16 		        emissiveIdx;
	u16 		        samplerIdx;

	alpha_mode	        alphaMode;
};

struct packed_trs;

struct raw_node
{
    hpk_mesh_name   name        = {};
	trs_t	        toWorld     = {};
    float3          aabbCenter  = {};
    float3          aabbExtent  = {};
	u64			    meshHash    = 0;
};

template<TRIVIAL_T T>
struct ankerl_hash_as_bytes
{
	// NOTE: tells Ankerl to not mix the hash
	using is_avalanching = void;

	u64 operator()( const T& n ) const
	{
		return ankerl::unordered_dense::hash<std::string_view>{}( std::string_view{ ( const char* ) &n, sizeof( n ) } );
	}
};

constexpr bool operator==( const packed_trs& a, const packed_trs& b )
{
    return ht::all( a.t == b.t ) && ht::all( a.r == b.r ) && ht::all( a.s == b.s );
}
constexpr bool operator==( const raw_node& a, const raw_node& b )
{
    return ( a.meshHash == b.meshHash ) && ( a.toWorld == b.toWorld );
}

template<> struct ankerl::unordered_dense::hash<raw_node> : ankerl_hash_as_bytes<raw_node> {};

constexpr u64   MIN_MLT_COUNT_FOR_LOD_STEP  = 4;
constexpr float MAX_LOD_STEP_IDX_RATIO      = 0.85f;
constexpr float LOD_CUTOFF_ANGLE_RATIO      = ht::to_rads( 4.0f / 60.0f ); // NOTE: 1 / 60 is the actual human acuity
constexpr float LOD_MESH_LEVEL_RATIO        = 0.25f;
constexpr u64   LODS_PER_MESHLET            = 2; // NOTE: includes the src/lod0

inline u64 HpkHashMeshKey( const hpk_mesh_name& key )
{
    return ankerl::unordered_dense::hash<std::string_view>{}( key );
}

inline i16x4 HpkBinToHierarchicalGridCell( float3 worldPos, float radius )
{
    constexpr u32 SEC_LOG2 = std::countr_zero( MIN_GRID_CELL_DIM_IN_METERS );

    u32     gridMip     = Log2Ceil( u32( 2.0f * radius ) >> SEC_LOG2 );
    // NOTE: bc we've exported from gLTF .xz is the `ground` plane
    float3  floorPos    = ht::floor( worldPos ); // NOTE: floor for negative numbers

    // NOTE: + 0.5f bc of the int16 range [-32768, 32767 ] is centered on -0.5f
    HT_ASSERT( ht::all( ht::abs( floorPos + 0.5f ) <= INT16_MAX + 0.5f ) );

    i16x3   cell      = ht::vec_cast<i16x3>( floorPos ) >> i32( SEC_LOG2 + gridMip );

    return { cell.x, cell.y, cell.z, ( i16 ) gridMip };
}

// TODO: might need to add MORE stuff for instanced/animated
struct hpk_surf_node
{
    static constexpr u64 NUM_LODS = MAX_LOD_LEVELS_COUNT;

    trs_t   xform       = {};
    float3  aabbMin     = {};
    float3  aabbMax     = {};
    float3  lod3Errors  = {}; // NOTE: lod0's err is always zero so we don't store it
    inline_array<hpk_lod_desc, NUM_LODS> surfLODs = {};
};

#endif // !HELLTECH_HP_TYPES_INTERNAL_H
