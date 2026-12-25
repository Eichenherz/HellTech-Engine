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
	gpu_pkd_surface     surf        = device_ptr<gpu_pkd_surface>( g_GlobalData.surfTableAddr )[ thisInst.surfIdx ];
     // NOTE: we use camIdx here bc we'll have a debug camera
    view_data           cam         = device_ptr<view_data>( g_GlobalData.viewsAddr )[ pushBlock.camIdx ];

    bool visible = true; float minW = 0.0f;
    if( enableCulling )
    {
        Texture2D<float4>   hzb     = gTexture2D_float4[ pushBlock.hizTexIdx ];
        SamplerState        quadMin = samplers[ pushBlock.hizSamplerIdx ];
        float4x4            toWorld = f4x3_To_f4x4_Affine( thisInst.toWorld );
        float4x4            mainMVP = mul( toWorld, cam.mainViewProj );

        visibility_res instVisRes;
        if( !isLatePass )
        {
            float4x4 prevMVP = mul( toWorld, cam.prevViewProj );
            instVisRes = TestFrustumAndPrevHZBOcclusion( surf.aabbMin, surf.aabbMax, prevMVP, mainMVP, cam.zNear, hzb, quadMin );
        }
        else
        {
            instVisRes = TestHZBOcclusion( surf.aabbMin, surf.aabbMax, mainMVP, cam.zNear, hzb, quadMin );
        }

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
        minW    = instVisRes.minW;
    }

    u32 slotIdx = HTWaveReserveGlobalSlot( visible, device_ptr<u32>( pushBlock.visibleInstCounterAddr ) );

	if( visible )
	{
        float4  lodErr4     = { 0.0f, surf.lod3Err };
        float   maxScale    = max( thisInst.scale.x, max( thisInst.scale.y, thisInst.scale.z ) );
        bool4   test4       = lodErr4 * maxScale < minW * cam.lodTarget;
        u32     lodResMask  = HtGetSurfResidentLODMask( surf );

        u32x2   availableDesiredLodsIdx = ComputeDesiredAndAvailableLODs( test4, lodResMask );

        u32 lodIdx = enableLod ? availableDesiredLodsIdx.x : 0;

        gpu_surf_lod selectedLod = surf.lods[ lodIdx ];
		visible_instance visInst = {
            selectedLod.firstByteOffset_4GB,
		    instID, lodIdx,
            selectedLod.meshletCount
		};
		device_ptr<visible_instance>( pushBlock.visibleInstAddr ).Store( slotIdx, visInst );

        if( enableLod )
        {
            u32 dwBucketIdx     = thisInst.surfIdx >> 3;
            u32 nibbleIdx       = thisInst.surfIdx & 7;
            u32 desiredLodMask  = 1 << availableDesiredLodsIdx.y;

            AtomicOr( device_ptr<u32>( pushBlock.lodReadbackBmpAddr ), desiredLodMask << ( nibbleIdx * 4 ), dwBucketIdx );
        }
	}
}