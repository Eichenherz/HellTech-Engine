#pragma once

#ifndef HT_CULLING_H
#define HT_CULLING_H

#include "ht_hlsl_math.h"

// NOTE: frustum and HZB cull algo https://github.com/zeux/niagara/blob/master/src/shaders/drawcull.comp.glsl
// NOTE: bounds projection https://zeux.io/2023/01/12/approximate-projected-bounds/

// NOTE: Gribb-Hartmann method
void FrustumVsAABB( in float3 aabbMin, in float3 aabbMax, in float4x4 mvp, out bool isFrustum, out float minWOut )
{
	float4x4	transpMvp = transpose( mvp );
	float4 		xPlanePos = transpMvp[ 3 ] + transpMvp[ 0 ];
	float4 		yPlanePos = transpMvp[ 3 ] + transpMvp[ 1 ];
	float4 		xPlaneNeg = transpMvp[ 3 ] - transpMvp[ 0 ];
	float4 		yPlaneNeg = transpMvp[ 3 ] - transpMvp[ 1 ];

	bool visible = true;
	visible = visible &&
		( dot( lerp( aabbMax, aabbMin, float3( transpMvp[ 3 ].xyz < 0.0f ) ), transpMvp[ 3 ].xyz ) > -transpMvp[ 3 ].w );
	visible = visible && ( dot( lerp( aabbMax, aabbMin, float3( xPlanePos.xyz < 0.0f ) ), xPlanePos.xyz ) > -xPlanePos.w );
	visible = visible && ( dot( lerp( aabbMax, aabbMin, float3( yPlanePos.xyz < 0.0f ) ), yPlanePos.xyz ) > -yPlanePos.w );
	visible = visible && ( dot( lerp( aabbMax, aabbMin, float3( xPlaneNeg.xyz < 0.0f ) ), xPlaneNeg.xyz ) > -xPlaneNeg.w );
	visible = visible && ( dot( lerp( aabbMax, aabbMin, float3( yPlaneNeg.xyz < 0.0f ) ), yPlaneNeg.xyz ) > -yPlaneNeg.w );

	float minW = dot( lerp( aabbMax, aabbMin, float3( transpMvp[ 3 ].xyz >= 0.0f ) ), transpMvp[ 3 ].xyz ) + transpMvp[ 3 ].w;

    isFrustum   = visible;
    minWOut     = minW;
}

// NOTE: from zeux
void ProjectBoundsToScreenSpace(
	in 	float3			boundsMin,
	in 	float3			boundsMax,
	in 	float4x4		mvp,
	out float4			outUVBox,
	out float			outMinW
) {
	float3 extent		= boundsMax - boundsMin;
	float4 projExtentX 	= mul( float4( extent.x, 0.0f, 0.0f, 0.0f ), mvp );
	float4 projExtentY 	= mul( float4( 0.0f, extent.y, 0.0f, 0.0f ), mvp );
	float4 projExtentZ 	= mul( float4( 0.0f, 0.0f, extent.z, 0.0f ), mvp );

	float4 clip0 = mul( float4( boundsMin, 1.0f ), mvp );
	float4 clip1 = clip0 + projExtentZ;
	float4 clip2 = clip0 + projExtentY;
	float4 clip3 = clip2 + projExtentZ;
	float4 clip4 = clip0 + projExtentX;
	float4 clip5 = clip4 + projExtentZ;
	float4 clip6 = clip4 + projExtentY;
	float4 clip7 = clip6 + projExtentZ;

	float2 boxMin = min(
		Min4_f32x2( clip0.xy / clip0.w, clip1.xy / clip1.w, clip2.xy / clip2.w, clip3.xy / clip3.w ),
		Min4_f32x2( clip4.xy / clip4.w, clip5.xy / clip5.w, clip6.xy / clip6.w, clip7.xy / clip7.w ) );
	float2 boxMax = max(
		Max4_f32x2( clip0.xy / clip0.w, clip1.xy / clip1.w, clip2.xy / clip2.w, clip3.xy / clip3.w ),
		Max4_f32x2( clip4.xy / clip4.w, clip5.xy / clip5.w, clip6.xy / clip6.w, clip7.xy / clip7.w ) );

    // NOTE: near plane rejection - before persp divide
    float minW = Min8_f32( clip0.w, clip1.w, clip2.w, clip3.w, clip4.w, clip5.w, clip6.w, clip7.w );

	// NOTE: clip space to uv space
	outUVBox    = float4( boxMin, boxMax ).xwzy * float4( 0.5f, -0.5f, 0.5f, -0.5f ) +  0.5f;
	outMinW     = minW;
}

