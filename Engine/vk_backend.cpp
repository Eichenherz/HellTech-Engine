#define VK_USE_PLATFORM_WIN32_KHR
#define VK_NO_PROTOTYPES

#include <System/Win32/DEFS_WIN32_NO_BS.h>
#include <vulkan.h>

#define VOLK_IMPLEMENTATION 
#include <Volk/volk.h>

#include <format>
#include <span>
#include <array>

#include <SPIRV-Reflect/spirv_reflect.h>
#include <SPIRV-Reflect/spirv_reflect.c>

#define VMA_IMPLEMENTATION

//#define VMA_DEBUG_LOG( str ) do { std::fputs( std::format( "[VMA] {}\n", str ).c_str(), stdout ); } while ( 0 )

//#define VMA_DEBUG_LOG_FORMAT( fmt, ... ) \
//    do { std::fputs( std::format( "[VMA] " fmt "\n", __VA_ARGS__ ).c_str(), stdout ); } while ( 0 )

#include <vk_mem_alloc.h>

#include <ht_core_types.h>
#include <ht_vec_types.h>
#include <ht_error.h>
#include <ht_array.h>

#include "vk_error.h"
#include "vk_context.h"
#include "vk_types.h"
#include "vk_resources.h"
#include "vk_command_buffer.h"
#include "vk_utils.h"

#include "engine_platform_api.h"

constexpr VkValidationFeatureEnableEXT VK_ENABLED_VALIDATION_FEATURES[] = {
	//VK_VALIDATION_FEATURE_ENABLE_GPU_ASSISTED_EXT,
	//VK_VALIDATION_FEATURE_ENABLE_GPU_ASSISTED_RESERVE_BINDING_SLOT_EXT,
	VK_VALIDATION_FEATURE_ENABLE_DEBUG_PRINTF_EXT,
	VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT,
	//VK_VALIDATION_FEATURE_ENABLE_BEST_PRACTICES_EXT
};

template<vk_queue_t QUEUE_T>
static vk_queue VkCreateQueue( VkDevice vkDevice, u32 queueFamilyIndex )
{
	VkQueue	hndl;
	vkGetDeviceQueue( vkDevice, queueFamilyIndex, 0, &hndl );
	HT_ASSERT( hndl );

	return {
		.hndl			= hndl,
		.timelineSema	= VkMakeSemaphore( vkDevice, 0, VkQueueTypeToStr( QUEUE_T ) ),
		.submitCount    = 0,
	    .queueType      = QUEUE_T,
		.familyIdx		= queueFamilyIndex,
	};
}

static VmaAllocator MakeVmaAllocator( VkPhysicalDevice vkGpu, VkDevice vkDevice, VkInstance vkInst, u32 vkVersion )
{
	constexpr VmaAllocatorCreateFlags createFlags = VMA_ALLOCATOR_CREATE_EXTERNALLY_SYNCHRONIZED_BIT
		| VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT
		| VMA_ALLOCATOR_CREATE_KHR_MAINTENANCE4_BIT
		| VMA_ALLOCATOR_CREATE_KHR_MAINTENANCE5_BIT;

	VmaVulkanFunctions vulkanFunctions = {
		.vkGetInstanceProcAddr	= vkGetInstanceProcAddr,
		.vkGetDeviceProcAddr	= vkGetDeviceProcAddr,
	};

	// TODO: which are default, which do we have ?
	VmaAllocatorCreateInfo allocatorCreateInfo = {
		.flags				= createFlags,
		.physicalDevice		= vkGpu,
		.device				= vkDevice,
		.pVulkanFunctions	= &vulkanFunctions,
		.instance			= vkInst,
		.vulkanApiVersion	= vkVersion
	};

	VmaAllocator vmaAllocator = nullptr;
	VK_CHECK( vmaCreateAllocator( &allocatorCreateInfo, &vmaAllocator ) );

	return vmaAllocator;
}

static auto VkMakeDescriptorSet( VkDevice vkDevice, std::span<const VkDescriptorPoolSize> descPoolSizes )
{
    linear_arena&   scratchPad  = pThreadCtx->scratchArenas[ 0 ];
    ht_mem_scope    memScope    = { scratchPad };

	constexpr u32 maxSetCount = 1;

	VkDescriptorPool            vkDescPool      = nullptr;
	VkDescriptorPoolCreateInfo  descPoolInfo    = {
		.sType			= VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
		.flags			= VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT,
		.maxSets		= maxSetCount,
		.poolSizeCount	= ( u32 ) std::size( descPoolSizes ),
		.pPoolSizes		= &descPoolSizes[ 0 ]
	};
	VK_CHECK( vkCreateDescriptorPool( vkDevice, &descPoolInfo, 0, &vkDescPool ) );


	constexpr VkDescriptorBindingFlags flag =
		VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT | VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT;

	std::span bindingFlags  = ArenaNewArray<VkDescriptorBindingFlags>(
	    scratchPad, std::size( descPoolSizes ) );
	std::span descSetLayout = ArenaNewArray<VkDescriptorSetLayoutBinding>(
	    scratchPad, std::size( descPoolSizes ) );
	for( u32 i = 0; i < vk_desc_binding_t::COUNT; ++i )
	{
		auto[ type, count ] = descPoolSizes[ i ];

		descSetLayout[ i ] = {
			.binding = i,
			.descriptorType = type,
			.descriptorCount = count,
			.stageFlags = VK_SHADER_STAGE_ALL 
		};
		bindingFlags[ i ] = flag;
	}

	VkDescriptorSetLayoutBindingFlagsCreateInfo descSetFlags = {
		.sType			= VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
		.bindingCount	= ( u32 ) std::size( bindingFlags ),
		.pBindingFlags	= &bindingFlags[ 0 ]
	};
	VkDescriptorSetLayoutCreateInfo descSetLayoutInfo = {
		.sType			= VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
		.pNext			= &descSetFlags,
		.flags			= VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT,
		.bindingCount	= ( u32 ) std::size( descSetLayout ),
		.pBindings		= &descSetLayout[ 0 ]
	};

	VkDescriptorSetLayout vkDescSetLayout;
	VK_CHECK( vkCreateDescriptorSetLayout( vkDevice, &descSetLayoutInfo, 0, &vkDescSetLayout ) );

	VkDescriptorSetAllocateInfo descSetInfo = {
		.sType				= VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
		.descriptorPool		= vkDescPool,
		.descriptorSetCount = 1,
		.pSetLayouts		= &vkDescSetLayout
	};

	VkDescriptorSet vkDescSet;
	VK_CHECK( vkAllocateDescriptorSets( vkDevice, &descSetInfo, &vkDescSet ) );

	VkDescriptorSetLayoutBinding pushDescBinding = {
		.binding = 0,
		.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
		.descriptorCount = 1,
		.stageFlags = VK_SHADER_STAGE_ALL
	};
	VkDescriptorSetLayoutCreateInfo pushDescSetLayoutInfo = {
		.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
		.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT,
		.bindingCount = 1,
		.pBindings = &pushDescBinding
	};
	VkDescriptorSetLayout vkPushDescSetLayout;
	VK_CHECK( vkCreateDescriptorSetLayout( vkDevice, &pushDescSetLayoutInfo, 0, &vkPushDescSetLayout ) );

	return std::tuple{ vkDescPool, vkDescSetLayout, vkPushDescSetLayout, vkDescSet };
}

