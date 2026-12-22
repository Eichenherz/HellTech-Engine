#include "ht_renderer_types.h"
#include "ht_hlsl_lang.h"
#include "ht_unpacking.h"
#include "vbuffer.h"

[[vk::push_constant]]
vbuffer_params pushBlock;

[shader( "vertex" )]
vbuffer_vs_out VBufferVsMain(
    in u32 vtxID    : SV_VertexID,
    [[vk::builtin("DrawIndex")]]
    in u32 drawId   : DRAW_ID
) {
    meshlet_work_item   mltDrawData     = device_ptr<meshlet_work_item>( pushBlock.mltDrawAddr )[ drawId ];
    u64                 mltDataAddr     = g_GlobalData.geomDataAddr + mltDrawData.surfFirstByteOffset_4GB;
    gpu_pkd_mlt         thisPkdMlt      = device_ptr<gpu_pkd_mlt>( mltDataAddr )[ mltDrawData.mltIdSurfLocal ];
    gpu_mlt             currMltDraw     = HtUnpackGpuMeshlet( thisPkdMlt );

    u64                 posStreamAddr   = mltDataAddr + HtGetMltPosStreamFirstByte_Rel( currMltDraw );
    float3              pos             = DecodeVertexFromMegaBuff( currMltDraw, device_ptr<u32>( posStreamAddr ), vtxID );

    gpu_instance        inst            = device_ptr<gpu_instance>( g_GlobalData.instAddr )[ mltDrawData.instId ];
    view_data           cam             = device_ptr<view_data>( g_GlobalData.viewsAddr )[ pushBlock.camIdx ];


    vbuffer_vs_out  vsOut   = {
        mul( float4( pos, 1.0f ), mul( f4x3_To_f4x4_Affine( inst.toWorld ), cam.mainViewProj ) ),
        mltDrawData.mltIdSurfLocal,
        mltDrawData.instId,
        mltDrawData.lodIdx
    };
    return vsOut;
}