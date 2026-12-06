#pragma once

#ifndef HELLTECH_HPK_GLTF_LOADER_H
#define HELLTECH_HPK_GLTF_LOADER_H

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
        .pos     = { arena, std::from_range, hpk_strided_view<pkd_fp32x3>{ data, posAcc } },
        .norm    = pNrmAcc ? borrowed_array<pkd_fp32x3>{
            arena, std::from_range, hpk_strided_view<pkd_fp32x3>{ data, *pNrmAcc } } : borrowed_array<pkd_fp32x3>{},
        .idx     = pIdxAcc ? HpkGltfUnpackIndices( data, *pIdxAcc, arena ) : borrowed_array<u32>{},
        .aabbMin = { posAcc.min[ 0 ], posAcc.min[ 1 ], posAcc.min[ 2 ] },
        .aabbMax = { posAcc.max[ 0 ], posAcc.max[ 1 ], posAcc.max[ 2 ] },
        .hashed  = HpkHashMeshKey( hpk_mesh_name{ GLTF_MESH_KEY_FMT_STR, meshIdx, primIdx, mesh.name } ),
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
            caldera_prim_purpose_t primPurpose = data.meshes[ node.mesh ].extensions.CALDERA_mesh_purpose.purpose;
            if( ( caldera_prim_purpose_t::NONE != primPurpose )
                && ( caldera_prim_purpose_t::MATERIAL_PROXY != primPurpose ) ) return;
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
                    trs_t toWorld   = GltfComposePackedTRS( trs, HpkGltfGetTRSFromExtGpuInst( data, node, ii ) );
                    //auto primKeyStr = hpk_mesh_name{ GLTF_MESH_KEY_FMT_STR, meshIdx, primIdx, meshRef.name };

                    flatNodes.push_back( {
                        .toWorld    = toWorld,
                        .aabbCenter = ( aabbMax + aabbMin ) * 0.5f,
                        .aabbExtent = ( aabbMax - aabbMin ) * 0.5f,
                        .meshHash   = std::bit_cast<u64>( u32x2{ meshIdx, ( u32 ) primIdx } ),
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

#endif // !HELLTECH_HPK_GLTF_LOADER_H