static auto VkMakeInstance()
{
	constexpr const char* ENABLED_INST_EXTS[] =
	{
		VK_KHR_SURFACE_EXTENSION_NAME,
	#ifdef VK_USE_PLATFORM_WIN32_KHR
		VK_KHR_WIN32_SURFACE_EXTENSION_NAME,
	#endif // VK_USE_PLATFORM_WIN32_KHR
		VK_EXT_DEBUG_UTILS_EXTENSION_NAME,
	};

	constexpr const char* LAYERS[] =
	{
		"VK_LAYER_KHRONOS_validation",
	};

	VK_CHECK( volkInitialize() );

    linear_arena&   scratchPad  = pThreadCtx->scratchArenas[ 0 ];
    ht_mem_scope    memScope    = { scratchPad };

	u32 vkExtsNum = 0;
	VK_CHECK( vkEnumerateInstanceExtensionProperties( nullptr, &vkExtsNum, nullptr ) );
	std::span givenExts = ArenaNewArray<VkExtensionProperties>( scratchPad, vkExtsNum );
	VK_CHECK( vkEnumerateInstanceExtensionProperties( 0, &vkExtsNum, &givenExts[ 0 ] ) );
	for( std::string_view requiredExt : ENABLED_INST_EXTS )
	{
		bool foundExt = false;
		for( VkExtensionProperties& availableExt : givenExts )
		{
			if( requiredExt == availableExt.extensionName )
			{
				foundExt = true;
				break;
			}
		}
		HT_ASSERT( foundExt );
	};

	u32 layerCount = 0;
	VK_CHECK( vkEnumerateInstanceLayerProperties( &layerCount, nullptr ) );
    std::span layersAvailable = ArenaNewArray<VkLayerProperties>( scratchPad, layerCount );
	VK_CHECK( vkEnumerateInstanceLayerProperties( &layerCount, &layersAvailable[ 0 ] ) );
	for( std::string_view requiredLayer : LAYERS )
	{
		bool foundLayer = false;
		for( VkLayerProperties& availableLayer : layersAvailable )
		{
			if( requiredLayer == availableLayer.layerName )
			{
				foundLayer = true;
				break;
			}
		}
		HT_ASSERT( foundLayer );
	}


	VkInstance                  vkInstance          = nullptr;
	VkDebugUtilsMessengerEXT    vkDbgUtilsMsgExt    = nullptr;

	VkApplicationInfo           appInfo             = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO };
	VK_CHECK( vkEnumerateInstanceVersion( &appInfo.apiVersion ) );
	HT_ASSERT( VK_API_VERSION_1_4 <= appInfo.apiVersion );

	VkInstanceCreateInfo instInfo = { 
		.sType						= VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
		.pApplicationInfo			= &appInfo,
		.enabledLayerCount			= std::size( LAYERS ),
		.ppEnabledLayerNames		= LAYERS,
		.enabledExtensionCount		= std::size( ENABLED_INST_EXTS ),
		.ppEnabledExtensionNames	= ENABLED_INST_EXTS,
	};

	VkValidationFeaturesEXT vkValidationFeatures = { 
		.sType							= VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT,
		.enabledValidationFeatureCount	= std::size( VK_ENABLED_VALIDATION_FEATURES ),
		.pEnabledValidationFeatures		= VK_ENABLED_VALIDATION_FEATURES,
	};

    constexpr VkDebugUtilsMessageSeverityFlagsEXT     messageSeverity =
        VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT |
        VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
        VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT;
    constexpr VkDebugUtilsMessageTypeFlagsEXT         messageType =
        VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;

	VkDebugUtilsMessengerCreateInfoEXT vkDbgExt = { 
		.sType				= VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
		.pNext				= &vkValidationFeatures,
		.messageSeverity	= messageSeverity,
		.messageType		= messageType,
		.pfnUserCallback	= VkDbgUtilsMsgCallback,
	};

	instInfo.pNext = &vkDbgExt;

	VK_CHECK( vkCreateInstance( &instInfo, nullptr, &vkInstance ) );

	volkLoadInstance( vkInstance );

	VK_CHECK( vkCreateDebugUtilsMessengerEXT( vkInstance, &vkDbgExt, nullptr, &vkDbgUtilsMsgExt ) );

	return std::tuple{ vkInstance, vkDbgUtilsMsgExt };
}

#ifdef VK_USE_PLATFORM_WIN32_KHR
static VkSurfaceKHR VkMakeWinSurface( VkInstance vkInst, HINSTANCE hInst, HWND hWnd )
{
	VkWin32SurfaceCreateInfoKHR surfInfo = { 
		.sType		= VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR,
		.hinstance	= hInst,
		.hwnd		= hWnd,
	};

	VkSurfaceKHR vkSurf;
	VK_CHECK( vkCreateWin32SurfaceKHR( vkInst, &surfInfo, nullptr, &vkSurf ) );
	return vkSurf;
}
#else
#error Must provide OS specific Surface
#endif // VK_USE_PLATFORM_WIN32_KHR

struct vk_device
{
	VkPhysicalDeviceProperties  gpuProps;
	VkDeviceSize                minImportedHostPtrAlignment;
	VkPhysicalDevice			gpu;
	VkDevice					logical;
	u32                         gfxQueueFamIdx;
	u32                         computeQueueFamIdx;
	u32                         transferQueueFamIdx;
	u32							deviceMask;
	u32							waveSize;
};

