#pragma once

#ifndef HPK_MESHOPT_PIPELINE_H
#define HPK_MESHOPT_PIPELINE_H

#include <ht_core_types.h>
#include <ht_vec_types.h>
#include <meshoptimizer.h>

#include <ranges>
#include <span>
#include <vector>

#include <ht_mem_arena.h>
#include <ht_array.h>
#include <ht_math.h>
#include <range_utils.h>

#include <hell_pack.h>

#include "hp_types_internal.h"

inline meshopt_Stream MeshoptMakeStream( const CONTIGUOUS_RANGE_T auto& range )
{
    HT_ASSERT( std::size( range ) );
    return { .data = &range[ 0 ], .size = sizeof( range[ 0 ] ), .stride = sizeof( range[ 0 ] ) };
}

inline void MeshoptRemapAttrBuffInplace( CONTIGUOUS_RANGE_T auto& attrRange, u64 attrElemCount, std::span<const u32> remap )
{
    HT_ASSERT( std::size( attrRange ) );
    HT_ASSERT( ( attrElemCount <= std::size( attrRange ) ) && ( attrElemCount <= std::size( remap ) ) );
    meshopt_remapVertexBuffer( &attrRange[ 0 ],&attrRange[ 0 ], attrElemCount, sizeof( attrRange[ 0 ] ), &remap[ 0 ] );
}

// NOTE: either vec or pkd_ types would be fine but since we're not exactly doing math we're opting for the latter
inline borrowed_array<pkd_fp32x3> MeshoptMakeNormalsBuffer(
    std::span<const pkd_fp32x3> pos,
    std::span<const u32>    idxBuff,
    virtual_arena&          arena
) {
    auto normals = borrowed_array<pkd_fp32x3>{ arena, std::size( idxBuff ) };

    meshopt_generateNormals( &normals[ 0 ].x, &idxBuff[ 0 ], std::size( idxBuff ), &pos[ 0 ].x,
        std::size( pos ), sizeof( pos[ 0 ] ), 1.0f /* 1 rad ~= 60 deg */ );

    return normals;
}

// NOTE: no cache optimization, buildMeshlets doesn't need it ( only buildMeshletsScan does )
// NOTE: no fetch optimization meshlets emit their own contiguous vertex slices into the global VB,
// which already gives optimal fetch locality
// TODO: maybe use a different arena ????
inline void MeshoptReindexAndOptimizeMesh(
    borrowed_array<pkd_fp32x3>& pos,
    borrowed_array<u32>&        idx,
    borrowed_array<pkd_fp32x3>& norm,
    virtual_arena&              virtualArena
) {
    HT_ASSERT( std::size( pos ) );

    if( !std::size( idx ) )
    {
        idx = borrowed_array<u32>{ virtualArena, std::from_range,
            std::views::iota( 0u, ( u32 ) std::size( pos ) ) };
    }
    if( !std::size( norm ) )
    {
        norm    = MeshoptMakeNormalsBuffer( pos, idx, virtualArena );
        pos     = borrowed_array<pkd_fp32x3>{ virtualArena, std::from_range,
                    idx | std::views::transform( [ &pos ]( u32 i ) { return pos[ i ]; } ) };
        idx     = borrowed_array<u32>{ virtualArena, std::from_range,
                    std::views::iota( 0u, ( u32 ) std::size( norm ) ) };
    }

    auto scopedArena = scoped_arena{ virtualArena };

    meshopt_Stream attrStreams[] = {
        MeshoptMakeStream( pos ),
        MeshoptMakeStream( norm ),
        //MeshoptMakeStream( tans ),
        //MeshoptMakeStream( uvs )
    };

    auto    remap       = borrowed_array<u32>{ scopedArena, std::size( pos ) };
    u64     newVtxCount = meshopt_generateVertexRemapMulti( &remap[ 0 ], &idx[ 0 ], std::size( idx ),
        std::size( pos ), attrStreams, std::size( attrStreams ) );

    HT_ASSERT( newVtxCount <= std::size( pos ) );
    meshopt_remapIndexBuffer( &idx[ 0 ], &idx[ 0 ], std::size( idx ), &remap[ 0 ] );

    MeshoptRemapAttrBuffInplace( pos, std::size( pos ), remap );
    MeshoptRemapAttrBuffInplace( norm, std::size( pos ), remap );
    //MeshoptRemapAttributeBufferInplace( tans, std::size( pos ), remap );
    //MeshoptRemapAttributeBufferInplace( uvs, std::size( pos ), remap );

    pos.resize( newVtxCount );
    norm.resize( newVtxCount );
    //tans.resize( newVtxCount );
    //uvs.resize( newVtxCount );
}

