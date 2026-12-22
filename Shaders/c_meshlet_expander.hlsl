#include "ht_renderer_types.h"

#include "ht_hlsl_lang.h"
#include "ht_hlsl_math.h"
#include "ht_unpacking.h"

[[vk::push_constant]]
culling_pass_params pushBlock;


[shader( "compute" )]
[numthreads( 128, 1, 1 )]
void MeshletExpanderCsMain( u32x3 globalDispatchID : SV_DispatchThreadID, u32 groupFlatIdx : SV_GroupIndex )
{
    u32 mltId = globalDispatchID.x;

    u32 mltCount = device_ptr<u32>( pushBlock.visibleMltCounterAddr )[ 0 ];
    if( mltId >= mltCount ) return;

    meshlet_work_item   visMlt      = device_ptr<meshlet_work_item>( pushBlock.visibleMltAddr )[ mltId ];
    u64                 mltDataAddr = g_GlobalData.geomDataAddr + visMlt.surfFirstByteOffset_4GB;
    gpu_pkd_mlt         thisPkdMlt  = device_ptr<gpu_pkd_mlt>( mltDataAddr )[ visMlt.mltIdSurfLocal ];
    gpu_mlt             currMlt     = HtUnpackGpuMeshlet( thisPkdMlt );

    device_ptr<u32>     pCounter    = device_ptr<u32>( pushBlock.mltExpansionTriCounterAddr );

    // NOTE: bc we can't write u8 stuff on Pascal we need to pad to a dword per meshlet
    // which would waste at most 1-3 bytes
    u32 dwNumIdxPadded  = ( currMlt.triCount * 3 + 3 ) & ~3u;

    u32 waveIdxTotal    = WaveActiveSum( dwNumIdxPadded );
    u32 waveOffset      = WaveIsFirstLane() ? AtomicAdd( pCounter, waveIdxTotal ) : 0;
    u32 laneOffset      = WavePrefixSum( dwNumIdxPadded );
    u32 globLaneOffset  = WaveReadLaneFirst( waveOffset ) + laneOffset;

    device_ptr<u32>     pMergedIdx  = device_ptr<u32>( pushBlock.mergedMltIndexBuffAddr );

    device_ptr<u32>     pPkdIdxBuff = device_ptr<u32>( mltDataAddr + HtGetMltIdxBuffFirstByte_Rel( currMlt ) );
    u32                 bitStride   = firstbithigh( currMlt.vtxCount - 1 ) + 1;

    for( u32 dwi = 0; dwi < ( dwNumIdxPadded / 4 ); ++dwi )
    {
        // NOTE: padded on the CPU at alloc time to safely read OOO
        u32 i0 = UnpackFromBitstream( pPkdIdxBuff, bitStride, ( dwi * 4 + 0 ) * bitStride );
        u32 i1 = UnpackFromBitstream( pPkdIdxBuff, bitStride, ( dwi * 4 + 1 ) * bitStride );
        u32 i2 = UnpackFromBitstream( pPkdIdxBuff, bitStride, ( dwi * 4 + 2 ) * bitStride );
        u32 i3 = UnpackFromBitstream( pPkdIdxBuff, bitStride, ( dwi * 4 + 3 ) * bitStride );

        u32x4 triIDPadded = { i0, i1, i2, i3 };
        pMergedIdx.Store( ( globLaneOffset / 4 ) + dwi, pack_u8( triIDPadded ) );
    }

    draw_meshlet_command drawCmd = { currMlt.triCount * 3, 1, globLaneOffset, 0, 0 };
    device_ptr<draw_meshlet_command>( pushBlock.mltDrawsBuffAddr ).Store( mltId, drawCmd );
}