static vk_device VkMakeDevice( VkInstance vkInst, VkSurfaceKHR vkSurf )
{
	constexpr const char* ENABLED_DEVICE_EXTS[] = {
		VK_KHR_SWAPCHAIN_EXTENSION_NAME,
		VK_KHR_PRESENT_ID_EXTENSION_NAME,
		VK_KHR_PRESENT_WAIT_EXTENSION_NAME,

		VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME,
		VK_KHR_MAINTENANCE_5_EXTENSION_NAME,
		VK_KHR_MAINTENANCE_6_EXTENSION_NAME,

		VK_KHR_SHADER_NON_SEMANTIC_INFO_EXTENSION_NAME,

		VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME,
		VK_EXT_DYNAMIC_RENDERING_UNUSED_ATTACHMENTS_EXTENSION_NAME,
		VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME,

		VK_NV_MEMORY_DECOMPRESSION_EXTENSION_NAME,

	    // NOTE: render doc doesn't support VK_EXT_external_memory_host
	    //VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME
	};

    linear_arena&   scratchPad  = pThreadCtx->scratchArenas[ 0 ];
    ht_mem_scope    memScope    = { scratchPad };

	u32 numDevices = 0;
	VK_CHECK( vkEnumeratePhysicalDevices( vkInst, &numDevices, nullptr ) );
	std::span availableDevices = ArenaNewArray<VkPhysicalDevice>( scratchPad, numDevices );
	VK_CHECK( vkEnumeratePhysicalDevices( vkInst, &numDevices, &availableDevices[ 0 ] ) );

	// NOTE: render doc doesn't support VK_EXT_external_memory_host
	//VkPhysicalDeviceExternalMemoryHostPropertiesEXT extMemHostProps =
	//{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT };
	VkPhysicalDeviceMemoryDecompressionPropertiesNV memDecompProps =
	{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_DECOMPRESSION_PROPERTIES_NV };
	VkPhysicalDeviceSubgroupProperties waveProps =
	{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES, &memDecompProps };
	VkPhysicalDeviceVulkan14Properties gpuProps14 = 
	{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_PROPERTIES, &waveProps };
	VkPhysicalDeviceVulkan13Properties gpuProps13 = 
	{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES, &gpuProps14 };
	VkPhysicalDeviceVulkan12Properties gpuProps12 = 
	{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES, &gpuProps13 };
	VkPhysicalDeviceVulkan11Properties gpuProps11 = 
	{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES, &gpuProps12 };
	VkPhysicalDeviceProperties2 gpuProps2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &gpuProps11 };

	VkPhysicalDeviceMemoryDecompressionFeaturesNV memDecompFeatures =
	{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_DECOMPRESSION_FEATURES_NV };
	VkPhysicalDevicePresentWaitFeaturesKHR presentWaitFeatures =
	{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR, &memDecompFeatures };
	VkPhysicalDevicePresentIdFeaturesKHR presentIdFeatures =
	{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR, &presentWaitFeatures };
	VkPhysicalDeviceExtendedDynamicStateFeaturesEXT extDynamicStateFeatures =
	{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT, &presentIdFeatures };
	VkPhysicalDeviceDynamicRenderingUnusedAttachmentsFeaturesEXT unusedAttachmentsFeature =
	{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_UNUSED_ATTACHMENTS_FEATURES_EXT, &extDynamicStateFeatures };
	VkPhysicalDeviceExtendedDynamicState3FeaturesEXT extDynamiState3Feature =
	{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT, &unusedAttachmentsFeature };
	VkPhysicalDeviceVulkan14Features gpuFeatures14 = 
	{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES, &extDynamiState3Feature };
	VkPhysicalDeviceVulkan13Features gpuFeatures13 = 
	{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &gpuFeatures14 };
	VkPhysicalDeviceVulkan12Features gpuFeatures12 = 
	{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &gpuFeatures13 };
	VkPhysicalDeviceVulkan11Features gpuFeatures11 = 
	{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &gpuFeatures12 };
	VkPhysicalDeviceFeatures2 gpuFeatures2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &gpuFeatures11 };

	VkPhysicalDevice gpu = nullptr;
	for( VkPhysicalDevice currGpu : availableDevices )
	{
		vkGetPhysicalDeviceProperties2( currGpu, &gpuProps2 );
		if( gpuProps2.properties.apiVersion < VK_API_VERSION_1_4 ) continue;
		if( gpuProps2.properties.deviceType != VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ) continue;
		if( !gpuProps2.properties.limits.timestampComputeAndGraphics ) continue;

		vkGetPhysicalDeviceFeatures2( currGpu, &gpuFeatures2 );

	    if( !gpuFeatures2.features.sparseBinding || !gpuFeatures2.features.sparseResidencyBuffer ) continue;

		u32 extsNum = 0;
		if( vkEnumerateDeviceExtensionProperties( currGpu, 0, &extsNum, 0 ) || !extsNum ) continue;

	    std::span availableExts = ArenaNewArray<VkExtensionProperties>( scratchPad, extsNum );
		if( vkEnumerateDeviceExtensionProperties( currGpu, 0, &extsNum, &availableExts[ 0 ] ) ) continue;

		for( std::string_view requiredExt : ENABLED_DEVICE_EXTS )
		{
			bool foundExt = false;
			for( const VkExtensionProperties& availableExt : availableExts )
			{
				if( requiredExt == availableExt.extensionName )
				{
					foundExt = true;
					break;
				}
			}
			if( !foundExt )
			{
				goto NEXT_DEVICE;
			}
		}

		gpu = currGpu;
		break;

	NEXT_DEVICE:;
	}

    //u32 deviceIdx = u32( &physicalDevice - &availableDevices[ 0 ] );
	HT_ASSERT( gpu );

	u32 queueFamNum = 0;
	vkGetPhysicalDeviceQueueFamilyProperties( gpu, &queueFamNum, nullptr );
	HT_ASSERT( queueFamNum );

    std::span queueFamProps = ArenaNewArray<VkQueueFamilyProperties>( scratchPad, queueFamNum );
	vkGetPhysicalDeviceQueueFamilyProperties( gpu, &queueFamNum, &queueFamProps[ 0 ] );

	constexpr float         queuePriorities     = 1.0f;
	VkDeviceQueueCreateInfo queueCreateInfos[]  = {
	    {
	        .sType				= VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex	= VkGetQueueFamilyIndex( queueFamProps,
                VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_SPARSE_BINDING_BIT, VK_TRUE, gpu, vkSurf ),
            .queueCount			= 1,
            .pQueuePriorities	= &queuePriorities
	    },
	    {
	        .sType				= VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex	= VkGetQueueFamilyIndex( queueFamProps,
                VK_QUEUE_COMPUTE_BIT | VK_QUEUE_SPARSE_BINDING_BIT, VK_TRUE, gpu, vkSurf ),
            .queueCount			= 1,
            .pQueuePriorities	= &queuePriorities
	    },
	    {
	        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex	= VkGetQueueFamilyIndex( queueFamProps,
                VK_QUEUE_TRANSFER_BIT | VK_QUEUE_SPARSE_BINDING_BIT, VK_FALSE, gpu, vkSurf ),
            .queueCount			= 1,
            .pQueuePriorities	= &queuePriorities
        }

	};

	VkDeviceCreateInfo deviceInfo = {
		.sType						= VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
		.pNext						= &gpuFeatures2,
		.queueCreateInfoCount		= ( u32 ) std::size( queueCreateInfos ),
		.pQueueCreateInfos			= queueCreateInfos,
		.enabledExtensionCount		= ( u32 ) std::size( ENABLED_DEVICE_EXTS ),
		.ppEnabledExtensionNames	= ENABLED_DEVICE_EXTS,
	};

	VkDevice vkDevice;
	VK_CHECK( vkCreateDevice( gpu, &deviceInfo, nullptr, &vkDevice ) );

	volkLoadDevice( vkDevice );

	return {
		.gpuProps				        = gpuProps2.properties,
		.minImportedHostPtrAlignment    = 0,
		.gpu					        = gpu,
		.logical				        = vkDevice,
		.gfxQueueFamIdx			        = queueCreateInfos[ 0 ].queueFamilyIndex,
		.computeQueueFamIdx		        = queueCreateInfos[ 1 ].queueFamilyIndex,
		.transferQueueFamIdx	        = queueCreateInfos[ 2 ].queueFamilyIndex,
		.waveSize				        = waveProps.subgroupSize
	};
}

struct vk_surface_info
{
	VkFormat                         format;
	VkColorSpaceKHR                  colorSpace;
	VkSurfaceTransformFlagBitsKHR    currentTransform;
	VkCompositeAlphaFlagBitsKHR      surfaceAlphaCompositeFlags;
	VkExtent2D                       currentExtent;
};

