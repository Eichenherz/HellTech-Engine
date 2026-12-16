#pragma once

#ifndef HELLTECH_HELL_PACK_H
#define HELLTECH_HELL_PACK_H

#include <ht_core_types.h>
#include <ht_gfx_types.h>
#include <ht_hash.h>
#include <ht_macros.h>


#include <range_utils.h>

constexpr u64   PLAYER_LOAD_RADIUS_IN_CELLS = 2;
// NOTE:  x:   <-- 1 cell -- PLAYER RAD cells -- [ 1 cell ] -- PLAYER RAD cells -- 1 cell -- >
// NOTE: we keep RAD + 1 cell for load/unload hystersis: <= R - load, > R + 1 - unload
constexpr u64   SECTOR_CACHE_DIM_IN_CELLS   = 2 * ( PLAYER_LOAD_RADIUS_IN_CELLS + 1 ) + 1;

constexpr u64   MIN_GRID_CELL_DIM_IN_METERS = 128;
/*
 *---------------------------------------------------------------------------------------
 *                                  HELL_PACK LAYOUT
 *---------------------------------------------------------------------------------------
 *  0th byte
 *  [ HEADER ... { SURF_N LODs[] }{ SURF_N+1 LODs[] }...{ LOD_DESC }{ SURF_DESC }{ NODES }{ CELL_DESC } ]
 *                                                                         A           |
 *  an LOD: [ gpu_meshlets ][ data/payload ]                               |____IDX____|
 */
// NOTE: .hpk format is an unaligned byte dump, so in order to properly read it must be ( mem )copied first
constexpr char HPK_MAGIC[ sizeof( u64 ) ] = { 'H', 'E', 'L', 'L', 'P', 'A', 'C', 'K' } ;

HT_DEF_STRUCT_W_HASH( hpk_file_header,
    u64     magic;
    u64     fileFormatVersion;
    u64     contentVersion;

    u64     firstCellOffsetInBytes;
    u64     cellsCount;

    u64     firstNodeOffsetInBytes;
    u64     nodeCount;

    u64     firstSurfDescOffsetInBytes;
    u64     surfDescCount;
);

HT_DEF_STRUCT_W_HASH( hpk_lod_desc,
    u64 firstByteOffset_64GB    : 36;//    = 0;
    u64 byteCountMltHeaders     : 28;//    = 0;
    u64 byteCountPayload        : 28;//    = 0;
    u64 byteCountCompressed     : 28;//    = 0;
    u64 padding                 : 8; //    = 0;
);

HT_DEF_STRUCT_W_HASH( hpk_surf_desc,
    std::array<hpk_lod_desc, 4> lods        ;//= 0;
    u32                         numLODs     ;//= 0
    pkd_fp32x3                  aabbMin     ;//= {};
    pkd_fp32x3                  aabbMax     ;//= {};
    pkd_fp32x3                  lod3Errs    ;//= {};
);

HT_DEF_STRUCT_W_HASH( hpk_cell_desc,
    u64     firstNodeIdx    ;//= 0;
    u64     nodeCount       ;//= 0;
    i16x4   hiCellID        ;//= {};
    u32     padding         ;//= 0;
);

constexpr u64 HPK_FORMAT_VERSION    = hpk_file_header_LAYOUT_HASH;
constexpr u64 HPK_CONTENT_VERSION   = hpk_lod_desc_LAYOUT_HASH ^ hpk_surf_desc_LAYOUT_HASH ^ hpk_cell_desc_LAYOUT_HASH;

#endif // !HELLTECH_HELL_PACK_H
