#pragma once

#ifndef HELLTECH_HPK_BVH_H
#define HELLTECH_HPK_BVH_H

#include <ht_core_types.h>
#include <ht_vec_types.h>

#include <span>

#include <ht_array.h>
#include <ht_error.h>
#include <ht_mem_arena.h>

#include "hp_types_internal.h"

// NOTE: inspired by https://madmann91.github.io/2021/05/05/ploc-revisited.html
// NOTE: code adapted from https://madmann91.github.io/assets/bvh_ploc.cpp

struct hpk_ploc_bhv_node
{
    float3  aabbMin             = {};
    float3  aabbMax             = {};
    u32     firstIdx    : 30    = 0;
    u32     isLeaf      : 1     = 0;
};

struct hpk_sortable_mlt
{
    float3          aabbMin = {};
    float3          aabbMax = {};
    hpk_mlt_header  mltHdr  = {};
};

inline u64 HpkFindClosestNode_PLOC( std::span<const hpk_ploc_bhv_node> nodes, const u64 idx, const u64 searchRadius )
{
    u64 begMergeRangeIdx = ( idx > searchRadius ) ? idx - searchRadius : 0;
    u64 endMergeRangeIdx = ( idx + searchRadius + 1 < std::size( nodes ) ) ? idx + searchRadius + 1 : std::size( nodes );

    const hpk_ploc_bhv_node& n0 = nodes[ idx ];

    u64     bestIdx     = 0;
    float   bestArea    = FLT_MAX;
    for( u64 ni = begMergeRangeIdx; ni < endMergeRangeIdx; ++ni )
    {
        if( idx == ni ) continue;

        const hpk_ploc_bhv_node& n1 = nodes[ ni ];

        float3  mergedExt   = ht::max( n0.aabbMax, n1.aabbMax ) - ht::min( n0.aabbMin, n1.aabbMin );
        float   halfArea    = ht::dot( mergedExt, mergedExt.yzx );

        bool    better      = halfArea < bestArea;

                bestArea    = better ? halfArea : bestArea;
                bestIdx     = better ? ni       : bestIdx;
    }

    return bestIdx;
}

// NOTE: the std::span<PRIM_T> is not const bc templates can't convert a span to span<const
template<TRIVIAL_T PRIM_T>
inline std::span<PRIM_T> HpkMortonSortPrims_PLOC(
    std::span<PRIM_T>   mltHeadersBuff,
    float               sectorScale,
    virtual_arena&      tmpArena,
    virtual_arena&      outArena
) {
    auto memScope = scoped_arena{ tmpArena };

    std::span<u64> mltMortonKeyBuff = ArenaNewArray<u64>( memScope, std::size( mltHeadersBuff ) );
    for( auto[ mlt, mortonKey ]
        : std::views::zip( mltHeadersBuff, mltMortonKeyBuff ) )
    {
        float3  center          = ( mlt.aabbMax + mlt.aabbMin ) * 0.5f;
        float3  scaledCenter    = ( ( center / sectorScale ) + 1.0f ) * 0.5f;
        // NOTE: bc we can't use floats directly for morton encoding we'll use the max available range
        u32x3   quantCenter     = ht::vec_cast<u32x3>( ht::round( scaledCenter * ( float ) ( ( 1u << 21 ) - 1 ) ) );

                mortonKey       =  MortonEncode3D<u64>( quantCenter );
    }

    std::span<u32> mltHeaderIdxBuff = ArenaNewArray<u32>( memScope, std::size( mltHeadersBuff ) );
    std::ranges::iota( mltHeaderIdxBuff, 0u );

    ht::kv_qsort( &mltMortonKeyBuff[ 0 ], &mltHeaderIdxBuff[ 0 ], std::size( mltMortonKeyBuff ) );

    std::span mortonSortedMltHeaders = ArenaNewArray<PRIM_T>(
        outArena, std::size( mltHeadersBuff ) );
    std::ranges::copy( ht::permuted_view( mltHeadersBuff, mltHeaderIdxBuff ), &mortonSortedMltHeaders[ 0 ] );

    return mortonSortedMltHeaders;
}

