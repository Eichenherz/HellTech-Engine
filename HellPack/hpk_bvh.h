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
    u32     numTris     : 32    = 0;
    u32     padding             = 0;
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

template<TRIVIAL_T PRIM_T>
inline std::span<hpk_ploc_bhv_node> HpkBuildBvh2_PLOC( std::span<PRIM_T> prims, virtual_arena& outArena )
{
    constexpr u64 SEARCH_RAD = 16;

    u64  primCount      = std::size( prims );

    auto bvh2Nodes      = borrowed_array{ ArenaNewArray<hpk_ploc_bhv_node>( outArena, 2 * primCount - 1 ) };

    auto memScope       = scoped_arena{ outArena };

    auto currentNodes   = borrowed_array{ ArenaNewArray<hpk_ploc_bhv_node>( memScope, primCount ) };
    auto nextNodes      = borrowed_array{ ArenaNewArray<hpk_ploc_bhv_node>( memScope, primCount ) };
    auto idxToMerge     = borrowed_array{ ArenaNewArray<u64>( memScope, primCount ) };

    bvh2Nodes.resize( 2 * primCount - 1 );
    idxToMerge.resize( primCount );
    // NOTE: init leaves
    for( auto[ pi, thisPrim ] : prims | std::views::enumerate )
    {
        currentNodes.push_back( {
            .aabbMin    = thisPrim.aabbMin,
            .aabbMax    = thisPrim.aabbMax,
            .firstIdx   = ( u32 ) pi,
            .isLeaf     = true,
            .numTris    = thisPrim.mltHdr.triCount
        } );
    }

    // NOTE: merge leaves until only 1 is left or until heuristic stops it

    u64 currBvhIdx  = std::size( bvh2Nodes );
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
                    .firstIdx   = ( u32 ) currBvhIdx,
                    .numTris    = n0.numTris + n1.numTris
                };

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
    HT_ASSERT( ( 1 == std::size( currentNodes ) ) && ( 1 == currBvhIdx ) );
    bvh2Nodes[ 0 ] = currentNodes[ 0 ];

    return std::span{ bvh2Nodes };
}

#endif //!HELLTECH_HPK_BVH_H