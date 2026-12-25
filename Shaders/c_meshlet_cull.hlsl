#include "ht_renderer_types.h"

#include "ht_hlsl_lang.h"
#include "ht_hlsl_math.h"
#include "ht_culling.h"


[[vk::push_constant]]
culling_pass_params pushBlock;


[shader( "compute" )]
[numthreads( 128, 1, 1 )]
void MeshletCullCsMain( u32x3 globalDispatchID : SV_DispatchThreadID )
{
    u32 mltId = globalDispatchID.x;

    u32 mltCount = device_ptr<u32>( pushBlock.mltToTestCounterAddr )[ 0 ];
    if( mltId >= mltCount ) return;

    const bool isLatePass       = bool( pushBlock.isLatePass );
    const bool enableCulling    = bool( pushBlock.enableMltCull );


    meshlet_work_item   mltWorkItem = device_ptr<meshlet_work_item>( pushBlock.mltToTestAddr )[ mltId ];
    gpu_instance        thisInst    = device_ptr<gpu_instance>( g_GlobalData.instAddr )[ mltWorkItem.instId ];
     // NOTE: we use camIdx here bc we'll have a debug camera
    view_data           cam         = device_ptr<view_data>( g_GlobalData.viewsAddr )[ pushBlock.camIdx ];

    u64                 mltDataAddr = g_GlobalData.geomDataAddr + mltWorkItem.surfFirstByteOffset_4GB;
    gpu_pkd_mlt         thisPkdMlt  = device_ptr<gpu_pkd_mlt>( mltDataAddr )[ mltWorkItem.mltIdSurfLocal ];

    gpu_mlt             currMlt     = HtUnpackGpuMeshlet( thisPkdMlt );

    bool visible = true;
    if( enableCulling )
    {
        Texture2D<float4>   hzb     = gTexture2D_float4[ pushBlock.hizTexIdx ];
        SamplerState        quadMin = samplers[ pushBlock.hizSamplerIdx ];
        float4x4            toWorld = f4x3_To_f4x4_Affine( thisInst.toWorld );
        float4x4            mainMVP = mul( toWorld, cam.mainViewProj );

        visibility_res mltVisRes;
        if( !isLatePass )
        {
            float4x4 prevMVP = mul( toWorld, cam.prevViewProj );
            mltVisRes = TestFrustumAndPrevHZBOcclusion( currMlt.aabbMin, currMlt.aabbMax, prevMVP, mainMVP, cam.zNear, hzb, quadMin );
        }
        else
        {
            mltVisRes = TestHZBOcclusion( currMlt.aabbMin, currMlt.aabbMax, mainMVP, cam.zNear, hzb, quadMin );
        }

        if( !isLatePass )
        {
            bool mltIsOccluded = !mltVisRes.notOccluded;
            u32 occSlotIdx = HTWaveReserveGlobalSlot( mltIsOccluded, device_ptr<u32>( pushBlock.occludedMltCounterAddr ) );
            if( mltIsOccluded )
            {
                device_ptr<meshlet_work_item>( pushBlock.occludedMltAddr ).Store( occSlotIdx, mltWorkItem );
            }
        }

        visible = mltVisRes.inFrustum && mltVisRes.notOccluded;
    }

    u32 slotIdx = HTWaveReserveGlobalSlot( visible, device_ptr<u32>( pushBlock.visibleMltCounterAddr ) );

    if( visible )
    {
        // NOTE: yes, we're using the same type as the input
        meshlet_work_item visMlt = mltWorkItem;
    	device_ptr<meshlet_work_item>( pushBlock.visibleMltAddr ).Store( slotIdx, visMlt );
    }
}