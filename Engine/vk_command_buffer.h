#pragma once

#ifndef VK_COMMAND_BUFFER_H
#define VK_COMMAND_BUFFER_H

#define VK_NO_PROTOTYPES
#include <vulkan.h>
#include <Volk/volk.h>

#include <ht_core_types.h>
#define __VK // NOTE: used to not include all the vk shit everywhere

#include <ht_macros.h>
#include <ht_array.h>


#include "vk_types.h"
#include "vk_resources.h"
#include "vk_sync.h"

#include <algorithm>
#include <span>
#include <ranges>


inline u32 GroupCount( u32 invocationCount, u32 workGroupSize )
{
	return ( invocationCount + workGroupSize - 1 ) / workGroupSize;
}

inline u32x3 GroupCount( u32x3 invocationCount, u32x3 workGroupSize )
{
	return {
		GroupCount( invocationCount.x, workGroupSize.x ),
		GroupCount( invocationCount.y, workGroupSize.y ),
		GroupCount( invocationCount.z, workGroupSize.z ),
	};
}

template<typename T>
concept DRAW_INDEXED_CMD_T = requires( T t )
{
	{ offsetof( T, cmd ) } -> std::convertible_to<std::size_t>;
	requires std::same_as<decltype( t.cmd ), VkDrawIndexedIndirectCommand>;
};

struct vk_scoped_label
{
    NO_COPY(); NO_MOVE();

	VkCommandBuffer cmdBuff;

	vk_scoped_label( VkCommandBuffer cmdBuff, const char* labelName, float4 col ) : cmdBuff{ cmdBuff }
	{
		VkDebugUtilsLabelEXT dbgLabel = {
			.sType		= VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT,
			.pLabelName = labelName,
			.color		= { col.x, col.y, col.z, col.w },
		};
		vkCmdBeginDebugUtilsLabelEXT( cmdBuff, &dbgLabel );
	}
	~vk_scoped_label()
	{
		vkCmdEndDebugUtilsLabelEXT( cmdBuff );
	}
};

struct vk_rendering_info
{
	std::span<const VkRenderingAttachmentInfo>	colorAttachments	= {};
	const VkRenderingAttachmentInfo*			pDepthAttachment	= nullptr;
	VkViewport									viewport			= {};
	VkRect2D									scissor				= {};
};

struct vk_gfx_dynamic_state
{
	u32 depthDynamicStateOn			: 1  = 0;
	u32 depthTest					: 1  = 0;
	u32 colorBlendDynamicStateOn	: 1  = 0;
	u32 colorBlendEnabled			: 1  = 0;
	u32 todoAddMoreAsNeeded			: 27 = 0;
};

struct vk_scoped_renderpass
{
    NO_COPY(); NO_MOVE();

	VkCommandBuffer cmdBuff;

	vk_scoped_renderpass( VkCommandBuffer _cmdBuff, const VkRenderingInfo& renderInfo )
	{
		this->cmdBuff = _cmdBuff;
		vkCmdBeginRendering( cmdBuff, &renderInfo );
	}
	~vk_scoped_renderpass()
	{
		vkCmdEndRendering( cmdBuff );
	}
};

struct vk_scoped_timestamp
{
    NO_COPY(); NO_MOVE();

	VkCommandBuffer 				cmdBuff;
	VkQueryPool						queryPool;
	VkPipelineStageFlagBits2		stageBegin;
	VkPipelineStageFlagBits2		stageEnd;
	u32								queryIdx;

	vk_scoped_timestamp(
		VkCommandBuffer				cmdBuff,
		VkQueryPool					queryPool,
		VkPipelineStageFlagBits2	stageBegin,
		VkPipelineStageFlagBits2	stageEnd,
		u32							queryIdx
	) : cmdBuff{ cmdBuff },
		queryPool{ queryPool },
		stageBegin{ stageBegin },
		stageEnd{ stageEnd },
		queryIdx{ queryIdx }
	{
		vkCmdWriteTimestamp2( cmdBuff, stageBegin, queryPool, queryIdx );
	}

	~vk_scoped_timestamp() { vkCmdWriteTimestamp2( cmdBuff, stageEnd, queryPool, queryIdx + 1 ); }
};


