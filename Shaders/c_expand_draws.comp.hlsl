#include "ht_renderer_types.h"
#include "ht_hlsl_lang.h"

#define WG_SIZE 128

[[vk::push_constant]]
culling_pass_params             pushBlock;

groupshared u32                 lds_WgOffset;
groupshared u32                 lds_WgMltTotalCount;

groupshared visible_instance    lds_WgVisInst[ WG_SIZE ];
groupshared u32                 ldslds_WgPerLaneMltOffset[ WG_SIZE ];

groupshared u32                 lds_WaveOffsets[ WG_SIZE / 32 ]; // TODO: don't hadrcode

// NOTE: upper bound search
template<u32 N>
u32 FindSrcLane( groupshared u32 lds_ThreadOffsets[ N ], u32 slotIdx )
{
    u32 lo = 0;
    [unroll] for( u32 stepSz = WG_SIZE / 2; stepSz > 0; stepSz >>= 1 )
    {
        u32 probe = lo + stepSz;
        bool take = ( probe < WG_SIZE ) && ( lds_ThreadOffsets[ probe ] <= slotIdx );
        lo = take ? probe : lo;
    }
    return lo;
}
// TODO: revisit this
[numthreads( WG_SIZE, 1, 1 )]
[shader( "compute" )]
void ExpandDrawsCsMain( u32x3 globalDispatchID : SV_DispatchThreadID, u32 groupFlatIdx : SV_GroupIndex )
{
	if( 0 == groupFlatIdx )
	{
		lds_WgOffset         = 0;
		lds_WgMltTotalCount  = 0;
	}
	GroupMemoryBarrierWithGroupSync();

	u32 workItems = device_ptr<u32>( pushBlock.visibleInstCounterAddr )[ 0 ];
	visible_instance thisVisInstance = ( visible_instance ) 0;
    if( globalDispatchID.x < workItems )
	{
		thisVisInstance = device_ptr<visible_instance>( pushBlock.visibleInstAddr )[ globalDispatchID.x ];
	}
	lds_WgVisInst[ groupFlatIdx ] = thisVisInstance;

	u32 laneMltOffset   = WavePrefixSum( thisVisInstance.meshletCount );
    u32 waveMltTotal    = WaveActiveSum( thisVisInstance.meshletCount );
    if( WaveIsFirstLane() )
    {
        lds_WaveOffsets[ groupFlatIdx / WaveGetLaneCount() ] = waveMltTotal;
    }
    GroupMemoryBarrierWithGroupSync();

    if( 0 == groupFlatIdx )
    {
        u32 total = 0;
        [unroll] for( u32 wi = 0; wi < HT_WAVE_COUNT_PER_WG; ++wi )
        {
            u32 currentWaveTotal    = lds_WaveOffsets[ wi ];
            lds_WaveOffsets[ wi ]   = total;
            total                   += currentWaveTotal;
        }

        lds_WgMltTotalCount = total;
        lds_WgOffset = AtomicAdd( device_ptr<u32>( pushBlock.mltToTestCounterAddr ), lds_WgMltTotalCount );
    }
    GroupMemoryBarrierWithGroupSync();


    ldslds_WgPerLaneMltOffset[ groupFlatIdx ] = lds_WaveOffsets[ groupFlatIdx / WaveGetLaneCount() ] + laneMltOffset;
    GroupMemoryBarrierWithGroupSync();

	// NOTE: coop write
	// NOTE: wgOutSlotId is the `global` idx per WorkGr workload
	for( u32 wgOutSlotId = groupFlatIdx; wgOutSlotId < lds_WgMltTotalCount; wgOutSlotId += WG_SIZE )
	{
	    // NOTE: each lane will find it's `source` lane by upper_bound on the per lane offsets
	    // i.e: offsets [ 0 3 3 5 ], slot 4 -> last offset <= 4 is offsets[ 2 ] -> srcLaneId = 2
	    u32 srcLaneId = FindSrcLane( ldslds_WgPerLaneMltOffset, wgOutSlotId );
	    u32 localMlt = wgOutSlotId - ldslds_WgPerLaneMltOffset[ srcLaneId ];

        visible_instance visInst = lds_WgVisInst[ srcLaneId ];
        u32 globalMltId = visInst.meshletOffset + localMlt;

        meshlet_cull_wok_item mltWorkItem = {
            visInst.meshPayloadStartInBytes,
            visInst.instId,
            visInst.lodIdx,
            globalMltId
        };

        u32 globalSlotIdx = lds_WgOffset + wgOutSlotId;
        device_ptr<meshlet_cull_wok_item>( pushBlock.mltToTestAddr ).Store( globalSlotIdx, mltWorkItem );
	}
}