static vk_surface_info VkCheckSwapchainRequirementsAgainstSurface(
	VkPhysicalDevice	vkPhysicalDevice,
	VkSurfaceKHR		vkSurf,
	VkFormat			scDesiredFormat,
	VkPresentModeKHR    desiredPresentMode,
	VkImageUsageFlags   scImgUsage,
	u32                 requestedNumImgs
) {
	VkSurfaceCapabilitiesKHR surfaceCaps;
	VK_CHECK( vkGetPhysicalDeviceSurfaceCapabilitiesKHR( vkPhysicalDevice, vkSurf, &surfaceCaps ) );
	HT_ASSERT( surfaceCaps.maxImageArrayLayers >= 1 );

	HT_ASSERT( ( requestedNumImgs >= surfaceCaps.minImageCount ) && ( requestedNumImgs <= surfaceCaps.maxImageCount ) );
	HT_ASSERT( ( surfaceCaps.currentExtent.width <= surfaceCaps.maxImageExtent.width ) &&
		( surfaceCaps.currentExtent.height <= surfaceCaps.maxImageExtent.height ) );

	VkCompositeAlphaFlagBitsKHR surfaceAlphaCompositeFlags =
		( surfaceCaps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR )
		? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
		: ( surfaceCaps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR )
		? VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR
		: ( surfaceCaps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR )
		? VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR
		: VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;

    linear_arena&   scratchPad  = pThreadCtx->scratchArenas[ 0 ];
    ht_mem_scope    memScope    = { scratchPad };

	VkSurfaceFormatKHR scFormatAndColSpace = {};
	{
		u32 formatCount = 0;
		VK_CHECK( vkGetPhysicalDeviceSurfaceFormatsKHR( vkPhysicalDevice, vkSurf, &formatCount, 0 ) );
		std::span formats = ArenaNewArray<VkSurfaceFormatKHR>( scratchPad, formatCount );
		VK_CHECK( vkGetPhysicalDeviceSurfaceFormatsKHR( vkPhysicalDevice, vkSurf, &formatCount,
		    std::data( formats ) ) );

		for( u64 i = 0; i < formatCount; ++i )
		{
			if( formats[ i ].format == scDesiredFormat )
			{
				scFormatAndColSpace = formats[ i ];
				break;
			}
		}
		HT_ASSERT( scFormatAndColSpace.format );
	}

	VkPresentModeKHR presentMode = VkPresentModeKHR( 0 );
	{
		u32 numPresentModes;
		VK_CHECK( vkGetPhysicalDeviceSurfacePresentModesKHR( vkPhysicalDevice, vkSurf, &numPresentModes, 0 ) );
		std::span presentModes = ArenaNewArray<VkPresentModeKHR>( scratchPad, numPresentModes );
		VK_CHECK( vkGetPhysicalDeviceSurfacePresentModesKHR( 
			vkPhysicalDevice, vkSurf, &numPresentModes, std::data( presentModes ) ) );

		for( u32 j = 0; j < numPresentModes; ++j )
		{
			if( presentModes[ j ] == desiredPresentMode )
			{
				presentMode = desiredPresentMode;
				break;
			}
		}
		HT_ASSERT( presentMode );
	}

	HT_ASSERT( ( surfaceCaps.supportedUsageFlags & scImgUsage ) == scImgUsage );

	VkPhysicalDeviceImageFormatInfo2 imgFormatInfo = {
		.sType	= VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
		.format = scFormatAndColSpace.format,
		.type	= VK_IMAGE_TYPE_2D,
		.tiling = VK_IMAGE_TILING_OPTIMAL,
		.usage	= scImgUsage,
	};

	VkImageFormatProperties2 imageFormatProperties = { .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2 };
	VK_CHECK( vkGetPhysicalDeviceImageFormatProperties2( vkPhysicalDevice, &imgFormatInfo, &imageFormatProperties ) );

	return { 
		.format						= scFormatAndColSpace.format, 
		.colorSpace					= scFormatAndColSpace.colorSpace, 
		.currentTransform			= surfaceCaps.currentTransform,
		.surfaceAlphaCompositeFlags = surfaceAlphaCompositeFlags,
		.currentExtent				= surfaceCaps.currentExtent
	};
}