struct vk_command_buffer
{
    vk_cmd_pool         cmdPool                 = {};

	VkCommandBuffer		hndl					= VK_NULL_HANDLE;
	VkPipelineLayout	bindlessPipelineLayout 	= VK_NULL_HANDLE;
	VkDescriptorSet		bindlessDescriptorSet 	= VK_NULL_HANDLE;

	VkPipelineBindPoint currentBindPoint		= { VK_PIPELINE_BIND_POINT_MAX_ENUM };

	vk_queue_t			parentQueueId		    = vk_queue_t::COUNT;

	void CmdBeginCmdBuffer()
	{
		VkCommandBufferBeginInfo cmdBufBegInfo = {
			.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
			.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
		};
		VK_CHECK( vkBeginCommandBuffer( hndl, &cmdBufBegInfo ) );
	}
	void CmdEndCmdBuffer() { VK_CHECK( vkEndCommandBuffer( hndl ) ); }

	vk_scoped_label CmdIssueScopedLabel( const char* labelName, float4 col = {} ) { return { hndl, labelName, col }; }

    void CmdSetScissor( VkRect2D scissor ) { return vkCmdSetScissor( hndl, 0, 1, &scissor ); }

	vk_scoped_renderpass CmdIssueScopedRenderPass(
		const vk_rendering_info&	renderingInfo,
		// NOTE: while very small, we pass it as a ptr to mean not used
		const vk_gfx_dynamic_state* dynamicState = nullptr
	) {
		vkCmdSetScissor( hndl, 0, 1, &renderingInfo.scissor );
		vkCmdSetViewport( hndl, 0, 1, &renderingInfo.viewport );

		if( dynamicState )
		{
			//if( dynamicState->depthDynamicStateOn )
			//{
			//	vkCmdSetDepthTestEnable( hndl, dynamicState->depthTest );
			//	vkCmdSetDepthWriteEnable( hndl, dynamicState->depthWrite );
			//}
			if( dynamicState->colorBlendDynamicStateOn )
			{
				VkBool32 blendEnable = dynamicState->colorBlendEnabled;
				vkCmdSetColorBlendEnableEXT( hndl, 0, 1, &blendEnable);
			}
		}

		VkRenderingInfo vkRenderInfo = {
			.sType					= VK_STRUCTURE_TYPE_RENDERING_INFO,
			.renderArea				= renderingInfo.scissor,
			.layerCount				= 1,
			.colorAttachmentCount	= ( u32 ) std::size( renderingInfo.colorAttachments ),
			.pColorAttachments		= std::data( renderingInfo.colorAttachments ),
			.pDepthAttachment		= renderingInfo.pDepthAttachment
		};
		return { hndl, vkRenderInfo };
	}

	void CmdBindPipelineAndBindlessDesc( VkPipeline pipeline, const VkPipelineBindPoint bindPoint )
	{
		if( bindPoint != currentBindPoint )
		{
			vkCmdBindDescriptorSets( hndl, bindPoint, bindlessPipelineLayout, 0,
			    1, &bindlessDescriptorSet, 0, nullptr );
			currentBindPoint = bindPoint;
		}
		vkCmdBindPipeline( hndl, bindPoint, pipeline );
	}

	void CmdPushConstants( const void* pData, u32 size )
	{
		HT_ASSERT( pData && size );

		VkPushConstantsInfo pushConstInfo = {
			.sType		= VK_STRUCTURE_TYPE_PUSH_CONSTANTS_INFO,
			.layout		= bindlessPipelineLayout,
			.stageFlags = VK_SHADER_STAGE_ALL,
			.offset		= 0,
			.size		= size,
			.pValues	= pData
		};
		vkCmdPushConstants2KHR( hndl, &pushConstInfo );
	}

