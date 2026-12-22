#include "ht_renderer_types.h"
#include "ht_hlsl_lang.h"
#include "ht_unpacking.h"

[[vk::push_constant]]
depth_prepass_params pushBlock;

[shader( "vertex" )]
// NOTE: we need precise here and on the meshlet pass otherwise we'll get tears due to mis match
// only needed when doing depth prepass tho
precise float4 DepthPrepassVsMain(
    in u32 vtxID    : SV_VertexID,
    [[vk::builtin("DrawIndex")]]
    in u32 drawId   : DRAW_ID
) : SV_Position {

    meshlet_work_item mltDrawData = device_ptr<meshlet_work_item>( pushBlock.drawDataAddr )[ drawId ];

    u64 mltDataAddr = g_GlobalData.geomDataAddr + mltDrawData.surfFirstByteOffset_4GB;
    gpu_pkd_mlt thisPkdMlt = device_ptr<gpu_pkd_mlt>( mltDataAddr )[ mltDrawData.mltIdSurfLocal ];
    gpu_mlt currMltDraw = HtUnpackGpuMeshlet( thisPkdMlt );

    u64 posStreamAddr = mltDataAddr + HtGetMltPosStreamFirstByte_Rel( currMltDraw );
    float3 pos = DecodeVertexFromMegaBuff( currMltDraw, device_ptr<u32>( posStreamAddr ), vtxID );

    gpu_instance inst = device_ptr<gpu_instance>( g_GlobalData.instAddr )[ mltDrawData.instId ];
    view_data cam = device_ptr<view_data>( g_GlobalData.viewsAddr )[ pushBlock.camIdx ];

    return mul( float4( pos, 1.0f ), mul( f4x3_To_f4x4_Affine( inst.toWorld ), cam.mainViewProj ) );
}