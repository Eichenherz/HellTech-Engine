#include "ht_renderer_types.h"
#include "ht_hlsl_lang.h"
#include "ht_hlsl_math.h"
#include "ht_dbg_common.h"
#include "ht_unpacking.h"

[[vk::push_constant]]
meshlet_pass_params pushBlock;


[shader( "vertex" )]
meshlet_vs_out MeshletPassVsMain(
    in u32 vtxID    : SV_VertexID,
    [[vk::builtin( "DrawIndex" )]]
    in u32 drawId   : DRAW_ID
) {
    meshlet_work_item mltDrawData = device_ptr<meshlet_work_item>( pushBlock.drawDataAddr )[ drawId ];

    gpu_instance inst = device_ptr<gpu_instance>( g_GlobalData.instAddr )[ mltDrawData.instId ];
    view_data cam = device_ptr<view_data>( g_GlobalData.viewsAddr )[ pushBlock.camIdx ];

    u64 mltDataAddr = g_GlobalData.geomDataAddr + mltDrawData.surfFirstByteOffset_4GB;
    gpu_pkd_mlt thisPkdMlt = device_ptr<gpu_pkd_mlt>( mltDataAddr )[ mltDrawData.mltIdSurfLocal ];
    gpu_mlt currMltDraw = HtUnpackGpuMeshlet( thisPkdMlt );

    u64 posStreamAddr = mltDataAddr + HtGetMltPosStreamFirstByte_Rel( currMltDraw );
    float3 pos = DecodeVertexFromMegaBuff( currMltDraw, device_ptr<u32>( posStreamAddr ), vtxID );

    u64 attrStreamAddr = mltDataAddr + HtGetMltAttrStreamFirstByte_Rel( currMltDraw );
    oct16x2 encN = device_ptr<oct16x2>( attrStreamAddr )[ vtxID ];

    float3 n = DecodeOctaNormal( UnpackSnorm2x16( encN ) );
    //float3 t = DecodeTanFromAngle( n, tbn.tanAngle );

    meshlet_vs_out vsOut = ( meshlet_vs_out ) 0;
    vsOut.pos       = mul( float4( pos, 1.0f ), mul( f4x3_To_f4x4_Affine( inst.toWorld ), cam.mainViewProj ) );
    vsOut.n         = normalize( mul( float4( n, 0.0f ), f4x3_To_f4x4_Affine( inst.toWorld ) ).xyz );
    //vsOut.t         = normalize( mul( float4( t, 0.0f ), f4x3_To_f4x4_Affine( inst.toWorld ) ).xyz );
    vsOut.wrldPos   = mul( float4( pos, 1.0f ), f4x3_To_f4x4_Affine( inst.toWorld ) ).xyz;
    //vsOut.tanSgn    = tbn.bitanSign;
    return vsOut;
}