	void CmdPushGlobalData( const vk_buffer& buff, u64 offset, u64 size )
	{
		VkDescriptorBufferInfo buffInfo = { buff.hndl, offset, size };
		VkWriteDescriptorSet write = {
			.sType              = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
			.dstBinding         = 0,
			.descriptorCount    = 1,
			.descriptorType     = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
			.pBufferInfo        = &buffInfo
		};
		VkPushDescriptorSetInfo pushDescInfo = {
			.sType                  = VK_STRUCTURE_TYPE_PUSH_DESCRIPTOR_SET_INFO,
			.stageFlags             = VK_SHADER_STAGE_ALL,
			.layout                 = bindlessPipelineLayout,
			.set                    = 1,
			.descriptorWriteCount   = 1,
			.pDescriptorWrites      = &write
		};
		vkCmdPushDescriptorSet2KHR( hndl, &pushDescInfo );
	}

	template<typename T>
	void DispatchCompute( const vk_compute_pipeline& compPipe, const T& pushConst, u32x3 numWorkgroups )
	{
		CmdBindPipelineAndBindlessDesc( compPipe.hndl, VK_PIPELINE_BIND_POINT_COMPUTE );
		CmdPushConstants( &pushConst, sizeof( T ) );
		vkCmdDispatch( hndl, numWorkgroups.x, numWorkgroups.y, numWorkgroups.z );
	}

	template<typename T>
	void DispatchComputeIndirect( const vk_compute_pipeline& compPipe, const T& pushConst, const vk_buffer& dispatchIndirect )
	{
		CmdBindPipelineAndBindlessDesc( compPipe.hndl, VK_PIPELINE_BIND_POINT_COMPUTE );
		CmdPushConstants( &pushConst, sizeof( T ) );
		vkCmdDispatchIndirect( hndl, dispatchIndirect.hndl, 0 );
	}

	void CmdDrawIndexed(
		const vk_buffer&	idxBuffer,
		VkIndexType			idxType,
		u32         		indexCount,
		u32         		instanceCount,
		u32         		firstIndex,
		i32         		vertexOffset,
		u32         		firstInstance
	) {
		vkCmdBindIndexBuffer2KHR( hndl, idxBuffer.hndl, 0, idxBuffer.sizeInBytes, idxType );
		vkCmdDrawIndexed( hndl, indexCount, instanceCount, firstIndex, vertexOffset, firstInstance );
	}

	template<DRAW_INDEXED_CMD_T T>
	void CmdDrawIndexedIndirectCount( 
		const vk_buffer& 	idxBuffer,
		VkIndexType      	idxType,
		const vk_buffer& 	drawCmds,
		const vk_buffer& 	drawCount
	) {
		const u32 maxDrawCount = u32( drawCmds.sizeInBytes / sizeof( T ) );

		vkCmdBindIndexBuffer2KHR( hndl, idxBuffer.hndl, 0, idxBuffer.sizeInBytes, idxType );
		vkCmdDrawIndexedIndirectCount( hndl, drawCmds.hndl, offsetof( T, cmd ), drawCount.hndl,
			0, maxDrawCount, sizeof( T ) );
	}

	void CmdCopyBuffer( const vk_buffer& src, const vk_buffer& dst, std::span<const VkBufferCopy2> copyRegions )
	{
		VkCopyBufferInfo2 cpyInfo = {
			.sType			= VK_STRUCTURE_TYPE_COPY_BUFFER_INFO_2,
			.srcBuffer		= src.hndl,
			.dstBuffer		= dst.hndl,
			.regionCount	= ( u32 ) std::size( copyRegions ),
			.pRegions		= &copyRegions[ 0 ]
		};
		vkCmdCopyBuffer2( hndl, &cpyInfo );
	}

    void CmdDecompressMem( std::span<const VkDecompressMemoryRegionNV> decompRegions )
	{
	    vkCmdDecompressMemoryNV( hndl, ( u32 ) std::size( decompRegions ), &decompRegions[ 0 ] );
	}