struct visibility_res
{
    float   minW;
	bool    inFrustum;
	bool    notOccluded;
};

visibility_res TestHZBOcclusion(
	in float3               aabbMin,
	in float3               aabbMax,
	in float4x4             mvp,
	in float                zNear,
	in Texture2D<float4>    hzb,
	in SamplerState         quadMin
) {
	bool notOccluded = true;

    float4 uvBounds = 0.0f; float occMinW = 0.0f;
    ProjectBoundsToScreenSpace( aabbMin, aabbMax, mvp, uvBounds, occMinW );
    if( occMinW >= zNear ) // NOTE: we skip the HiZ test if the box intersects or is behind zNear
    {
        u32x3 widthHeightMipCount;
        hzb.GetDimensions( 0, widthHeightMipCount.x, widthHeightMipCount.y, widthHeightMipCount.z );

        float2 sizeTexels = float2( uvBounds.z - uvBounds.x, uvBounds.w - uvBounds.y ) * widthHeightMipCount.xy;

        // NOTE: from niagara
        // Because we only consider 2x2 pixels, we need to make sure we are sampling from a mip that reduces
        // the rectangle to 1x1 texel or smaller. Due to the rectangle being arbitrarily offset, a 1x1 rectangle
        // may cover 2x2 texel area. Using floor() here would require sampling 4 corners of AABB
        // (using bilinear fetch), which is a little slower.
        float chosenMipLevel = ceil( log2( max( sizeTexels.x, sizeTexels.y ) ) );

        float2 uv = ( uvBounds.xy + uvBounds.zw ) * 0.5f;

        float sampledZ = hzb.SampleLevel( quadMin, uv, min( chosenMipLevel, float( widthHeightMipCount.z - 1 ) ) ).x;

        // NOTE: Largest NDC z = NDC z of corner with smallest clip.w; Rev Z infinite-far matrix: ndc.z = zNear / clip.w
        // NOTE: bc we use reverse Z
        notOccluded = ( sampledZ * occMinW <= zNear );
    }

	visibility_res res = { occMinW, true, notOccluded };
	return res;
}

visibility_res TestFrustumAndPrevHZBOcclusion(
	in float3               aabbMin,
	in float3               aabbMax,
	in float4x4             prevMVP,
	in float4x4             mainMVP,
	in float                zNear,
	in Texture2D<float4>    hzb,
	in SamplerState         quadMin
) {
	bool inFrustum = false; float minW = 0.0f;
	FrustumVsAABB( aabbMin, aabbMax, mainMVP, inFrustum, minW );

	bool notOccluded = true;

	if( inFrustum && ( minW > 0.0f ) ) // NOTE: we might be visible but if we intersect the zNear we skip occlusion
	{
	    visibility_res occRes = TestHZBOcclusion( aabbMin, aabbMax, prevMVP, zNear, hzb, quadMin );
		notOccluded = occRes.notOccluded;
	}

	visibility_res res = { minW, inFrustum, notOccluded };
	return res;
}

// NOTE: .x == available; .y = desired
u32x2 ComputeDesiredAndAvailableLODs( in bool4 errTest4, in u32 residencyMask )
{
    u32 errMask     = 1u | dot( u32x4( errTest4 ), u32x4( 1, 2, 4, 8 ) );
    u32 desired     = firstbithigh( errMask );
    i32 areResident = ( i32 ) firstbithigh( errMask & residencyMask );
    i32 lowestRes   = ( i32 ) firstbitlow( residencyMask );
    // NOTE: firstbithigh( 0 ) == 0xFFFFFFFF so we make it -1 to keep the max correct
    i32 resident    = max( areResident, lowestRes );

	return u32x2( ( u32 ) resident, desired );
}

#endif // !HT_CULLING_H
