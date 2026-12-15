#pragma once

#ifndef HPK_ALGORITHMS_H
#define HPK_ALGORITHMS_H

#include <ht_core_types.h>
#include <ht_vec_types.h>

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

// NOTE: the std::span<PRIM_T> is not const bc templates can't convert a span to span<const
// NOTE: sfc == Space Filling Curve
template<TRIVIAL_T PRIM_T>
inline std::span<PRIM_T> HpkHilbertSortPrimsByAABBCenter(
    std::span<PRIM_T>   inPrimsBuff,
    float               worldScale,
    virtual_arena&      tmpArena,
    virtual_arena&      outArena
) {
    auto memScope = scoped_arena{ tmpArena };

    std::span<u64> sfcKeyBuff = ArenaNewArray<u64>( memScope, std::size( inPrimsBuff ) );
    for( auto[ prim, sfcKey ] : std::views::zip( inPrimsBuff, sfcKeyBuff ) )
    {
        float3  center          = ( prim.aabbMax + prim.aabbMin ) * 0.5f;
        float3  scaledCenter    = ( ( center / worldScale ) + 1.0f ) * 0.5f;
        // NOTE: bc we can't use floats directly for morton encoding we'll use the max available range
        u32x3   quantCenter     = ht::vec_cast<u32x3>( ht::round( scaledCenter * ( float ) ( ( 1u << 21 ) - 1 ) ) );

                sfcKey          = HpkMortonToHilbert3D( MortonEncode3D<u64>( quantCenter ) );
    }

    std::span<u32> primRemapBuff = ArenaNewArray<u32>( memScope, std::size( inPrimsBuff ) );
    std::ranges::iota( primRemapBuff, 0u );

    ht::kv_qsort( &sfcKeyBuff[ 0 ], &primRemapBuff[ 0 ], std::size( sfcKeyBuff ) );

    std::span<PRIM_T> sfcSortedPrims = ArenaNewArray<PRIM_T>( outArena, std::size( inPrimsBuff ) );
    std::ranges::copy( ht::permuted_view( inPrimsBuff, primRemapBuff ), &sfcSortedPrims[ 0 ] );

    return sfcSortedPrims;
}

// NOTE: inspired by the direct cut ( DC ) heuristic in
// Pinar & Aykanat "Fast optimal load balancing algorithms for 1D partitioning"
// https://repository.bilkent.edu.tr/items/f640a940-2f65-4bab-91f2-2e8ee99c8116
inline std::span<u64> HpkPartitionSortedPrims(
    std::span<const u32>    primWeights,
    u64                     blockWeightTarget,
    u64                     blockWeightMax,
    virtual_arena&          outArena
) {
    u64 totalWeight = std::ranges::fold_left( primWeights, 0ull, std::plus<>{} );

    u64 numBlocks   = std::max( { ( totalWeight + blockWeightTarget / 2 ) / blockWeightTarget,
        ( totalWeight + blockWeightMax - 1 ) / blockWeightMax, 1ull } );

    auto blockEdges = borrowed_array{ ArenaNewArray<u64>( outArena, numBlocks + 1 ) };
    blockEdges.push_back( 0 );

    u64 prefixWeight = 0;
    for( const auto[ primIdx, primWeight ] : primWeights | std::views::enumerate )
    {
        u64 nextCutIdx = std::size( blockEdges );
        bool cutBefore = ( nextCutIdx < numBlocks ) &&
            ( ( ( 2 * prefixWeight + primWeight ) * numBlocks ) >= ( 2 * nextCutIdx * totalWeight ) );
        if( cutBefore )
        {
            blockEdges.push_back( ( u64 ) primIdx );
        }
        prefixWeight += primWeight;
    }
    blockEdges.push_back( std::size( primWeights ) );

    return std::span{ blockEdges };
}

#endif //!HPK_ALGORITHMS_H