	// TODO: this is pretty specific
	void CmdCopyImageSameProps( const vk_image& src, const vk_image& dst )
	{
		HT_ASSERT( ( src.width == dst.width ) && ( src.height == dst.height ) );

		VkImageCopy2 region = {
			.sType			= VK_STRUCTURE_TYPE_IMAGE_COPY_2,
			.srcSubresource = {
				.aspectMask     = VkSelectAspectMaskFromFormat( src.format ),
				.mipLevel       = 0,
				.baseArrayLayer = 0,
				.layerCount     = 1,
			},
			.srcOffset      = {},
			.dstSubresource = {
				.aspectMask     = VkSelectAspectMaskFromFormat( dst.format ),
				.mipLevel       = 0,
				.baseArrayLayer = 0,
				.layerCount     = 1,
			},
			.dstOffset      = {},
			.extent         = { src.width, src.height, 1 },
		};

		HT_ASSERT( region.srcSubresource.aspectMask == region.dstSubresource.aspectMask );

		VkCopyImageInfo2 cpyInfo = {
			.sType			= VK_STRUCTURE_TYPE_COPY_IMAGE_INFO_2,
			.srcImage		= src.hndl,
			.srcImageLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
			.dstImage		= dst.hndl,
			.dstImageLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
			.regionCount	= 1,
			.pRegions		= &region
		};
		vkCmdCopyImage2( hndl, &cpyInfo );
	}

	void CmdCopyBufferToImageMipsLayers( 
		const vk_buffer&					src, 
		const vk_image&						dst,
		std::span<const VkBufferImageCopy>  mipsLayers
	) {
		vkCmdCopyBufferToImage( hndl, src.hndl, dst.hndl, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 
			( u32 ) std::size( mipsLayers ), std::data( mipsLayers ) );
	}

	void CmdCopyBufferToImageSubresource( 
		const vk_buffer&					src, 
		u64									srcOffset, 
		const vk_image&						dst,
		const VkImageSubresourceLayers&     dstSubresourceLayers
	) {
		VkBufferImageCopy imgCopyRegion = {
			.bufferOffset		= srcOffset,
			.imageSubresource	= dstSubresourceLayers,
			.imageOffset		= {},
			.imageExtent		= { u32( dst.width ), u32( dst.height ), 1 }
		};

		vkCmdCopyBufferToImage( hndl, src.hndl, dst.hndl, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &imgCopyRegion );
	}

    void CmdBarrier(
        ht_sync_exec_mask                           srcStage,
        ht_sync_exec_mask                           dstStage,
        ht_sync_cache_flush_mask                    flushMask,
        ht_sync_cache_inval_mask                    invalMask,
        std::span<const ht_img_layout_transition>   transitions = {}
    ) {
	    VkMemoryBarrier2 memBarrier = VkMakeBarrier( srcStage, flushMask, dstStage, invalMask );
	    inline_array<VkImageMemoryBarrier2, 16> imgBarriers = { std::from_range,
	        transitions | std::views::transform( [ & ]( const ht_img_layout_transition& t ) {
	            return VkMakeImageBarrier( t.img, srcStage, HtSyncFlushFromLayout( t.srcLayout ),
	                dstStage, HtSyncInvalFromLayout( t.dstLayout ), t.srcLayout, t.dstLayout );
	        } ) };
	    VkDependencyInfo dependency = {
	        .sType						= VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .memoryBarrierCount	        = 1,
            .pMemoryBarriers		    = &memBarrier,
            .imageMemoryBarrierCount	= ( u32 ) std::size( imgBarriers ),
            .pImageMemoryBarriers		= std::data( imgBarriers ),
        };
	    vkCmdPipelineBarrier2( hndl, &dependency );
	}
    void CmdBarrier(
        ht_sync_exec_mask                 srcStage,
        ht_sync_exec_mask                 dstStage,
        ht_sync_cache_flush_mask          flushMask,
        ht_sync_cache_inval_mask          invalMask,
        const ht_img_layout_transition&   transitions
    ) {
	    return CmdBarrier( srcStage, dstStage, flushMask, invalMask, std::array{ transitions } );
	}
    void CmdPipelineBarriers(
        std::span<const VkMemoryBarrier2>       memBarriers,
        std::span<const VkImageMemoryBarrier2>	imgBarriers
    ) const
	{
	    VkDependencyInfo dependency = {
	        .sType						= VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .memoryBarrierCount	        = ( u32 ) std::size( memBarriers ),
            .pMemoryBarriers		    = std::data( memBarriers ),
            .imageMemoryBarrierCount	= ( u32 ) std::size( imgBarriers ),
            .pImageMemoryBarriers		= std::data( imgBarriers ),
        };
	    vkCmdPipelineBarrier2( hndl, &dependency );
	}

