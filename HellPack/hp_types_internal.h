#pragma once

#ifndef HELLTECH_HP_TYPES_INTERNAL_H
#define HELLTECH_HP_TYPES_INTERNAL_H

#include <ht_core_types.h>
#include <ht_vec_types.h>
#include <../HtLib/ht_renderer_types.h>

#include <ht_fixed_string.h>

#include <ankerl/unordered_dense.h>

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

struct aabb_fp32x2
{
    float3 min;
    float3 max;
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

template<TRIVIAL_T T>
using mlt_attr_vector = inline_array<T, MAX_VTX_PER_MLT>;

template<TRIVIAL_T T>
using mlt_idx_vector = inline_array<T, MAX_TRIS_PER_MLT * 3>;

struct hpk_mlt_desc
{
    inline_array<u32, MAX_VTX_PER_MLT>      vtxIds  = {};
    inline_array<u8, MAX_TRIS_PER_MLT * 3>  mltTris = {};
    float3                                  aabbMin = {};
    float3                                  aabbMax = {};
};

struct hpk_raw_mlt_header
{
    pkd_fp32x3  aabbMin                 = {};
    pkd_fp32x3  aabbMax                 = {};
    u32         offsetInBytes           = 0;
    u32         fp32x3_AttrSz   : 6     = 0;
    u32         numAttributes   : 6     = 0;
    u32         u8_IndicesSz    : 7     = 0;
    u32         padding         : 13    = 0;
};

struct hpk_surf
{
    pkd_fp32x3  aabbMin     = {};
    pkd_fp32x3  aabbMax     = {};
    u32         firstMlt    = 0;
    u32         mltCount    = 0;
};

struct hpk_meshlet2
{
    mlt_attr_vector<pkd_fp32x3>	pos		    = {};
    mlt_attr_vector<pkd_fp32x3>	norm	    = {};
    mlt_idx_vector<u8>		    indices	    = {};
    mlt_idx_vector<u8>		    idxLod	    = {};
    float					    lodError    = FLT_MAX;
    u16 					    vtxCount    = 0;
    u16                         padding     = 0;
};


constexpr float LOD_MESH_LEVEL_RATIO = 0.25f;
constexpr u64   LODS_PER_MESHLET = 2; // NOTE: includes the src/lod0

struct hpk_meshlets_w_lod
{
    std::span<hpk_meshlet2>	meshlets        = {};
    float					meshLevelError  = FLT_MAX;
};

inline u64 HpkHashMeshKey( const hpk_mesh_name& key )
{
    return ankerl::unordered_dense::hash<std::string_view>{}( key );
}

inline i16x4 HpkBinToHierarchicalGridSector( float3 worldPos, float radius )
{
    constexpr u32 SEC_LOG2 = std::countr_zero( MIN_GRID_SECTOR_DIM_IN_METERS );

    u32     gridMip     = Log2Ceil( u32( 2.0f * radius ) >> SEC_LOG2 );
    // NOTE: bc we've exported from gLTF we need to pick .xz
    float2  floorPos    = ht::floor( worldPos ).xz; // NOTE: floor for negative numbers

    // NOTE: + 0.5f bc of the int16 range [-32768, 32767 ] is centered on -0.5f
    HT_ASSERT( ht::all( ht::abs( floorPos + 0.5f ) <= INT16_MAX + 0.5f ) );

    i16x2   sector      = ht::vec_cast<i16x2>( floorPos ) >> i32( SEC_LOG2 + gridMip );

    return { sector.x, sector.y, ( i16 ) gridMip, 0 }; // NOTE: top bits zero to guarantee the key correctness
}

#endif // !HELLTECH_HP_TYPES_INTERNAL_H