inline std::vector<u8>
MeshoptGenerateVtxUVLocksFromSimplification(
    u32						vtxCount,
    std::span<const u32>	remap,
    std::span<const float2> texCoords
) {
    HT_ASSERT( ( vtxCount <= std::size( remap ) ) && ( vtxCount <= std::size( texCoords ) ) );

    std::vector<u8> locks( vtxCount, 0 );
    for( u32 i = 0; i < vtxCount; ++i )
    {
        u32 r = remap[ i ];

        if( r != i && ( ( texCoords[ r ].x != texCoords[ i ].x ) || ( texCoords[ r ].y != texCoords[ i ].y ) ) )
        {
            locks[ i ] |= meshopt_SimplifyVertex_Protect;
        }
    }

    return locks;
}

struct meshlet_config
{
    float	fillWeight		= 0.5f;
    u16		maxVertices		= MAX_VTX_PER_MLT;
    u16		minTriangles	= MAX_TRIS_PER_MLT / 4;
    u16		maxTriangles	= MAX_TRIS_PER_MLT;
};

template<TRIVIAL_T T>
mlt_attr_vector<T> GetMeshletLocalAttrStream(
	std::span<const T>		meshAttrStream,
	std::span<const u32>	mltVtx,
	u64						mltVtxOffset,
	u64						mltVtxCount
){
	return { std::from_range, mltVtx.subspan( mltVtxOffset, mltVtxCount )
		| std::views::transform( [ meshAttrStream ]( u32 vi ) { return meshAttrStream[ vi ]; } ) };
}

constexpr float HPK_MESHOPT_NORMAL_WEIGHT   = 0.9f;
constexpr float HPK_MESHOPT_ATTR_WEIGHTS[]  = {
    HPK_MESHOPT_NORMAL_WEIGHT, HPK_MESHOPT_NORMAL_WEIGHT, HPK_MESHOPT_NORMAL_WEIGHT
};

inline hpk_meshlet2 MeshoptSimplifyMeshlet(
    const meshopt_Meshlet&      mlt,
    std::span<u32>              mltVtx,
    std::span<u8>               mltTris,
    std::span<const pkd_fp32x3> pos,
    std::span<const pkd_fp32x3> norm,
    float                       parentMeshLodErr
) {
    constexpr u32 mltLodOpts = meshopt_SimplifyLockBorder | meshopt_SimplifyErrorAbsolute | meshopt_SimplifyPermissive;

    HT_ASSERT( ( mlt.vertex_count <= u32( MAX_VTX_PER_MLT ) )
        && ( mlt.triangle_count <= u32( MAX_TRIS_PER_MLT ) ) );

    meshopt_optimizeMeshlet( &mltVtx[ mlt.vertex_offset ], &mltTris[ mlt.triangle_offset ], mlt.triangle_count, mlt.vertex_count );

    mlt_attr_vector<pkd_fp32x3>	localPos	= GetMeshletLocalAttrStream( pos, mltVtx, mlt.vertex_offset, mlt.vertex_count );
    mlt_attr_vector<pkd_fp32x3>	localNorm   = GetMeshletLocalAttrStream( norm, mltVtx, mlt.vertex_offset, mlt.vertex_count );
    //mlt_attr_vector<float2>	localUVs		= GetMeshletLocalAttrStream( uvs, mltVtx, m.vertex_offset, m.vertex_count );
    mlt_idx_vector<u8>			localIdx	= std::span{ &mltTris[ mlt.triangle_offset ], mlt.triangle_count * 3 };

    mlt_idx_vector<u32>         mltTmpLod   = { ht_fill, MAX_TRIS_PER_MLT * 3, 0 };
    // NOTE: bc we can't have simplify on u8
    mlt_idx_vector<u32>         mltTmpIdx32 = { std::from_range, localIdx | std::views::transform( HtCastTo<u32> ) };
    float                       lodError    = 0.0f;

    // NOTE: for mesh-shaders it might be worth it to reorder LOD1's vertices/ triangles to come first in the buffer
    mltTmpLod.resize( meshopt_simplifyWithAttributes( &mltTmpLod[ 0 ], &mltTmpIdx32[ 0 ],
        std::size( localIdx ), &localPos[ 0 ].x, std::size( localPos ),
        sizeof( localPos[ 0 ] ), &localNorm[ 0 ].x,
        sizeof( localNorm[ 0 ] ), HPK_MESHOPT_ATTR_WEIGHTS,
        std::size( HPK_MESHOPT_ATTR_WEIGHTS ), nullptr,
        u64( ( float ) std::size( localIdx ) * 0.5f ), FLT_MAX, mltLodOpts, &lodError ) );

    return {
        .pos		= MOV( localPos ),
        .norm		= MOV( localNorm ),
        //.tan		= GetMeshletLocalAttrStream( tan, mltVtx, m.vertex_offset, m.vertex_count ),
        //.uvs		= MOV( localUVs ),
        .indices	= MOV( localIdx ),
        // NOTE: the "do we have an LOD level here" is decided through FLT_MAX == lodError
        .idxLod		= { std::from_range, mltTmpLod | std::views::transform( HtCastTo<u8> ) },
        .lodError	= ( std::size( mltTmpLod ) < std::size( localIdx ) ) ? parentMeshLodErr + lodError : FLT_MAX,
        .vtxCount	= ( u16 ) mlt.vertex_count
    };
}

