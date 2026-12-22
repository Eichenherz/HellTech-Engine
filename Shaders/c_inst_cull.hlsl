#include "ht_renderer_types.h"

#include "ht_hlsl_lang.h"
#include "ht_hlsl_math.h"
#include "ht_culling.h"


[[vk::push_constant]]
culling_pass_params pushBlock;


[shader( "compute" )]
[numthreads( 64, 1, 1 )]
void InstCullCsMain( u32x3 globalDispatchID : SV_DispatchThreadID )
{
	u32 tID = globalDispatchID.x;

    const bool isLatePass       = bool( pushBlock.isLatePass );
    const bool enableCulling    = bool( pushBlock.enableInstCull );
    const bool enableLod        = bool( pushBlock.enableSurfLod );

	u32 instCount = !isLatePass ? pushBlock.instCount : device_ptr<u32>( pushBlock.occludedInstCounterAddr )[ 0 ];
	if( tID >= instCount ) return;

    u32 instID = !isLatePass ? tID : device_ptr<u32>( pushBlock.occludedInstAddr )[ tID ];

	gpu_instance        thisInst    = device_ptr<gpu_instance>( g_GlobalData.instAddr )[ instID ];
	gpu_pkd_surface     surfDesc    = device_ptr<gpu_pkd_surface>( g_GlobalData.surfTableAddr )[ thisInst.surfIdx ];
     // NOTE: we use camIdx here bc we'll have a debug camera
    view_data           cam         = device_ptr<view_data>( g_GlobalData.viewsAddr )[ pushBlock.camIdx ];

    bool visible = true;
    if( enableCulling )
    {
        Texture2D<float4>   hizTex  = gTexture2D_float4[ pushBlock.hizTexIdx ];
        SamplerState        quadMin = samplers[ pushBlock.hizSamplerIdx ];
        float4x4            toWorld = f4x3_To_f4x4_Affine( thisInst.toWorld );

        visibility_res instVisRes = TestVisibility( surfDesc.aabbMin, surfDesc.aabbMax, toWorld, cam,
            hizTex, quadMin, isLatePass );

        if( !isLatePass )
        {
            const bool instIsOccluded = !instVisRes.notOccluded;

            u32 occSlotIdx = HTWaveReserveGlobalSlot( instIsOccluded, device_ptr<u32>( pushBlock.occludedInstCounterAddr ) );
            if( instIsOccluded )
            {
                device_ptr<u32>( pushBlock.occludedInstAddr ).Store( occSlotIdx, instID );
            }
        }

        visible = instVisRes.inFrustum && instVisRes.notOccluded;
    }

    u32 slotIdx = HTWaveReserveGlobalSlot( visible, device_ptr<u32>( pushBlock.visibleInstCounterAddr ) );

	if( visible )
	{
	// TODO: revisit bc we wanna use the aabb's screen proj err
        //float   distSq      = SqDistCamToAabbInObjSpace( thisInst.toWorld, surfDesc.aabbMin, surfDesc.aabbMax,
        //                                                thisInst.scale, cam.worldPos );
        //float   threshold   = distSq * cam.lodTarget * cam.lodTarget;
        //float3  errSqLod13  = surfDesc.lod3Err * surfDesc.lod3Err;
//
        //u32x2   availableDesiredLodsIdx = ComputeDesiredAndAvailableLODs( errSqLod13, threshold,
        //    GPUMeshGetLodMask( surfDesc ) );

        u32 lodIdx = 0; //enableLod ? availableDesiredLodsIdx.x : 0;
        gpu_surf_lod selectedLod = surfDesc.lods[ lodIdx ];
		visible_instance visInst = {
            selectedLod.firstByteOffset_4GB,
		    instID, lodIdx,
            selectedLod.meshletCount
		};
		device_ptr<visible_instance>( pushBlock.visibleInstAddr ).Store( slotIdx, visInst );
	}
}