struct hpk_bvh2
{
    std::span<hpk_ploc_bhv_node>    nodes       = {};
    u64                             numRoots    = 0;
};

template<TRIVIAL_T PRIM_T>
inline hpk_bvh2 HpkBuildBvh2_PLOC( std::span<PRIM_T> prims, virtual_arena& outArena, auto&& LmbdStopHeuristic )
{
    constexpr u64 SEARCH_RAD = 24;

    u64  primCount      = std::size( prims );

    auto bvh2Nodes      = borrowed_array{ ArenaNewArray<hpk_ploc_bhv_node>(
                            outArena, 2 * primCount - 1 ) };

    auto memScope       = scoped_arena{ outArena };

    auto currentNodes   = borrowed_array{ ArenaNewArray<hpk_ploc_bhv_node>( memScope, primCount ) };
    auto nextNodes      = borrowed_array{ ArenaNewArray<hpk_ploc_bhv_node>( memScope, primCount ) };
    auto idxToMerge     = borrowed_array{ ArenaNewArray<u64>( memScope, primCount ) };
    bvh2Nodes.resize( 2 * primCount - 1 );
    idxToMerge.resize( primCount );
    // NOTE: init leaves
    for( u64 pi = 0; pi < primCount; ++pi )
    {
        currentNodes.push_back( {
            .aabbMin    = prims[ pi ].aabbMin,
            .aabbMax    = prims[ pi ].aabbMax,
            .firstIdx   = ( u32 ) pi,
            .isLeaf     = true
        } );
    }

    // NOTE: merge leaves until only 1 is left or until heuristic stops it

    u64 currBvhIdx  = std::size( bvh2Nodes );
    u64 numRoots    = 0;
    while( std::size( currentNodes ) > 1 )
    {
        for( u64 cni = 0; cni < std::size( currentNodes ); ++cni )
        {
            idxToMerge[ cni ] = HpkFindClosestNode_PLOC( currentNodes, cni, SEARCH_RAD );
        }

        nextNodes.clear();
        for( u64 cni = 0; cni < std::size( currentNodes ); ++cni )
        {
            u64 mergedIdx = idxToMerge[ cni ];
            // The two nodes should be merged if they agree on their respective merge indices.
            if( cni == idxToMerge[ mergedIdx ] )
            {
                // Since we only need to merge once, we only merge if the first index is less than the second.
                if( cni > mergedIdx ) continue;

                // Reserve space in the target array for the two children
                HT_ASSERT( currBvhIdx >= 2 );
                currBvhIdx -= 2;

                const hpk_ploc_bhv_node& n0 = currentNodes[ cni ];
                const hpk_ploc_bhv_node& n1 = currentNodes[ mergedIdx ];

                bvh2Nodes[ currBvhIdx + 0 ] = n0;
                bvh2Nodes[ currBvhIdx + 1 ] = n1;

                hpk_ploc_bhv_node parent = {
                    .aabbMin    = ht::min( n0.aabbMin, n1.aabbMin ),
                    .aabbMax    = ht::max( n0.aabbMax, n1.aabbMax ),
                    .firstIdx   = ( u32 ) currBvhIdx
                };

                if( LmbdStopHeuristic( parent.aabbMax - parent.aabbMin ) )
                {
                    currBvhIdx += 2;
                    bvh2Nodes[ numRoots++ ] = n0;
                    bvh2Nodes[ numRoots++ ] = n1;
                    continue;
                }

                nextNodes.push_back( parent );


            }
            else
            {
                // NOTE: curr node will attempt merge during next iteration
                nextNodes.push_back( currentNodes[ cni ] );
            }
        }
        std::swap( nextNodes, currentNodes );
    }
    for( const hpk_ploc_bhv_node& node : currentNodes )
    {
        bvh2Nodes[ numRoots++ ] = node;
    }
    HT_ASSERT( numRoots <= currBvhIdx );

    return { .nodes = bvh2Nodes, .numRoots = numRoots };
}

#endif //!HELLTECH_HPK_BVH_H