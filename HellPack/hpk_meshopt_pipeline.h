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
inline void MeshoptNormalizeAndReindexMesh(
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

    HT_ASSERT( std::size( pos ) == std::size( norm ) );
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

        if( ( r != i ) && ( ( texCoords[ r ].x != texCoords[ i ].x ) || ( texCoords[ r ].y != texCoords[ i ].y ) ) )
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
    u16		minTriangles	= 96;//MAX_TRIS_PER_MLT / 2;
    u16		maxTriangles	= MAX_TRIS_PER_MLT;
};

template<TRIVIAL_T T>
mlt_vtx_array<T> GetMeshletLocalAttrStream(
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

inline hpk_meshlet MeshoptSimplifyMeshlet(
    std::span<const pkd_fp32x3> pos,
    std::span<const pkd_fp32x3> norm,
    std::span<const u32>        mltVtx,
    std::span<const u8>         mltTris,
    float                       parentMeshLodErr
) {
    constexpr u32 mltLodOpts = meshopt_SimplifyLockBorder | meshopt_SimplifyErrorAbsolute | meshopt_SimplifyPermissive;

    mlt_vtx_array<pkd_fp32x3>   localPos	= GetMeshletLocalAttrStream( pos, mltVtx, 0, std::size( mltVtx ) );
    mlt_vtx_array<pkd_fp32x3>	localNorm   = GetMeshletLocalAttrStream( norm, mltVtx, 0, std::size( mltVtx ) );
    mlt_idx_array<u8>			localIdx	= mltTris;

    mlt_idx_array<u32>          mltTmpLod   = { ht_fill, MAX_TRIS_PER_MLT * 3, 0 };
    // NOTE: bc we can't have `simplify` run on u8
    mlt_idx_array<u32>          mltTmpIdx32 = { std::from_range, localIdx | std::views::transform( HtCastTo<u32> ) };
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
        .indices	= MOV( localIdx ),
        // NOTE: the "do we have an LOD level here" is decided through FLT_MAX == lodError
        .idxLod		= { std::from_range, mltTmpLod | std::views::transform( HtCastTo<u8> ) },
        .lodError	= ( std::size( mltTmpLod ) < std::size( localIdx ) ) ? parentMeshLodErr + lodError : FLT_MAX
    };
}

struct hpk_mlt_header
{
    u64 poolOffset  : 32    = 0;
    u64 encodedSz   : 16    = 0;
    u64 vtxCount    : 8     = 0;
    u64 triCount    : 8     = 0;
};

inline hpk_mlt MeshoptDecodeMeshlet( std::span<const u8> mltEncPayload, hpk_mlt_header mltHdr )
{
    u32 mltVtx[ MAX_VTX_PER_MLT ]       = {};
    u8  mltTris[ MAX_TRIS_PER_MLT * 3 ] = {};
    HT_ASSERT( !meshopt_decodeMeshlet( mltVtx, mltHdr.vtxCount, sizeof( mltVtx[ 0 ] ),
        mltTris, mltHdr.triCount, 3, &mltEncPayload[ mltHdr.poolOffset ],
        mltHdr.encodedSz ) );

    return {
        .vtxIds     = std::span( mltVtx, mltHdr.vtxCount ),
        .mltTris    = std::span( mltTris, mltHdr.triCount * 3 )
    };
}

HT_FORCEINLINE mlt_idx_array<u32> MeshoptDecodeIdxBuff( std::span<const u8> mltEncPayload, hpk_mlt_header mltHdr )
{
    hpk_mlt mlt = MeshoptDecodeMeshlet( mltEncPayload, mltHdr );
    return { std::from_range, ht::permuted_view( mlt.vtxIds, mlt.mltTris ) };
}

template<FP32X3_T POS_T>
inline void MeshoptClusterizeCompressed(
    std::span<const POS_T>          pos,
    std::span<const u32>            indices,
    meshlet_config                  cfg,
    u32                             globalVtxIdOffset,
    virtual_arena&                  tmpArena,
    virtual_array<hpk_mlt_header>&  hpkMltHdrs,
    virtual_array<u8>&              hpkMltPool
) {
    HT_ASSERT( ( cfg.maxVertices <= MAX_VTX_PER_MLT ) && ( cfg.maxTriangles <= MAX_TRIS_PER_MLT ) );

    auto    scopedArena     = scoped_arena{ tmpArena };

    u64     srcIdxCount     = std::size( indices );
    u64     maxMltCount     = meshopt_buildMeshletsBound( srcIdxCount, cfg.maxVertices, cfg.minTriangles );
    auto    meshlets        = borrowed_array<meshopt_Meshlet>{ scopedArena, maxMltCount };
    auto    mltVtx          = borrowed_array<u32>{ scopedArena, srcIdxCount };
    auto    mltTris         = borrowed_array<u8>{ scopedArena, srcIdxCount };

    meshlets.resize( meshopt_buildMeshletsSpatial( &meshlets[ 0 ], &mltVtx[ 0 ], &mltTris[ 0 ], &indices[ 0 ],
        srcIdxCount, ( const float* ) &pos[ 0 ], std::size( pos ), sizeof( pos[ 0 ] ),
        cfg.maxVertices, cfg.minTriangles, cfg.maxTriangles, cfg.fillWeight ) );

    for( u32& vtxId : mltVtx ) { vtxId += globalVtxIdOffset; }

    u8 scratchPad[ 2 * KB ] = {};
    HT_ASSERT( meshopt_encodeMeshletBound( cfg.maxVertices, cfg.maxTriangles ) <= std::size( scratchPad ) );
    for( const meshopt_Meshlet& meshoptMlt : meshlets )
    {
        u32* pMltVtx    = &mltVtx[ meshoptMlt.vertex_offset ];
        u8*  pMltTris   = &mltTris[ meshoptMlt.triangle_offset ];
        meshopt_optimizeMeshlet( pMltVtx, pMltTris, meshoptMlt.triangle_count, meshoptMlt.vertex_count );

        u64 encodedSz   = meshopt_encodeMeshlet( &scratchPad[ 0 ], std::size( scratchPad ),
            pMltVtx, meshoptMlt.vertex_count, pMltTris, meshoptMlt.triangle_count );
        HT_ASSERT( encodedSz );
        std::span data  = hpkMltPool.append_range( std::span{ scratchPad }.subspan( 0, encodedSz ) );

        hpkMltHdrs.push_back( {
            .poolOffset = ( u64 ) ( &data[ 0 ] - &hpkMltPool[ 0 ] ),
            .encodedSz  = encodedSz,
            .vtxCount   = meshoptMlt.vertex_count,
            .triCount   = meshoptMlt.triangle_count
        } );
    }
}