vk_context VkMakeContext( uintptr_t hInst, uintptr_t hWnd, const vk_renderer_config& cfg )
{
	auto[ vkInst, vkDbgMsg ] = VkMakeInstance();
	VkSurfaceKHR vkSurf = VkMakeWinSurface( vkInst, ( HINSTANCE ) hInst, ( HWND ) hWnd );
	vk_device vkDevice = VkMakeDevice( vkInst, vkSurf );

	const VkPhysicalDeviceLimits& vkGpuLimits = vkDevice.gpuProps.limits;
	std::array<VkDescriptorPoolSize, vk_desc_binding_t::COUNT> poolSizes = {
		VkDescriptorPoolSize {
			.type = VkDescBindingToType( vk_desc_binding_t::SAMPLER ), 
			.descriptorCount = std::min( ( u32 ) cfg.MAX_DESCRIPTOR_COUNT_PER_TYPE,
			    vkGpuLimits.maxDescriptorSetSamplers )
		},
		VkDescriptorPoolSize {
			.type = VkDescBindingToType( vk_desc_binding_t::STORAGE_BUFFER ), 
			.descriptorCount = std::min( ( u32 ) cfg.MAX_DESCRIPTOR_COUNT_PER_TYPE,
			    vkGpuLimits.maxDescriptorSetStorageBuffers )
		},
		VkDescriptorPoolSize {
			.type = VkDescBindingToType( vk_desc_binding_t::STORAGE_IMAGE ), 
			.descriptorCount = std::min( ( u32 ) cfg.MAX_DESCRIPTOR_COUNT_PER_TYPE,
			    vkGpuLimits.maxDescriptorSetStorageImages )
		},
		VkDescriptorPoolSize {
			.type = VkDescBindingToType( vk_desc_binding_t::SAMPLED_IMAGE ), 
			.descriptorCount = std::min( ( u32 ) cfg.MAX_DESCRIPTOR_COUNT_PER_TYPE,
			    vkGpuLimits.maxDescriptorSetSampledImages )
		}
	};

	auto[ descPool, descSetLayout, pushDescSetLayout, descSet ] = VkMakeDescriptorSet( vkDevice.logical, poolSizes );

	std::array<vk_desc_binding, vk_desc_binding_t::COUNT> bindingSlots;
	for( u64 bi = 0; bi < std::size( poolSizes ); ++bi )
	{
	    auto[ type, descCount ] = poolSizes[ bi ];
	    HT_ASSERT( vk_renderer_config::MAX_DESCRIPTOR_COUNT_PER_TYPE == descCount );
		bindingSlots[ bi ] = { type };
	}

	auto setLayouts = std::array{ descSetLayout, pushDescSetLayout };

	return {
	    .rscDeletionQueue       = borrowed_array{ ArenaNewArray<vk_resc_deletion>( *pPersistentArena, 128 ) },
        .descDeletionQueue      = borrowed_array{ ArenaNewArray<vk_desc_deletion>( *pPersistentArena, 128 ) },
		.descBindingSlots		= MOV( bindingSlots ),
	    .descPendingUpdates     = borrowed_array{ ArenaNewArray<vk_descriptor_write>( *pPersistentArena, 1'000 ) },
		.gfxQueue				= VkCreateQueue<vk_queue_t::GFX>( vkDevice.logical, vkDevice.gfxQueueFamIdx ),
		.copyQueue				= VkCreateQueue<vk_queue_t::COMP>( vkDevice.logical, vkDevice.computeQueueFamIdx ),
		.gpuFrameTimeline		= vk_timeline{
		    .sema               = VkMakeSemaphore( vkDevice.logical, 0, "TimelineSema_GPUFrame" ),
		    .submitsIssuedCount = 0
		},
		.vmaAllocator			= MakeVmaAllocator( vkDevice.gpu, vkDevice.logical, vkInst, VK_API_VERSION_1_4 ),
		.descPool				= descPool,
		.descSetLayout			= descSetLayout,
		.descSet				= descSet,
		.gpuProps				= vkDevice.gpuProps,
		.minImportedHostPtrAlign= vkDevice.minImportedHostPtrAlignment,
		.gpu					= vkDevice.gpu,
		.device					= vkDevice.logical,
		.inst					= vkInst,
		.dbgMsg					= vkDbgMsg,
		.surf					= vkSurf,
		.globalPipelineLayout	= VkMakeGlobalPipelineLayout( vkDevice.logical, setLayouts, vkDevice.gpuProps ),
		.deviceMask				= vkDevice.deviceMask,
		.timestampPeriod		= vkDevice.gpuProps.limits.timestampPeriod,
		.waveSize				= vkDevice.waveSize,
		.scConfig				= cfg.scConfig
	};
}

vk_buffer vk_context::CreateBuffer( const buffer_info& buffInfo )
{
    u32 queueFamIdxCount[] = { gfxQueue.familyIdx, copyQueue.familyIdx };
    bool isVkConcurrentRsc = VK_SHARING_MODE_CONCURRENT == buffInfo.sharingMode;

	VkBufferCreateInfo bufferCreateInfo = {
		.sType			        = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
		.size			        = buffInfo.szInBytes,
		.usage			        = ( VkBufferUsageFlags ) buffInfo.usageFlags,
	    // NOTE: bc we don't have fucking KHR_maintenance9 which allows this
		.sharingMode	        = buffInfo.sharingMode,
	    .queueFamilyIndexCount  = isVkConcurrentRsc ? ( u32 ) std::size( queueFamIdxCount ) : 0,
	    .pQueueFamilyIndices    = isVkConcurrentRsc ? queueFamIdxCount : nullptr
	};

    VkBuffer vkBuffer = nullptr;
    VK_CHECK( vkCreateBuffer( device, &bufferCreateInfo, nullptr, &vkBuffer ) );

    if( buffInfo.name ) { VkDbgNameObj( vkBuffer, device, buffInfo.name ); }

    VkMemoryRequirements buffMemReqs = {};
    vkGetBufferMemoryRequirements( device, vkBuffer, &buffMemReqs );

    VmaAllocationCreateInfo allocCreateInfo = {
        .flags          = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT | VMA_ALLOCATION_CREATE_STRATEGY_BEST_FIT_BIT,
        .usage          = VMA_MEMORY_USAGE_UNKNOWN,
        .requiredFlags  = ( VkMemoryPropertyFlags ) buffInfo.memProps,
    };

    buffMemReqs.alignment = std::max( buffMemReqs.alignment, buffInfo.alignment );

    VmaAllocation hVmaAlloc = nullptr;
    VmaAllocationInfo allocInfo = {};
    VK_CHECK( vmaAllocateMemory( vmaAllocator, &buffMemReqs, &allocCreateInfo, &hVmaAlloc, &allocInfo ) );

    VK_CHECK( vkBindBufferMemory( device, vkBuffer, allocInfo.deviceMemory, allocInfo.offset ) );

    u8* pHostMapped = nullptr;
    // TODO: do we do random access ?
    if( VkMemoryPropertyFlags( buffInfo.memProps ) & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT )
    {
        VK_CHECK( vmaMapMemory( vmaAllocator, hVmaAlloc, ( void** ) &pHostMapped ) );
    }

    HT_ASSERT( IsAlignedToPot( ( u64 ) allocInfo.pMappedData, buffInfo.alignment ? buffInfo.alignment : 1 ) );

	return {
		.alloc			= hVmaAlloc,
		.hndl			= vkBuffer,
		.sizeInBytes	= bufferCreateInfo.size,
		.hostVisible	= pHostMapped,
	    .devicePointer  = ( buffInfo.usageFlags & buffer_usage::BDA ) ? VkGetDevicePtr( device, vkBuffer ) : 0,
	    .alignment      = buffInfo.alignment,
	    .memProps       = ( VkMemoryPropertyFlags ) buffInfo.memProps
	};
}

vk_buffer vk_context::CreateBufferFromExtMem( const buffer_info& buffInfo, std::span<u8> extMem )
{
    HT_ASSERT( IsAlignedToPot( ( u64 ) &extMem[ 0 ], minImportedHostPtrAlign ) );
    VkExternalMemoryBufferCreateInfo extMemBufInfo = {
        .sType          = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .handleTypes    = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
    };

    u32 queueFamIdxCount[] = { gfxQueue.familyIdx, copyQueue.familyIdx };
    bool isVkConcurrentRsc = VK_SHARING_MODE_CONCURRENT == buffInfo.sharingMode;

    VkBufferCreateInfo bufferCreateInfo = {
        .sType			        = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext                  = &extMemBufInfo,
        .size			        = buffInfo.szInBytes,
        .usage			        = ( VkBufferUsageFlags ) buffInfo.usageFlags,
        // NOTE: bc we don't have fucking KHR_maintenance9 which allows this
        .sharingMode	        = buffInfo.sharingMode,
        .queueFamilyIndexCount  = isVkConcurrentRsc ? ( u32 ) std::size( queueFamIdxCount ) : 0,
        .pQueueFamilyIndices    = isVkConcurrentRsc ? queueFamIdxCount : nullptr
    };

    VkBuffer vkBuffer = nullptr;
    VK_CHECK( vkCreateBuffer( device, &bufferCreateInfo, nullptr, &vkBuffer ) );

    if( buffInfo.name ) { VkDbgNameObj( vkBuffer, device, buffInfo.name ); }

    VkMemoryHostPointerPropertiesEXT hostPtrProps = { VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT };
    VK_CHECK( vkGetMemoryHostPointerPropertiesEXT( device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
        &extMem[ 0 ], &hostPtrProps ) );

    VkMemoryRequirements buffMemReqs = {};
    vkGetBufferMemoryRequirements( device, vkBuffer, &buffMemReqs );

    VkImportMemoryHostPointerInfoEXT importInfo = {
        .sType          = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
        .handleType     = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
        .pHostPointer   = &extMem[ 0 ],
    };

    VmaAllocationCreateInfo allocCreateInfo = {
        .requiredFlags  = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
        .memoryTypeBits = hostPtrProps.memoryTypeBits,
    };

    VmaAllocation       hVmaAlloc = nullptr;
    VmaAllocationInfo   allocInfo = {};
    VK_CHECK( vmaAllocateDedicatedMemory( vmaAllocator, &buffMemReqs, &allocCreateInfo, &importInfo, &hVmaAlloc, &allocInfo ) );
    VK_CHECK( vkBindBufferMemory( device, vkBuffer, allocInfo.deviceMemory, allocInfo.offset ) );

    return {
        .alloc          = hVmaAlloc,
        .hndl           = vkBuffer,
        .sizeInBytes    = bufferCreateInfo.size,
        .hostVisible    = &extMem[ 0 ],
        .devicePointer  = ( buffInfo.usageFlags & buffer_usage::BDA ) ? VkGetDevicePtr( device, vkBuffer ) : 0,
        .alignment      = buffInfo.alignment,
        .memProps       = ( VkMemoryPropertyFlags ) buffInfo.memProps
    };
}

vk_image vk_context::CreateImage( const image_info& imgInfo )
{
	VkCheckFormatProperties( gpu, ( VkImageUsageFlags ) imgInfo.usgFlags, imgInfo.format );

	VkImageCreateInfo imageInfo = {
		.sType			= VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
		.flags			= imgInfo.createFlags,
		.imageType		= imgInfo.type,
		.format			= imgInfo.format,
		.extent			= { imgInfo.width,  imgInfo.height, 1 },
		.mipLevels		= imgInfo.mipCount,
		.arrayLayers	= imgInfo.layerCount,
		.samples		= VK_SAMPLE_COUNT_1_BIT,
		.tiling			= VK_IMAGE_TILING_OPTIMAL,
		.usage			= ( VkImageUsageFlags ) imgInfo.usgFlags,
		.sharingMode	= VK_SHARING_MODE_EXCLUSIVE,
		.initialLayout	= VK_IMAGE_LAYOUT_UNDEFINED
	};

	VmaAllocationCreateInfo allocCreateInfo = { .usage = VMA_MEMORY_USAGE_AUTO };
	VkImage                 img;
	VmaAllocation           mem;
	VmaAllocationInfo       allocInfo;
	VK_CHECK( vmaCreateImage( vmaAllocator, &imageInfo, &allocCreateInfo, &img, &mem, &allocInfo ) );

	if( imgInfo.name )
	{
		VkDbgNameObj( img, device, imgInfo.name );
	}

	VkImageView vkImgView = VkMakeImgView( device, img, imageInfo.format, 0, imageInfo.mipLevels, 
		VK_IMAGE_VIEW_TYPE_2D, 0, imageInfo.arrayLayers );

	return {
		.alloc			= mem,
		.hndl			= img,
		.view			= vkImgView,
		.createFlags	= imageInfo.flags,
		.type			= imageInfo.imageType,
		.usageFlags 	= imageInfo.usage,
		.format			= imageInfo.format,
		.width			= ( u16 ) imageInfo.extent.width,
		.height			= ( u16 ) imageInfo.extent.height,
		.layerCount 	= ( u8 ) imageInfo.arrayLayers,
		.mipCount		= ( u8 ) imageInfo.mipLevels,
	};
}

vk_shader vk_context::CreateShaderFromSpirv( std::span<const u8> spvByteCode )
{
	HT_ASSERT( std::size( spvByteCode ) );

	SpvReflectShaderModule spvReflInfo;
	VK_CHECK( ( VkResult ) spvReflectCreateShaderModule( std::size( spvByteCode ),
		std::data( spvByteCode ), &spvReflInfo ) );
	HT_ASSERT( ( 1 == spvReflInfo.entry_point_count ) && spvReflInfo.entry_points );

	const SpvReflectEntryPoint& entryPt = spvReflInfo.entry_points[ 0 ];

	VkShaderModuleCreateInfo shaderModuleInfo = { 
		.sType		= VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
		.codeSize	= std::size( spvByteCode ),
		.pCode		= ( const u32* ) std::data( spvByteCode )
	};

	VkShaderModule sm;
	VK_CHECK( vkCreateShaderModule( device, &shaderModuleInfo, nullptr, &sm ) );

	return {
		.entryPoint = entryPt.name,
		.module		= sm,
		.stage		= ( VkShaderStageFlagBits ) entryPt.shader_stage,
		.groupSize	= { entryPt.local_size.x, entryPt.local_size.y, entryPt.local_size.z }
	};
}

vk_query_pool vk_context::CreateQueryPool( u32 maxQueryCount, VkQueryType queryType )
{
    constexpr VkQueryPipelineStatisticFlags pipelineStatsFlags =
        VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_VERTICES_BIT
        | VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_PRIMITIVES_BIT
        | VK_QUERY_PIPELINE_STATISTIC_VERTEX_SHADER_INVOCATIONS_BIT
        | VK_QUERY_PIPELINE_STATISTIC_CLIPPING_INVOCATIONS_BIT
        | VK_QUERY_PIPELINE_STATISTIC_CLIPPING_PRIMITIVES_BIT
        | VK_QUERY_PIPELINE_STATISTIC_FRAGMENT_SHADER_INVOCATIONS_BIT
        | VK_QUERY_PIPELINE_STATISTIC_COMPUTE_SHADER_INVOCATIONS_BIT;

    constexpr u32 statFlagsCount = std::popcount( pipelineStatsFlags );

    VkQueryPoolCreateInfo queryPoolInfo = {
        .sType				= VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
        .queryType			= queryType,
        .queryCount			= maxQueryCount,
        .pipelineStatistics = ( VK_QUERY_TYPE_PIPELINE_STATISTICS == queryType ) ? pipelineStatsFlags : 0
    };

    VkQueryPool queryPool = {};
    VK_CHECK( vkCreateQueryPool( device, &queryPoolInfo, nullptr, &queryPool ) );

    vkResetQueryPool( device, queryPool, 0, queryPoolInfo.queryCount );

    return {
        .hndl				= queryPool,
        .type				= queryPoolInfo.queryType,
        .queryStrideInSlots	= VK_QUERY_TYPE_PIPELINE_STATISTICS == queryType ? statFlagsCount : 1u,
        .queryCount			= ( u16 ) queryPoolInfo.queryCount
    };
}

VkPipeline vk_context::CreateGfxPipeline(
	std::span<const vk_gfx_shader_stage>	shaderStages,
	std::span<const VkDynamicState>			dynamicStates,
	std::span<const VkFormat>				colorAttachmentFormats,
	VkFormat								depthAttachmentFormat,
	const vk_gfx_pso_config&				psoConfig,
	VkPipelineLayout						vkPipelineLayout
) {
	VkPipelineInputAssemblyStateCreateInfo inAsmStateInfo = { 
		.sType		= VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
		.topology	= psoConfig.primTopology,
	};

	VkPipelineViewportStateCreateInfo viewportInfo = { 
		.sType			= VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
		.viewportCount	= 1,
		.scissorCount	= 1,
	};

	VkPipelineDynamicStateCreateInfo dynamicStateInfo = {
		.sType				= VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
		.dynamicStateCount	= ( u32 ) std::size( dynamicStates ),
		.pDynamicStates		= std::data( dynamicStates ),
	};

	VkPipelineRasterizationStateCreateInfo rasterInfo = { 
		.sType						= VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
		.depthClampEnable			= 0,
		.rasterizerDiscardEnable	= 0,
		.polygonMode				= psoConfig.polyMode,
		.cullMode					= psoConfig.cullFlags,
		.frontFace					= psoConfig.frontFace,
		.lineWidth					= 1.0f
	};

	// TODO: make it explicitly reverse Z
	VkPipelineDepthStencilStateCreateInfo depthStencilState = { 
		.sType					= VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
		.depthTestEnable		= psoConfig.depthTestEnable,
		.depthWriteEnable		= psoConfig.depthWrite,
		.depthCompareOp			= psoConfig.depthCompareOp,
		.depthBoundsTestEnable	= VK_TRUE,
		.minDepthBounds			= 0.0f,
		.maxDepthBounds			= 1.0f
	};

	VkPipelineColorBlendAttachmentState blendConfig = {
		.blendEnable			= psoConfig.blendCol,
		.srcColorBlendFactor	= psoConfig.srcColorBlendFactor,
		.dstColorBlendFactor	= psoConfig.dstColorBlendFactor,
		.colorBlendOp			= psoConfig.colorBlendOp,
		.srcAlphaBlendFactor	= psoConfig.srcAlphaBlendFactor,
		.dstAlphaBlendFactor	= psoConfig.dstAlphaBlendFactor,
		.alphaBlendOp			= psoConfig.alphaBlendOp,
		.colorWriteMask			= VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
			VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT
	};

	VkPipelineColorBlendStateCreateInfo colorBlendStateInfo = { 
		.sType				= VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
		.attachmentCount	= 1,
		.pAttachments		= &blendConfig,
	};

	VkPipelineMultisampleStateCreateInfo multisamplingInfo = { 
		.sType					= VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
		.rasterizationSamples	= VK_SAMPLE_COUNT_1_BIT,
	};

	VkPipelineRenderingCreateInfo renderingInfo = { 
		.sType						= VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
		.colorAttachmentCount		= ( u32 ) std::size( colorAttachmentFormats ),
		.pColorAttachmentFormats	= std::data( colorAttachmentFormats ),
		.depthAttachmentFormat		= depthAttachmentFormat,
	};

	VkPipelineVertexInputStateCreateInfo vtxInCreateInfo = { 
		.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO 
	};
	VkGraphicsPipelineCreateInfo pipelineInfo = {
		.sType					= VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
		.pNext					= &renderingInfo,
		.stageCount				= ( u32 ) std::size( shaderStages ),
		.pStages				= ( const VkPipelineShaderStageCreateInfo* ) std::data( shaderStages ),
		.pVertexInputState		= &vtxInCreateInfo,
		.pInputAssemblyState	= &inAsmStateInfo,
		.pViewportState			= &viewportInfo,
		.pRasterizationState	= &rasterInfo,
		.pMultisampleState		= &multisamplingInfo,
		.pDepthStencilState		= &depthStencilState,
		.pColorBlendState		= &colorBlendStateInfo,
		.pDynamicState			= &dynamicStateInfo,
		.layout					= vkPipelineLayout ? vkPipelineLayout : globalPipelineLayout,
		.basePipelineIndex		= -1
	};

	VkPipeline vkGfxPipeline;
	VK_CHECK( vkCreateGraphicsPipelines( device, nullptr, 1,
	    &pipelineInfo, nullptr, &vkGfxPipeline ) );

	return vkGfxPipeline;
}

vk_compute_pipeline vk_context::CreateComputePipeline( const vk_shader& shader )
{
	HT_ASSERT( ht::all( u32x3{} != shader.groupSize ) );

	VkPipelineShaderStageRequiredSubgroupSizeCreateInfo subgroupSizeInfo = {
		.sType					= VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO,
		.requiredSubgroupSize	= waveSize
	};

	VkPipelineShaderStageCreateInfo stage = { 
		.sType	= VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
		.pNext	= &subgroupSizeInfo,
		.stage	= VK_SHADER_STAGE_COMPUTE_BIT,
		.module = shader.module,
		.pName	= std::data( shader.entryPoint )
	};

	VkComputePipelineCreateInfo compPipelineInfo = { 
		.sType	= VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
		.stage	= stage,
		.layout = globalPipelineLayout
	};

	VkPipeline pipeline;
	VK_CHECK( vkCreateComputePipelines( device, 0, 1, &compPipelineInfo, 0, &pipeline ) );

	fixed_string<256> pipelineName = { "Pipeline_Comp_{}", shader.entryPoint };
	VkDbgNameObj( pipeline, device, ( const char* ) pipelineName );

	return { .hndl = pipeline, .groupSize = shader.groupSize };
}

VkSemaphore vk_context::CreateBinarySemaphore() { return VkMakeSemaphore( device, -1, nullptr ); }

desc_hndl32 vk_context::AllocDescriptorIdx( const vk_descriptor_info& rscDescInfo )
{
    descUpdatesLock.lock();
    defer{ descUpdatesLock.unlock(); };

	vk_desc_binding_t bindingSlot = VkDescTypeToBinding( rscDescInfo.descriptorType );
	HT_ASSERT( std::size( descBindingSlots ) > bindingSlot );

	desc_hndl32 descIdx = descBindingSlots[ bindingSlot ].AllocSlot();
	descPendingUpdates.push_back( { rscDescInfo, descIdx } );

	return descIdx;
}

void vk_context::FlushPendingDescriptorUpdates()
{
    descUpdatesLock.lock();
    defer{ descUpdatesLock.unlock(); };

	if( !std::size( descPendingUpdates ) ) return;

    linear_arena&   scratchPad  = pThreadCtx->scratchArenas[ 0 ];
    ht_mem_scope    memScope    = { scratchPad };

	std::span   writes      = ArenaNewArray<VkWriteDescriptorSet>( scratchPad, std::size( descPendingUpdates ) );
	u64         writeIdx    = 0;
	for( vk_descriptor_write& update : descPendingUpdates )
	{
	    const VkDescriptorImageInfo*    pImageInfo  = nullptr;
	    const VkDescriptorBufferInfo*   pBufferInfo = nullptr;

	    if( update.descInfo.rscType == vk_resource_type::BUFFER )
	    {
	        pBufferInfo = &update.descInfo.buff;
	    }
	    else if( update.descInfo.rscType == vk_resource_type::IMAGE )
	    {
	        pImageInfo = &update.descInfo.img;
	    }

	    VkDescriptorType        descType        = update.descInfo.descriptorType;
	    VkWriteDescriptorSet    writeEntryInfo  = {
	        .sType				= VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet				= descSet,
            .dstBinding			= VkDescTypeToBinding( descType ),
            .dstArrayElement	= update.hndl.slot,
            .descriptorCount	= 1,
            .descriptorType		= descType,
            .pImageInfo			= pImageInfo,
            .pBufferInfo		= pBufferInfo
        };

		writes[ writeIdx++ ] = writeEntryInfo;
	}

	vkUpdateDescriptorSets( device, ( u32 ) std::size( writes ),
	    std::data( writes ), 0, 0 );
	descPendingUpdates.resize( 0 );
}

void vk_context::FlushDeletionQueues( u64 frameIdx )
{
	for( vk_queue* pVkQ : { &gfxQueue, &copyQueue } )
	{
		u64 submitsDone = VkGetTimelineSemaValue( device, pVkQ->timelineSema );

		auto PfnIsRetired = [ submitsDone ]( const vk_cmd_pool& cmdPool ) { return cmdPool.waitVal <= submitsDone; };

		// NOTE: submitCount is monotonic under submitLock, so the front is the min; stop at the first live one
		for( vk_cmd_pool cmdPool = {}; pVkQ->pendingCbs.TryPopIf( cmdPool, PfnIsRetired ); )
		{
			VK_CHECK( vkResetCommandPool( device, cmdPool.pool, 0 ) );
			HT_ASSERT( pVkQ->freeCbs.TryPush( cmdPool ) );
		}
	}

	u64 frameSubmitsDone = VkGetTimelineSemaValue( device, gpuFrameTimeline.sema );

	// NOTE: since it's queue-like, we always start at begin() 
	// and advance until there's an entry not deletable this frame
	for( auto it = std::begin( rscDeletionQueue ); std::end( rscDeletionQueue ) != it; )
	{
		vk_resc_deletion& rsc = *it;
		if( frameSubmitsDone <= rsc.frameTimelineVal ) break;
		if( vk_resource_type::BUFFER ==  rsc.type )
		{
		    if( rsc.buff.hostVisible ) { vmaUnmapMemory( vmaAllocator, rsc.buff.alloc ); }
			vmaDestroyBuffer( vmaAllocator, rsc.buff.hndl, rsc.buff.alloc );
		}
		else if( vk_resource_type::IMAGE == rsc.type )
		{
			vkDestroyImageView( device, rsc.img.view, 0 );
			vmaDestroyImage( vmaAllocator, rsc.img.hndl, rsc.img.alloc );
		}
		it = rscDeletionQueue.erase( it );
	}
	for( auto it = std::begin( descDeletionQueue ); std::end( descDeletionQueue ) != it; )
	{
		auto[ timelineCounterVal, hndl ] = *it;
		if( frameSubmitsDone <= timelineCounterVal ) break;
		descBindingSlots[ hndl.type ].FreeSlot( hndl );
		it = descDeletionQueue.erase( it );
	}
}

// TODO: move Surface logic here so we can recreate
void vk_context::CreateSwapchain()
{
	// NOTE: rn we can't recreate the swapchain atm
	HT_ASSERT( !std::size( scImgs ) && ( VK_NULL_HANDLE == swapchain ) );

	u32					minNumImgs	= scConfig.minNumImgs;
	VkFormat			format		= scConfig.format;
	VkPresentModeKHR	presentMode = scConfig.presentMode;
	VkImageUsageFlags	imgUsage	= scConfig.imgUsage;

	vk_surface_info surfInfo = VkCheckSwapchainRequirementsAgainstSurface(
	    gpu, surf, format, presentMode, imgUsage, minNumImgs );

	HT_ASSERT( format == surfInfo.format );

	VkSwapchainCreateInfoKHR scInfo = { 
		.sType					= VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
		.surface				= surf,
		.minImageCount			= minNumImgs,
		.imageFormat			= surfInfo.format,
		.imageColorSpace		= surfInfo.colorSpace,
		.imageExtent			= surfInfo.currentExtent, // NOTE: will make "full screen"
		.imageArrayLayers		= 1,
		.imageUsage				= imgUsage,
		.imageSharingMode		= VK_SHARING_MODE_EXCLUSIVE,
		.queueFamilyIndexCount	= 1,
		.pQueueFamilyIndices	= &gfxQueue.familyIdx,
		.preTransform			= surfInfo.currentTransform,
		.compositeAlpha			= surfInfo.surfaceAlphaCompositeFlags,
		.presentMode			= presentMode,
		.clipped				= VK_TRUE,
		.oldSwapchain			= this->swapchain
	};

	VK_CHECK( vkCreateSwapchainKHR( device, &scInfo, nullptr, &this->swapchain ) );

	u32 scImgsNum = 0;
	VK_CHECK( vkGetSwapchainImagesKHR( device, this->swapchain, &scImgsNum, nullptr ) );

    inline_array<VkImage, 8> vkScImgs; // NOTE: already asserts on cap
    vkScImgs.resize( scImgsNum );
	VK_CHECK( vkGetSwapchainImagesKHR( device, this->swapchain, &scImgsNum, std::data( vkScImgs ) ) );

	scImgs.resize( 0 );

	for( u64 scii = 0; scii < scImgsNum; ++scii )
	{
		VkImage img = vkScImgs[ scii ];

		fixed_string<64> name = { "Img_Swapchain{}", scii };
		VkDbgNameObj( img, device, std::data( name ) );

		VkImageView view = VkMakeImgView( device, img, scInfo.imageFormat, 0, 1,
		    VK_IMAGE_VIEW_TYPE_2D, 0, 1 );

		scImgs.push_back( {
			.canPresentSema = VkMakeSemaphore( device, -1, nullptr ),
			.img = { 
				.hndl		= img,
				.view		= view,
				.usageFlags = scInfo.imageUsage,
				.format		= scInfo.imageFormat,
				.width		= scInfo.imageExtent.width,
				.height		= scInfo.imageExtent.height,
			},
			.writeDescIdx = AllocDescriptorIdx( vk_descriptor_info{ view, VK_IMAGE_LAYOUT_GENERAL } )
		} );
	}
}

inline vk_queue* VkContextGetQueueByType( vk_context& ctx, vk_queue_t queueType )
{
	switch( queueType )
	{
		case vk_queue_t::GFX:   return &ctx.gfxQueue;
		case vk_queue_t::COMP:  return &ctx.copyQueue;
	    //case vk_queue_t::COPY:  return &ctx.copyQueue;
	}

    HT_ASSERT( 0 && "Invalid queue type !" );
	return nullptr;
}

inline vk_cmd_pool VkMakeCmdPoolBuff( VkDevice vkDevice, u32 queueFamilyIdx )
{
    HT_ASSERT( ~u32( 0 ) != queueFamilyIdx );

    VkCommandPoolCreateInfo cmdPoolInfo = {
        .sType				= VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        // NOTE: hints the impl to use a single allocator for CBs for the whole pool;
        // we can't free individual CBs but we currently don't aim for that anyway
        .flags				= VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
        .queueFamilyIndex	= queueFamilyIdx
    };

    VkCommandPool cmdPool = nullptr;
    VK_CHECK( vkCreateCommandPool( vkDevice, &cmdPoolInfo, 0, &cmdPool ) );

    VkCommandBufferAllocateInfo cmdBuffAllocInfo = {
        .sType				= VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool		= cmdPool,
        .level				= VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1
    };

    VkCommandBuffer cmdBuff = nullptr;
    VK_CHECK( vkAllocateCommandBuffers( vkDevice, &cmdBuffAllocInfo, &cmdBuff ) );

    return { .pool = cmdPool, .buff = cmdBuff };
}

vk_command_buffer vk_context::AllocateCmdBufferForQueue( vk_queue_t queueType )
{
    vk_queue&   queue   = *VkContextGetQueueByType( *this, queueType );

    vk_cmd_pool cmdPool = {};
    if( !queue.freeCbs.TryPop( cmdPool ) )
    {
        cmdPool = VkMakeCmdPoolBuff( device, queue.familyIdx );
    }

	return {
	    .cmdPool                = cmdPool,
		.hndl					= cmdPool.buff,
		.bindlessPipelineLayout = ( vk_queue_t::GFX == queueType ) ? globalPipelineLayout   : VK_NULL_HANDLE,
		.bindlessDescriptorSet	= ( vk_queue_t::GFX == queueType ) ? descSet                : VK_NULL_HANDLE,
		.parentQueueId		    = queueType
	};
}

u64 vk_context::QueueSubmit(
	vk_queue&                               queue,
	const vk_command_buffer&                cb,
	std::span<const VkSemaphoreSubmitInfo>  waits,
	std::span<const VkSemaphoreSubmitInfo>  signals,
	VkFence                                 vkFence
) {
    HT_ASSERT( cb.parentQueueId == queue.queueType );

	queue.submitLock.lock();
    defer{ queue.submitLock.unlock(); };

	inline_array<VkSemaphoreSubmitInfo, 8> vecSignals = { std::from_range, signals };

	// NOTE: always signal ourselves
	queue.submitCount++;
	vecSignals.push_back( {
		.sType     = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
		.semaphore = queue.timelineSema,
		.value     = queue.submitCount,
		.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
	} );

	VkCommandBufferSubmitInfo cmdInfo = {
		.sType         = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
		.commandBuffer = cb.hndl,
	};

	VkSubmitInfo2 submitInfo = {
		.sType						= VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
		.waitSemaphoreInfoCount		= ( u32 ) std::size( waits ),
		.pWaitSemaphoreInfos		= std::data( waits ),
		.commandBufferInfoCount		= 1,
		.pCommandBufferInfos		= &cmdInfo,
		.signalSemaphoreInfoCount	= ( u32 ) std::size( vecSignals ),
		.pSignalSemaphoreInfos		= &vecSignals[ 0 ],
	};
	VK_CHECK( vkQueueSubmit2( queue.hndl, 1, &submitInfo, vkFence ) );

    // NOTE: this path can't ever be contended
    HT_ASSERT( queue.pendingCbs.TryPush( vk_cmd_pool{
        .pool = cb.cmdPool.pool, .buff = cb.cmdPool.buff, .waitVal = queue.submitCount } ) );

    return queue.submitCount; // NOTE: return this while under lock to make the submitCount "thread-safe"
}