	void CmdPipelineMemoryBarriers( std::span<const VkMemoryBarrier2> memBarriers )
	{
		VkDependencyInfo dependency = {
			.sType				= VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
			.memoryBarrierCount	= ( u32 ) std::size( memBarriers ),
			.pMemoryBarriers	= std::data( memBarriers ),
		};
		vkCmdPipelineBarrier2( hndl, &dependency );
	}

	void CmdPipelineBufferBarriers( const VkBufferMemoryBarrier2& buffBarrier ) 
	{
		VkDependencyInfo dependency = {
			.sType						= VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
			.bufferMemoryBarrierCount	= 1,
			.pBufferMemoryBarriers		= &buffBarrier,
		};
		vkCmdPipelineBarrier2( hndl, &dependency );
	}

	void CmdPipelineBufferBarriers( std::span<const VkBufferMemoryBarrier2> buffBarriers )
	{
		VkDependencyInfo dependency = {
			.sType						= VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
			.bufferMemoryBarrierCount	= ( u32 ) std::size( buffBarriers ),
			.pBufferMemoryBarriers		= std::data( buffBarriers ),
		};
		vkCmdPipelineBarrier2( hndl, &dependency );
	}

	void CmdPipelineImageBarriers( const VkImageMemoryBarrier2& imgBarrier ) 
	{
		VkDependencyInfo dependency = {
			.sType						= VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
			.imageMemoryBarrierCount	= 1,
			.pImageMemoryBarriers		= &imgBarrier,
		};
		vkCmdPipelineBarrier2( hndl, &dependency );
	}

	void CmdPipelineImageBarriers( std::span<const VkImageMemoryBarrier2> imgBarriers )
	{
		VkDependencyInfo dependency = {
			.sType						= VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
			.imageMemoryBarrierCount	= ( u32 ) std::size( imgBarriers ),
			.pImageMemoryBarriers		= std::data( imgBarriers ),
		};
		vkCmdPipelineBarrier2( hndl, &dependency );
	}

	void CmdFillBuffer( const vk_buffer& vkBuffer, u32 fillValue )
	{
		vkCmdFillBuffer( hndl, vkBuffer.hndl, 0, vkBuffer.sizeInBytes, fillValue );
	}

	void CmdResetQueryPool( const vk_query_pool& queryPool )
	{
		vkCmdResetQueryPool( hndl, queryPool.hndl, 0, queryPool.queryCount );
	}

	void CmdReadQueryPoolResults( const vk_query_pool& queryPool, const vk_buffer& resBuff, u32 firstQuery, u32 queryCount )
	{
		u64 maxQueryCount = queryCount * queryPool.queryStrideInSlots * sizeof( u64 );
		HT_ASSERT( maxQueryCount <= resBuff.sizeInBytes );

		vkCmdCopyQueryPoolResults( hndl, queryPool.hndl, firstQuery, queryCount, resBuff.hndl, 0,
			queryPool.queryStrideInSlots * sizeof( u64 ), VK_QUERY_RESULT_64_BIT );
	}

	void CmdWriteTimestamp( const vk_query_pool& queryPool, VkPipelineStageFlagBits2 stage, u32	queryId )
	{
		HT_ASSERT( VK_QUERY_TYPE_TIMESTAMP == queryPool.type );
		vkCmdWriteTimestamp2( hndl, stage, queryPool.hndl, queryId );
	}

	void CmdQueryBegin( const vk_query_pool& queryPool, u32 queryId )
	{
		HT_ASSERT( VK_QUERY_TYPE_PIPELINE_STATISTICS == queryPool.type );
		vkCmdBeginQuery( hndl, queryPool.hndl, queryId, 0 );
	}

	void CmdQueryEnd( const vk_query_pool& queryPool, u32 queryId )
	{
		HT_ASSERT( VK_QUERY_TYPE_PIPELINE_STATISTICS == queryPool.type );
		vkCmdEndQuery( hndl, queryPool.hndl, queryId );
	}
};

#endif // !VK_COMMAND_BUFFER_H
