#pragma once

#ifndef HPK_ALGORITHMS_H
#define HPK_ALGORITHMS_H

#include <ht_core_types.h>

#include <span>

#include <ht_array.h>
#include <ht_mem_arena.h>

// NOTE: entry point + direction state machine from Hamilton "Compact Hilbert Indices"
// https://perso.uclouvain.be/jean-francois.remacle/LMECA2170/CS-2006-07.pdf
// table form like https://gist.github.com/madmann91/d3ef8c5c6bcdde94e604a39b83510cd9 but 3 levels = 9 morton bits per lookup
inline constexpr auto HILBERT_3D_9BIT_LUT = []() consteval
{
    constexpr u32 NUM_STATES = 24;

    std::array<u32, NUM_STATES * 8> lvlDigit        = {};
    std::array<u32, NUM_STATES * 8> lvlNextState    = {};
    for( u32 state = 0; state < NUM_STATES; ++state )
    {
        u32 entryPt = state / 3;
        u32 dir     = state % 3;
        u32 rot     = ( dir + 1 ) % 3;
        for( u32 octant = 0; octant < 8; ++octant )
        {
            u32 local   = octant ^ entryPt;
            u32 gray    = ( ( local >> rot ) | ( local << ( 3 - rot ) ) ) & 7;
            u32 digit   = gray ^ ( gray >> 1 ) ^ ( gray >> 2 );

            u32 childEntryIdx   = digit ? ( ( digit - 1 ) & ~1u ) : 0;
            u32 childEntry      = childEntryIdx ^ ( childEntryIdx >> 1 );
            u32 childDir        = digit ? ( std::countr_one( ( digit & 1 ) ? digit : ( digit - 1 ) ) % 3 ) : 0;

            u32 nextEntryPt = entryPt ^ ( ( ( childEntry << rot ) | ( childEntry >> ( 3 - rot ) ) ) & 7 );
            u32 nextDir     = ( dir + childDir + 1 ) % 3;

            lvlDigit[ state * 8 + octant ]      = digit;
            lvlNextState[ state * 8 + octant ]  = nextEntryPt * 3 + nextDir;
        }
    }

    std::array<u16, NUM_STATES * 512> lut = {};
    for( u32 state = 0; state < NUM_STATES; ++state )
    {
        for( u32 mortonChunk = 0; mortonChunk < 512; ++mortonChunk )
        {
            u32 currState = state;
            u32 hilbertChunk = 0;
            for( u32 lvl = 0; lvl < 3; ++lvl )
            {
                u32 octant = ( mortonChunk >> ( 6 - 3 * lvl ) ) & 7;
                hilbertChunk = ( hilbertChunk << 3 ) | lvlDigit[ currState * 8 + octant ];
                currState = lvlNextState[ currState * 8 + octant ];
            }
            lut[ state * 512 + mortonChunk ] = ( u16 ) ( ( hilbertChunk << 5 ) | currState );
        }
    }
    return lut;
}();

inline u64 HpkMortonToHilbert3D( u64 mortonKey )
{
    u64 hilbertKey  = 0;
    u32 state       = 0;
    for( u64 chunkIdx = 0; chunkIdx < 7; ++chunkIdx )
    {
        u64 mortonChunk = ( mortonKey >> ( 54 - 9 * chunkIdx ) ) & 511;
        u16 lutEntry    = HILBERT_3D_9BIT_LUT[ state * 512 + mortonChunk ];
            hilbertKey  = ( hilbertKey << 9 ) | ( lutEntry >> 5 );
            state       = lutEntry & 31;
    }
    return hilbertKey;
}

// NOTE: balanced cuts along the sorted SFC like Zoltan's HSFC:
// https://sandialabs.github.io/Zoltan/ug_html/ug_alg_hsfc.html
// NOTE: trading a bit of imbalance for better cuts is inspired by Fernando & Sundar
// "Hilbert Curve based Flexible Dynamic Partitioning Scheme":
// https://sc15.supercomputing.org/sites/all/themes/SC15images/src_poster/poster_files/spost114s2-file2.pdf
// NOTE: we score a cut by the highest differing key bit, the same split criterion as LBVH:
// https://research.nvidia.com/sites/default/files/pubs/2010-06_HLBVH-Hierarchical-LBVH/HLBVH-final.pdf
inline std::span<u64> HpkPartitionSortedPrims(
    std::span<const u64>    sortedKeys,
    u64                     blockMinPrims,
    u64                     blockMaxPrims,
    virtual_arena&          outArena
) {
    u64 primCount = std::size( sortedKeys );
    u64 blockTarget = ( blockMinPrims + blockMaxPrims ) / 2;

    u64 numBlocks = std::max( { ( primCount + blockTarget / 2 ) / blockTarget,
        ( primCount + blockMaxPrims - 1 ) / blockMaxPrims, 1ull } );

    u64 avgFloor = primCount / numBlocks;
    u64 avgCeil = ( primCount + numBlocks - 1 ) / numBlocks;
    u64 slack = std::min( std::max( avgFloor, blockMinPrims ) - blockMinPrims, blockMaxPrims - avgCeil ) / 2;

    auto blockEdges = borrowed_array{ ArenaNewArray<u64>( outArena, numBlocks + 1 ) };
    blockEdges.push_back( 0 );

    for( u64 blockIdx = 1; blockIdx < numBlocks; ++blockIdx )
    {
        u64 idealCut = blockIdx * primCount / numBlocks;
        u64 bestCut = idealCut;
        u64 bestJump = sortedKeys[ idealCut - 1 ] ^ sortedKeys[ idealCut ];
        for( u64 cut = idealCut - slack; cut <= idealCut + slack; ++cut )
        {
            u64 jump = sortedKeys[ cut - 1 ] ^ sortedKeys[ cut ];
            if( jump > bestJump )
            {
                bestJump = jump;
                bestCut = cut;
            }
        }
        blockEdges.push_back( bestCut );
    }
    blockEdges.push_back( primCount );

    return std::span{ blockEdges };
}

#endif //!HPK_ALGORITHMS_H