inline void MeshoptClusterize(
    std::span<const pkd_fp32x3>             pos,
    std::span<const pkd_fp32x3>             normals,
    std::span<const u32>	                indices,
    meshlet_config			                cfg,
    const trs_t&                            parentNodeXform,
    virtual_arena&                          tmpArena,
    virtual_array<hpk_raw_meshlet_header>&  rawMltHeaders,
    virtual_array<u8>&                      rawMltPayload
) {
    scoped_arena scratch = { tmpArena };

    const u64   srcIdxCount   = std::size( indices );
    const u64   maxMltCount   = meshopt_buildMeshletsBound( srcIdxCount, cfg.maxVertices, cfg.minTriangles );
    auto        meshlets      = borrowed_array<meshopt_Meshlet>{ scratch, maxMltCount };
    auto        mltVtx        = borrowed_array<u32>{ scratch, srcIdxCount };
    auto        mltTris       = borrowed_array<u8>{ scratch, srcIdxCount };

    meshlets.resize( meshopt_buildMeshletsSpatial( &meshlets[ 0 ], &mltVtx[ 0 ], &mltTris[ 0 ], &indices[ 0 ],
        srcIdxCount, &pos[ 0 ].x, std::size( pos ), sizeof( pos[ 0 ] ),
        cfg.maxVertices, cfg.minTriangles, cfg.maxTriangles, cfg.fillWeight ) );

    for( meshopt_Meshlet meshoptMlt : meshlets )
    {
        meshopt_optimizeMeshlet( &mltVtx[ meshoptMlt.vertex_offset ], &mltTris[ meshoptMlt.triangle_offset ],
            meshoptMlt.triangle_count, meshoptMlt.vertex_count );

        mlt_attr_vector<pkd_fp32x3> localPosBuff = GetMeshletLocalAttrStream( pos, mltVtx,
            meshoptMlt.vertex_offset, meshoptMlt.vertex_count );
        mlt_attr_vector<pkd_fp32x3> localNormBuff = GetMeshletLocalAttrStream( normals, mltVtx,
            meshoptMlt.vertex_offset, meshoptMlt.vertex_count );

        HT_ASSERT( std::size( localPosBuff ) == std::size( localNormBuff ) );

        mlt_idx_vector<u8> localIdxBuff = std::span{ &mltTris[ meshoptMlt.triangle_offset ], meshoptMlt.triangle_count * 3 };

        for( pkd_fp32x3& pos : localPosBuff )
        {
            pos = parentNodeXform.t + ht::vec_rot( float3( pos ) * parentNodeXform.s, parentNodeXform.r );
        }

        for( pkd_fp32x3& norm : localNormBuff )
        {
            norm = pkd_fp32x3( ht::normalize( ht::vec_rot( norm, parentNodeXform.r ) ) );
        }

        auto[ aabbMin, aabbMax ] = ComputeAabb( localPosBuff );

        u64 buffOffset = &( rawMltPayload.append_range( AsBytes( localPosBuff ) )[ 0 ] ) - &rawMltPayload[ 0 ];
        rawMltPayload.append_range( AsBytes( localNormBuff ) );
        rawMltPayload.append_range( localIdxBuff );

        rawMltHeaders.push_back( {
            .aabbMin        = aabbMin,
            .aabbMax        = aabbMax,
            .offsetInBytes  = ( u32 ) buffOffset,
            .fp32x3_AttrSz  = ( u32 ) std::size( localPosBuff ),
            .numAttributes  = 2,
            .u8_IndicesSz   = ( u32 ) std::size( localIdxBuff )
        } );
    }
}

