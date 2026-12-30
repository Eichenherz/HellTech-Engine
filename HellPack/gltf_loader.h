#pragma once

#ifndef HPK_GLTF_LOADER_H
#define HPK_GLTF_LOADER_H

#include <span>
#include <ranges>

#include <ht_core_types.h>
#include <ht_error.h>
#include <range_utils.h>

#include <ht_fixed_string.h>
#include <System/sys_disk_io.h>

#include "hpk_gltf_types.h"
#include "gltf_helper.h"
#include "hp_types_internal.h"

constexpr char GLTF_MESH_KEY_FMT_STR[] = "Hpk_Gltf2.1_Mesh_{}_Prim_{}_{:.48}";

inline bool HpkSkipPrimitive( const hpk_gltf_primitive& prim ) { return hpk_gltf_prim_mode::TRIANGLES != prim.mode; }

inline raw_mesh HpkProcessGltfPrim(
    const hpk_gltf_data&        data,
    const hpk_gltf_mesh&        mesh,
    const hpk_gltf_primitive&   prim,
    virtual_arena&              arena
) {
    // NOTE: gltf mandates that the pos stream be present
    const hpk_gltf_accessor& posAcc     = data.accessors[ prim.attributes.POSITION ];
    const hpk_gltf_accessor* pIdxAcc    = HpkGetGltfAccessor( data, prim.indices );
    const hpk_gltf_accessor* pNrmAcc    = HpkGetGltfAccessor( data, prim.attributes.NORMAL );

    u64 meshIdx = &mesh - &data.meshes[ 0 ];
    u64 primIdx = &prim - &mesh.primitives[ 0 ];

    return {
        .pos     = borrowed_array<pkd_fp32x3>{ arena, std::from_range, hpk_strided_view<pkd_fp32x3>{ data, posAcc } },
        .norm    = pNrmAcc ? borrowed_array<pkd_fp32x3>{
            arena, std::from_range, hpk_strided_view<pkd_fp32x3>{ data, *pNrmAcc } } : borrowed_array<pkd_fp32x3>{},
        .idx     = pIdxAcc ? HpkGltfUnpackIndices( data, *pIdxAcc, arena ) : borrowed_array<u32>{},
        .aabbMin = { posAcc.min[ 0 ], posAcc.min[ 1 ], posAcc.min[ 2 ] },
        .aabbMax = { posAcc.max[ 0 ], posAcc.max[ 1 ], posAcc.max[ 2 ] },
        .hashed  = HpkHashMeshName( hpk_mesh_name{ GLTF_MESH_KEY_FMT_STR, meshIdx, primIdx, mesh.name } ),
        .topo    = raw_mesh_topology_t::MESH
    };
}

inline void HpkGltfWalkDrawablesSubtree(
    const hpk_gltf_data&        data,
    const hpk_gltf_node&        rootNode,
    virtual_array<raw_node>&    flatNodes
) {
    auto LmbdVisitNode = [ & ]( this auto&& PfnSelf, const hpk_gltf_node& node, const packed_trs& parentTrs ) -> void
    {
        // TODO: handle gpu_inst stuff too
        if( node.extensions.EXT_mesh_gpu_instancing.Enabled() ) return;

        if( !node.extensions.KHR_node_visibility.visible ) return;
        if( ~0u != node.skin ) return;
        if( ~0u != node.mesh )
        {
            hpk_gltf_caldera_mesh_purpose   meshGeomDesc    = data.meshes[ node.mesh ].extensions.CALDERA_mesh_purpose;
            caldera_prim_purpose_t          geomPurpose     = meshGeomDesc.purpose;
            caldera_mesh_category_t         geomCategory    = meshGeomDesc.category;
            // NOTE: why we need to draw it
            if( ( caldera_prim_purpose_t::NONE != geomPurpose )
                && ( caldera_prim_purpose_t::MATERIAL_PROXY != geomPurpose ) ) return;
            // NOTE: these WILL be instanced but we skip then for now
            using enum caldera_mesh_category_t;
            if( ( VEGETATION == geomCategory ) || ( ROCK == geomCategory ) || ( DEBRIS == geomCategory )
                || ( GENERATED == geomCategory ) ) return;
        }

        trs_t trs = GltfComposePackedTRS( parentTrs, GetTrsFromNode( node ) );

        if( const u32 meshIdx = node.mesh; ~0u != meshIdx )
        {
            const hpk_gltf_mesh& meshRef = data.meshes[ meshIdx ];

            for( const auto[ primIdx, prim ] : meshRef.primitives | std::views::enumerate )
            {
                if( HpkSkipPrimitive( prim ) ) continue;

                const hpk_gltf_accessor& posAcc = data.accessors[ prim.attributes.POSITION ];
                float3 aabbMin = { posAcc.min[ 0 ], posAcc.min[ 1 ], posAcc.min[ 2 ] };
                float3 aabbMax = { posAcc.max[ 0 ], posAcc.max[ 1 ], posAcc.max[ 2 ] };

                u64 instCount = HpkGltfGetExtGpuInstCount( data, node );
                for( u64 ii = 0; ii < instCount; ++ii )
                {
                    flatNodes.push_back( {
                        .toWorld = GltfComposePackedTRS( trs, HpkGltfGetTRSFromExtGpuInst( data, node, ii ) ),
                        .aabbMin = aabbMin,
                        .aabbMax = aabbMax,
                        .meshKey = std::bit_cast<u64>( u32x2{ meshIdx, ( u32 ) primIdx } ),
                    } );
                }
            }
        }

        for( u32 childIdx : node.children )
        {
            PfnSelf( data.nodes[ childIdx ], trs );
        }
    };

    LmbdVisitNode( rootNode, IDENTITY_TRS );
}

#endif // !HPK_GLTF_LOADER_H