constexpr u64   MIN_MLT_COUNT_FOR_LOD_STEP  = 4;
constexpr float MAX_LOD_STEP_IDX_RATIO      = 0.85f;
constexpr float LOD_CUTOFF_ANGLE_RATIO      = ht::to_rads( 4.0f / 60.0f ); // NOTE: 1 / 60 is the actual human acuity

struct hpk_meshop_simplification
{
    std::span<u32>  idxBuff = {};
    float           error   = 0.0f;
};

inline hpk_meshop_simplification MeshoptSimplifyMeshSparse(
    std::span<const pkd_fp32x3> pos,
    std::span<const pkd_fp32x3> normals,
    std::span<const u32>        srcIdxBuff,
    float                       simplificationRatio,
    virtual_arena&              vrtArena
) {
    constexpr u32 meshLodOpts = meshopt_SimplifyErrorAbsolute | meshopt_SimplifyPermissive
                                        | meshopt_SimplifyPrune | meshopt_SimplifyLockBorder | meshopt_SimplifySparse;

    u64         targetIdxCount  = u64( simplificationRatio * ( float ) std::size( srcIdxBuff ) );
    std::span   lod             = ArenaNewArray<u32>( vrtArena, std::size( srcIdxBuff ) );
    float       lodError        = 0.0f;

    lod = lod.subspan( 0, meshopt_simplifyWithAttributes( &lod[ 0 ], &srcIdxBuff[ 0 ],
        std::size( srcIdxBuff ), &pos[ 0 ].x, std::size( pos ),
        sizeof( pos[ 0 ] ), &normals[ 0 ].x,
        sizeof( normals[ 0 ] ), HPK_MESHOPT_ATTR_WEIGHTS,
        std::size( HPK_MESHOPT_ATTR_WEIGHTS ), nullptr, //&locks[ 0 ],
        targetIdxCount, FLT_MAX, meshLodOpts, &lodError ) );

    return { .idxBuff = lod, .error = lodError };
}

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

        std::span mltsOut = ArenaNewArray<hpk_meshlet>( outArena, std::size( meshlets ) );
        for( auto[ meshopMlt, outMlt ] : std::views::zip( meshlets, mltsOut ) )
        {
            meshopt_optimizeMeshlet( &mltVtx[ meshopMlt.vertex_offset ], &mltTris[ meshopMlt.triangle_offset ],
                meshopMlt.triangle_count, meshopMlt.vertex_count );
           outMlt = MeshoptSimplifyMeshlet( pos, normals,
               std::span<const u32>{ &mltVtx[ meshopMlt.vertex_offset ], meshopMlt.vertex_count },
               std::span<const u8>{ &mltTris[ meshopMlt.triangle_offset ], meshopMlt.triangle_count * 3 },
               parentMeshError );
        }

        lodLevels.emplace_back( mltsOut, parentMeshError );

        float viewErrAtLodMeters = LOD_CUTOFF_ANGLE_RATIO * MIN_GRID_CELL_DIM_IN_METERS * float( lodIdx + 1 );

        const bool stopLodChain = ( viewErrAtLodMeters >= ( 2.0f * meshRadiusInMeters ) ) // NOTE: we need diameter !
            || ( std::size( mltsOut ) <= MIN_MLT_COUNT_FOR_LOD_STEP )
            || ( ( MAX_LOD_LEVELS_COUNT - 1 ) == lodIdx );

        if( stopLodChain ) break;

        u64 targetIdxCount = u64( simplificationRatio * ( float ) srcIdxCount );

        auto lod = borrowed_array<u32>{ scratch, srcIdxCount };
        float lodError = 0.0f;
        lod.resize( meshopt_simplifyWithAttributes( &lod[ 0 ], &srcIdxBuff[ 0 ],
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