constexpr u64   MIN_MLT_COUNT_FOR_LOD_STEP  = 4;
constexpr float MAX_LOD_STEP_IDX_RATIO      = 0.85f;
constexpr float LOD_CUTOFF_ANGLE_RATIO      = ht::to_rads( 4.0f / 60.0f ); // NOTE: 1 / 60 is the actual human acuity
// TODO: if we get meshlet weirdness we'd prolly need to protect some attrs during simplification
inline inline_array<hpk_meshlets_w_lod, MAX_LOD_LEVELS_COUNT> MeshoptMakeHpkMeshletsWithLodChain(
	std::span<const pkd_fp32x3> pos,
	std::span<const pkd_fp32x3> normals,
	std::span<const u32>	    indices,
	float					    simplificationRatio,
	float                       meshRadiusInMeters,
	meshlet_config			    cfg,
	virtual_arena&              outArena,
	virtual_arena&              tmpArena
) {
    HT_ASSERT( &outArena != &tmpArena );

    constexpr u32 meshLodOpts = meshopt_SimplifyErrorAbsolute | meshopt_SimplifyPermissive
                                        | meshopt_SimplifyPrune | meshopt_SimplifyLockBorder;

    scoped_arena scratch = { tmpArena };

    inline_array<hpk_meshlets_w_lod, MAX_LOD_LEVELS_COUNT> lodLevels = {};

    std::span<const u32>    srcIdxBuff      = indices;
    float                   parentMeshError = 0.0f;
    for( u64 lodIdx = 0; lodIdx < MAX_LOD_LEVELS_COUNT; ++lodIdx )
    {
        const u64   srcIdxCount   = std::size( srcIdxBuff );
        const u64   maxMltCount   = meshopt_buildMeshletsBound( srcIdxCount, cfg.maxVertices, cfg.minTriangles );
        auto        meshlets      = borrowed_array<meshopt_Meshlet>{ scratch, maxMltCount };
        auto        mltVtx        = borrowed_array<u32>{ scratch, srcIdxCount };
        auto        mltTris       = borrowed_array<u8>{ scratch, srcIdxCount };

        meshlets.resize( meshopt_buildMeshletsSpatial( &meshlets[ 0 ], &mltVtx[ 0 ], &mltTris[ 0 ], &srcIdxBuff[ 0 ],
            srcIdxCount, &pos[ 0 ].x, std::size( pos ), sizeof( pos[ 0 ] ),
            cfg.maxVertices, cfg.minTriangles, cfg.maxTriangles, cfg.fillWeight ) );

        HT_ASSERT( std::size( meshlets ) < MAX_MESHLETS_PER_MESH );

        std::span mltsOut = ArenaNewArray<hpk_meshlet2>( outArena, std::size( meshlets ) );
        for( auto[ meshopMlt, outMlt ] : std::views::zip( meshlets, mltsOut ) )
        {
           outMlt = MeshoptSimplifyMeshlet( meshopMlt, mltVtx, mltTris, pos, normals, parentMeshError );
        }

        lodLevels.emplace_back( mltsOut, parentMeshError );

        float viewErrAtLodMeters = LOD_CUTOFF_ANGLE_RATIO * MIN_GRID_SECTOR_DIM_IN_METERS * float( lodIdx + 1 );

        const bool stopLodChain = ( viewErrAtLodMeters >= ( 2.0f * meshRadiusInMeters ) ) // NOTE: we need diameter !
            || ( std::size( mltsOut ) <= MIN_MLT_COUNT_FOR_LOD_STEP )
            || ( ( MAX_LOD_LEVELS_COUNT - 1 ) == lodIdx );

        if( stopLodChain ) break;

        u64 targetIdxCount = u64( simplificationRatio * ( float ) srcIdxCount );

        auto lod = borrowed_array<u32>{ scratch, srcIdxCount };
        float lodError = 0.0f;
        lod.resize( meshopt_simplifyWithAttributes( &lod[ 0 ], std::data( srcIdxBuff ),
            srcIdxCount, &pos[ 0 ].x, std::size( pos ),
            sizeof( pos[ 0 ] ), &normals[ 0 ].x,
            sizeof( normals[ 0 ] ), HPK_MESHOPT_ATTR_WEIGHTS,
            std::size( HPK_MESHOPT_ATTR_WEIGHTS ), nullptr, //&locks[ 0 ],
            targetIdxCount, FLT_MAX, meshLodOpts, &lodError ) );

        // TODO: we might want to use a diff simplification procedure
        if( float( std::size( lod ) ) / float( srcIdxCount ) >= MAX_LOD_STEP_IDX_RATIO
            || 0 == std::size( lod ) ) break;

        srcIdxBuff       = lod;
        parentMeshError += lodError;
    }

	return lodLevels;
}

#endif //!HPK_MESHOPT_PIPELINE_H