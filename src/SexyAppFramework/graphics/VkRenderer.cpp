/*
 * Copyright (C) 2026 Zhou Qiankang <wszqkzqk@qq.com>
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 *
 * This file is part of PvZ-Portable.
 */

#include "VkRenderer.h"

#include <algorithm>
#include <cstring>
#include <functional>
#include <unordered_map>

#include <SDL3/SDL.h>

#include <vulkan/vulkan.h>
#include <SDL3/SDL_vulkan.h>

#include "VkShaderSpirv.h"
#include "graphics/GLInterface.h"

using namespace Sexy;

// ---------------------------------------------------------------------------
// Vulkan entry points are linked through the import library
// (vulkan-1.lib on Windows, libvulkan.so on Android), so they are called
// directly instead of being resolved at runtime.
// ---------------------------------------------------------------------------

namespace
{

constexpr uint32_t kFramesInFlight = 2;
constexpr uint32_t kMaxDrawsPerFrame = 8192;

struct PushData
{
	float viewProj[16];
	float uvBounds[4];
	int32_t useTexture;
	int32_t clampUv;
	int32_t mixedBlend;
	int32_t pad;
};

static_assert(sizeof(PushData) == 96, "push constant layout mismatch");

static VkFormat ToVkTextureFormat(PixelFormat theFormat)
{
	switch (theFormat)
	{
	case PixelFormat_R5G6B5: return VK_FORMAT_R5G6B5_UNORM_PACK16;
	default:                 return VK_FORMAT_R8G8B8A8_UNORM;
	}
}

// PCI vendorID → 厂商名，用于输出与 Unity 的 Vulkan 启动日志一致的 vendor 字段。
static const char* VulkanVendorName(uint32_t theVendorID)
{
	switch (theVendorID)
	{
	case 0x1002: return "AMD";
	case 0x1010: return "Imagination Technologies";
	case 0x10DE: return "NVIDIA";
	case 0x13B5: return "ARM";
	case 0x5143: return "Qualcomm";
	case 0x8086: return "Intel";
	default:     return "Unknown";
	}
}

}

// ---------------------------------------------------------------------------
// Impl
// ---------------------------------------------------------------------------

struct VkRenderer::Impl
{
	struct Texture
	{
		VkImage			image = VK_NULL_HANDLE;
		VkImageView		view = VK_NULL_HANDLE;
		VkDeviceMemory	memory = VK_NULL_HANDLE;
		VkFormat		format = VK_FORMAT_UNDEFINED;
		int				width = 0;
		int				height = 0;
		bool			repeat = false;
		VkDescriptorSet	sets[2] = {};	// [nearest][linear]
	};

	struct Buffer
	{
		VkBuffer		buffer = VK_NULL_HANDLE;
		VkDeviceMemory	memory = VK_NULL_HANDLE;
		void*			mapped = nullptr;
		VkDeviceSize	capacity = 0;
	};

	struct FrameSlot
	{
		VkCommandPool		pool = VK_NULL_HANDLE;
		VkCommandBuffer		cmd = VK_NULL_HANDLE;
		VkFence				fence = VK_NULL_HANDLE;
		VkSemaphore			imageAvailable = VK_NULL_HANDLE;
		Buffer				vertexBuffer;
		Buffer				indexBuffer;
		Buffer				uploadStaging;	// texture upload staging; reused only after this slot's fence
	};

	struct Garbage
	{
		uint32_t		frame;
		VkImage			image;
		VkImageView		view;
		VkDeviceMemory	memory;
		VkDescriptorSet	sets[2];
	};

	// A texture update queued on the render thread. Uploads are collected and
	// copied to the GPU in a single submission at the start of the next frame
	// instead of one queue submit + fence wait per texture, which is what made
	// opening a new screen with many textures hitch.
	struct PendingUpload
	{
		uint32_t			handle = 0;
		int					width = 0;
		int					height = 0;
		PixelFormat			format = PixelFormat_Unknown;
		bool				create = false;
		bool				repeat = false;
		std::vector<uint8_t> data;
	};

	SDL_Window*						window = nullptr;
	VkInstance						instance = VK_NULL_HANDLE;
	VkSurfaceKHR					surface = VK_NULL_HANDLE;
	VkPhysicalDevice				physicalDevice = VK_NULL_HANDLE;
	VkDevice						device = VK_NULL_HANDLE;
	VkQueue							queue = VK_NULL_HANDLE;
	uint32_t						queueFamily = 0;

	VkSwapchainKHR					swapchain = VK_NULL_HANDLE;
	VkFormat						swapchainFormat = VK_FORMAT_UNDEFINED;
	VkPresentModeKHR				presentMode = VK_PRESENT_MODE_FIFO_KHR;
	VkExtent2D						swapchainExtent = {};
	std::vector<VkImage>			swapImages;
	std::vector<VkImageView>		swapViews;
	std::vector<VkFramebuffer>		framebuffers;
	std::vector<VkSemaphore>		presentSemaphores;	// [image] signaled by submit, waited by present
	bool							swapchainDirty = false;
	bool							surfaceLost = false;	// VkSurfaceKHR must be rebuilt from the native window

	VkRenderPass					renderPass = VK_NULL_HANDLE;
	VkDescriptorSetLayout			setLayout = VK_NULL_HANDLE;
	VkDescriptorPool				cachePool = VK_NULL_HANDLE;
	VkPipelineLayout				pipelineLayout = VK_NULL_HANDLE;
	VkPipeline						pipelines[3][2] = {};
	VkShaderModule					vertShader = VK_NULL_HANDLE;
	VkShaderModule					fragShader = VK_NULL_HANDLE;
	VkSampler						samplers[2][2] = {};	// [linear][repeat]
	Texture							dummyTexture;

	VkCommandPool					immediatePool = VK_NULL_HANDLE;
	VkFence							immediateFence = VK_NULL_HANDLE;
	Buffer							readbackStaging;	// staging used when a readback flushes queued uploads synchronously

	FrameSlot						frames[kFramesInFlight];
	uint32_t						frameSlot = 0;
	uint32_t						frameCounter = 0;

	// ---- frame diagnostics ------------------------------------------------
	// GPU timestamps are optional: some queue families report
	// timestampValidBits == 0, in which case only the CPU side is measured.
	bool							timestampsEnabled = false;
	VkQueryPool						timestampPool = VK_NULL_HANDLE;
	double							timestampPeriodMs = 0.0;
	uint32_t						swapchainRebuildCount = 0;

	uint32_t						statFrames = 0;
	uint64_t						statLastTick = 0;
	double							statGpuMs = 0.0;
	double							statGpuSamples = 0.0;
	double							statWaitMs = 0.0;
	double							statAcquireMs = 0.0;
	double							statRecordMs = 0.0;
	double							statTotalMs = 0.0;
	double							statDraws = 0.0;
	double							statVerts = 0.0;
	double							statIndices = 0.0;
	double							statUploads = 0.0;

	std::unordered_map<uint32_t, Texture>	textures;
	uint32_t								nextTextureId = 1;
	std::vector<Garbage>					garbage;
	std::vector<PendingUpload>				pendingUploads;

	uint32_t FindMemoryType(uint32_t typeBits, VkMemoryPropertyFlags props) const
	{
		VkPhysicalDeviceMemoryProperties memProps;
		vkGetPhysicalDeviceMemoryProperties(physicalDevice, &memProps);
		for (uint32_t i = 0; i < memProps.memoryTypeCount; i++)
		{
			if ((typeBits & (1u << i)) != 0
				&& (memProps.memoryTypes[i].propertyFlags & props) == props)
				return i;
		}
		return UINT32_MAX;
	}

	bool CreateBuffer(VkDeviceSize size, VkBufferUsageFlags usage,
					  VkMemoryPropertyFlags props, Buffer& out)
	{
		VkBufferCreateInfo info{};
		info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
		info.size = size;
		info.usage = usage;
		info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		if (vkCreateBuffer(device, &info, nullptr, &out.buffer) != VK_SUCCESS)
			return false;

		VkMemoryRequirements req;
		vkGetBufferMemoryRequirements(device, out.buffer, &req);
		uint32_t type = FindMemoryType(req.memoryTypeBits, props);
		if (type == UINT32_MAX)
			return false;

		VkMemoryAllocateInfo alloc{};
		alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
		alloc.allocationSize = req.size;
		alloc.memoryTypeIndex = type;
		if (vkAllocateMemory(device, &alloc, nullptr, &out.memory) != VK_SUCCESS)
			return false;
		if (vkBindBufferMemory(device, out.buffer, out.memory, 0) != VK_SUCCESS)
			return false;

		if ((props & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0)
		{
			if (vkMapMemory(device, out.memory, 0, VK_WHOLE_SIZE, 0, &out.mapped) != VK_SUCCESS)
				return false;
		}
		out.capacity = size;
		return true;
	}

	void DestroyBuffer(Buffer& buffer)
	{
		if (buffer.mapped != nullptr)
		{
			vkUnmapMemory(device, buffer.memory);
			buffer.mapped = nullptr;
		}
		if (buffer.buffer != VK_NULL_HANDLE)
			vkDestroyBuffer(device, buffer.buffer, nullptr);
		if (buffer.memory != VK_NULL_HANDLE)
			vkFreeMemory(device, buffer.memory, nullptr);
		buffer = Buffer{};
	}

	bool CreateImage(uint32_t width, uint32_t height, VkFormat format,
					 VkImageUsageFlags usage, VkImage& image, VkDeviceMemory& memory)
	{
		VkImageCreateInfo info{};
		info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
		info.imageType = VK_IMAGE_TYPE_2D;
		info.format = format;
		info.extent = { width, height, 1 };
		info.mipLevels = 1;
		info.arrayLayers = 1;
		info.samples = VK_SAMPLE_COUNT_1_BIT;
		info.tiling = VK_IMAGE_TILING_OPTIMAL;
		info.usage = usage;
		info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		if (vkCreateImage(device, &info, nullptr, &image) != VK_SUCCESS)
			return false;

		VkMemoryRequirements req;
		vkGetImageMemoryRequirements(device, image, &req);
		uint32_t type = FindMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
		if (type == UINT32_MAX)
			return false;

		VkMemoryAllocateInfo alloc{};
		alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
		alloc.allocationSize = req.size;
		alloc.memoryTypeIndex = type;
		if (vkAllocateMemory(device, &alloc, nullptr, &memory) != VK_SUCCESS)
			return false;
		return vkBindImageMemory(device, image, memory, 0) == VK_SUCCESS;
	}

	void DestroyTextureNow(Texture& tex)
	{
		FreeTextureSets(tex);
		if (tex.view != VK_NULL_HANDLE)
			vkDestroyImageView(device, tex.view, nullptr);
		if (tex.image != VK_NULL_HANDLE)
			vkDestroyImage(device, tex.image, nullptr);
		if (tex.memory != VK_NULL_HANDLE)
			vkFreeMemory(device, tex.memory, nullptr);
		tex = Texture{};
	}

	// Cached descriptor sets keep one binding per (texture, filter) so draws do
	// not allocate and rewrite a set every frame.
	void FreeTextureSets(Texture& tex)
	{
		VkDescriptorSet sets[2];
		uint32_t count = 0;
		if (tex.sets[0] != VK_NULL_HANDLE) sets[count++] = tex.sets[0];
		if (tex.sets[1] != VK_NULL_HANDLE) sets[count++] = tex.sets[1];
		if (count > 0 && cachePool != VK_NULL_HANDLE)
			vkFreeDescriptorSets(device, cachePool, count, sets);
		tex.sets[0] = VK_NULL_HANDLE;
		tex.sets[1] = VK_NULL_HANDLE;
	}

	VkDescriptorSet GetTextureSet(Texture& tex, bool linear)
	{
		VkDescriptorSet& set = tex.sets[linear ? 1 : 0];
		if (set != VK_NULL_HANDLE)
			return set;
		if (cachePool == VK_NULL_HANDLE || tex.view == VK_NULL_HANDLE || setLayout == VK_NULL_HANDLE)
			return VK_NULL_HANDLE;

		VkDescriptorSetAllocateInfo allocInfo{};
		allocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
		allocInfo.descriptorPool = cachePool;
		allocInfo.descriptorSetCount = 1;
		allocInfo.pSetLayouts = &setLayout;
		if (vkAllocateDescriptorSets(device, &allocInfo, &set) != VK_SUCCESS)
		{
			set = VK_NULL_HANDLE;
			return VK_NULL_HANDLE;
		}

		VkDescriptorImageInfo imageInfo{};
		imageInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		imageInfo.imageView = tex.view;
		imageInfo.sampler = samplers[linear ? 1 : 0][tex.repeat ? 1 : 0];

		VkWriteDescriptorSet write{};
		write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		write.dstSet = set;
		write.dstBinding = 0;
		write.descriptorCount = 1;
		write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		write.pImageInfo = &imageInfo;
		vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
		return set;
	}

	void TransitionImage(VkCommandBuffer cmd, VkImage image, VkImageLayout oldLayout,
						 VkImageLayout newLayout, VkAccessFlags srcAccess, VkAccessFlags dstAccess,
						 VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage)
	{
		VkImageMemoryBarrier barrier{};
		barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		barrier.oldLayout = oldLayout;
		barrier.newLayout = newLayout;
		barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		barrier.image = image;
		barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
		barrier.srcAccessMask = srcAccess;
		barrier.dstAccessMask = dstAccess;
		vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
	}

	bool ImmediateSubmit(const std::function<void(VkCommandBuffer)>& record)
	{
		// Submissions on the same queue are executed in order, so this transfer
		// cannot overlap the frame commands submitted before it. Waiting on its
		// own fence is enough; a device-wide idle would stall every frame that is
		// still in flight.
		VkCommandBuffer cmd = VK_NULL_HANDLE;
		VkCommandBufferAllocateInfo alloc{};
		alloc.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
		alloc.commandPool = immediatePool;
		alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		alloc.commandBufferCount = 1;
		if (vkAllocateCommandBuffers(device, &alloc, &cmd) != VK_SUCCESS)
			return false;

		VkCommandBufferBeginInfo begin{};
		begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
		begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
		vkBeginCommandBuffer(cmd, &begin);
		record(cmd);
		vkEndCommandBuffer(cmd);

		VkSubmitInfo submit{};
		submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
		submit.commandBufferCount = 1;
		submit.pCommandBuffers = &cmd;
		vkResetFences(device, 1, &immediateFence);
		if (vkQueueSubmit(queue, 1, &submit, immediateFence) != VK_SUCCESS)
		{
			vkFreeCommandBuffers(device, immediatePool, 1, &cmd);
			return false;
		}
		VkResult wait = vkWaitForFences(device, 1, &immediateFence, VK_TRUE, UINT64_MAX);
		vkFreeCommandBuffers(device, immediatePool, 1, &cmd);
		return wait == VK_SUCCESS;
	}

	void PurgeGarbage()
	{
		for (size_t i = 0; i < garbage.size();)
		{
			if (garbage[i].frame + kFramesInFlight <= frameCounter)
			{
				Garbage& g = garbage[i];
				for (VkDescriptorSet set : g.sets)
				{
					if (set != VK_NULL_HANDLE && cachePool != VK_NULL_HANDLE)
						vkFreeDescriptorSets(device, cachePool, 1, &set);
				}
				if (g.view != VK_NULL_HANDLE) vkDestroyImageView(device, g.view, nullptr);
				if (g.image != VK_NULL_HANDLE) vkDestroyImage(device, g.image, nullptr);
				if (g.memory != VK_NULL_HANDLE) vkFreeMemory(device, g.memory, nullptr);
				garbage[i] = garbage.back();
				garbage.pop_back();
			}
			else
				i++;
		}
	}

	// Applies all queued texture updates by recording the copies into the frame's
	// own command buffer, ahead of the render pass. Unlike the previous
	// ImmediateSubmit-based flush this needs no extra queue submission and no
	// fence wait, so the render thread is never serialized behind the GPU just
	// because a texture was uploaded. The per-slot staging buffer is only
	// rewritten after that slot's fence was waited, so in-flight frames never
	// see torn staging data. Host writes are made visible to the device by the
	// queue submission itself, so the staging copy needs no explicit barrier.
	bool RecordUploads(VkCommandBuffer cmd, Buffer& staging)
	{
		if (pendingUploads.empty())
			return true;

		struct Job
		{
			Texture*		texture;
			int				width;
			int				height;
			size_t			offset;
			size_t			size;
			const uint8_t*	data;
		};

		std::vector<Job> jobs;
		jobs.reserve(pendingUploads.size());

		size_t totalBytes = 0;
		for (PendingUpload& p : pendingUploads)
		{
			// DestroyTexture removes the pending entry of a destroyed texture, so
			// a queued upload with no mapped texture is a brand new texture.
			auto it = textures.find(p.handle);
			if (it == textures.end())
				it = textures.emplace(p.handle, Texture{}).first;

			Texture& texture = it->second;
			VkFormat format = ToVkTextureFormat(p.format);
			bool recreate = p.create || texture.image == VK_NULL_HANDLE
				|| texture.width != p.width || texture.height != p.height
				|| texture.format != format;

			if (recreate && texture.image != VK_NULL_HANDLE)
			{
				vkDeviceWaitIdle(device);
				DestroyTextureNow(texture);
			}

			if (recreate)
			{
				if (!CreateImage((uint32_t)p.width, (uint32_t)p.height, format,
								 VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT
								 | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
								 texture.image, texture.memory))
					continue;
				texture.format = format;
				texture.width = p.width;
				texture.height = p.height;
			}

			// A different address mode needs a different sampler, so cached
			// bindings still referenced by an in-flight frame are retired.
			if (texture.repeat != p.repeat
				&& (texture.sets[0] != VK_NULL_HANDLE || texture.sets[1] != VK_NULL_HANDLE))
			{
				Garbage g{};
				g.frame = frameCounter;
				g.sets[0] = texture.sets[0];
				g.sets[1] = texture.sets[1];
				garbage.push_back(g);
				texture.sets[0] = VK_NULL_HANDLE;
				texture.sets[1] = VK_NULL_HANDLE;
			}
			texture.repeat = p.repeat;

			size_t pixelSize = (format == VK_FORMAT_R5G6B5_UNORM_PACK16) ? 2u : 4u;
			size_t size = (size_t)p.width * (size_t)p.height * pixelSize;
			// Keep every copy offset aligned to 4 bytes (texel alignment).
			totalBytes = (totalBytes + 7u) & ~(size_t)7u;
			jobs.push_back({ &texture, p.width, p.height, totalBytes, size, p.data.data() });
			totalBytes += size;
		}

		if (jobs.empty())
		{
			pendingUploads.clear();
			return true;
		}

		if (staging.buffer == VK_NULL_HANDLE || staging.capacity < totalBytes)
		{
			if (staging.buffer != VK_NULL_HANDLE)
				DestroyBuffer(staging);
			VkDeviceSize capacity = totalBytes > (size_t)(1u << 20) ? (VkDeviceSize)totalBytes : (VkDeviceSize)(1u << 20);
			if (!CreateBuffer(capacity, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
							  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
							  staging))
			{
				pendingUploads.clear();
				return false;
			}
		}

		uint8_t* dst = static_cast<uint8_t*>(staging.mapped);
		for (const Job& job : jobs)
			memcpy(dst + job.offset, job.data, job.size);

		for (const Job& job : jobs)
		{
			TransitionImage(cmd, job.texture->image, VK_IMAGE_LAYOUT_UNDEFINED,
							VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
							0, VK_ACCESS_TRANSFER_WRITE_BIT,
							VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);

			VkBufferImageCopy region{};
			region.bufferOffset = (VkDeviceSize)job.offset;
			region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
			region.imageExtent = { (uint32_t)job.width, (uint32_t)job.height, 1 };
			vkCmdCopyBufferToImage(cmd, staging.buffer, job.texture->image,
								   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

			TransitionImage(cmd, job.texture->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
							VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
							VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
							VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
		}

		for (const Job& job : jobs)
		{
			Texture& texture = *job.texture;
			if (texture.view == VK_NULL_HANDLE && texture.image != VK_NULL_HANDLE)
			{
				VkImageViewCreateInfo viewInfo{};
				viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
				viewInfo.image = texture.image;
				viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
				viewInfo.format = texture.format;
				viewInfo.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
				vkCreateImageView(device, &viewInfo, nullptr, &texture.view);
			}
		}

		statUploads += (double)pendingUploads.size();
		pendingUploads.clear();
		return true;
	}

	void DestroySwapchain()
	{
		for (VkSemaphore sem : presentSemaphores)
			vkDestroySemaphore(device, sem, nullptr);
		presentSemaphores.clear();
		for (VkFramebuffer fb : framebuffers)
			vkDestroyFramebuffer(device, fb, nullptr);
		framebuffers.clear();
		for (VkImageView view : swapViews)
			vkDestroyImageView(device, view, nullptr);
		swapViews.clear();
		swapImages.clear();
		if (swapchain != VK_NULL_HANDLE)
			vkDestroySwapchainKHR(device, swapchain, nullptr);
		swapchain = VK_NULL_HANDLE;
	}

	bool ChooseSurfaceFormat(VkSurfaceFormatKHR& chosen)
	{
		uint32_t formatCount = 0;
		if (vkGetPhysicalDeviceSurfaceFormatsKHR(physicalDevice, surface, &formatCount, nullptr) != VK_SUCCESS
			|| formatCount == 0)
			return false;

		std::vector<VkSurfaceFormatKHR> formats(formatCount);
		vkGetPhysicalDeviceSurfaceFormatsKHR(physicalDevice, surface, &formatCount, formats.data());

		chosen = { VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR };
		for (const auto& f : formats)
		{
			if ((f.format == VK_FORMAT_B8G8R8A8_UNORM || f.format == VK_FORMAT_R8G8B8A8_UNORM)
				&& f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
			{
				chosen = f;
				break;
			}
		}
		return true;
	}

	bool ChoosePresentMode(VkPresentModeKHR& chosen)
	{
		uint32_t count = 0;
		if (vkGetPhysicalDeviceSurfacePresentModesKHR(physicalDevice, surface, &count, nullptr) != VK_SUCCESS
			|| count == 0)
		{
			chosen = VK_PRESENT_MODE_FIFO_KHR;
			return true;
		}

		std::vector<VkPresentModeKHR> modes(count);
		vkGetPhysicalDeviceSurfacePresentModesKHR(physicalDevice, surface, &count, modes.data());

#ifdef __ANDROID__
		// Vsync on Android: FIFO presents in lockstep with the display refresh.
		// The game loop is already capped at ~100 fps on a 120 Hz panel, so
		// mailbox's "present as soon as ready" only wastes power and makes frame
		// pacing jitter without any visible benefit.
		(void)modes;
		chosen = VK_PRESENT_MODE_FIFO_KHR;
#else
		// Mailbox presents as soon as a frame is ready instead of waiting for the
		// next vblank, which is what OpenGL's swap interval 1 effectively does on
		// Android through its multi-buffered queue. Strict FIFO halves or quarters
		// the frame rate whenever a frame misses a deadline.
		chosen = VK_PRESENT_MODE_FIFO_KHR;
		for (VkPresentModeKHR mode : modes)
		{
			if (mode == VK_PRESENT_MODE_MAILBOX_KHR)
			{
				chosen = mode;
				break;
			}
		}
#endif
		return true;
	}

	bool CreateSwapchain()
	{
		VkSurfaceCapabilitiesKHR caps;
		if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physicalDevice, surface, &caps) != VK_SUCCESS)
			return false;

		VkSurfaceFormatKHR chosen{};
		if (!ChooseSurfaceFormat(chosen))
			return false;
		swapchainFormat = chosen.format;

		if (!ChoosePresentMode(presentMode))
			return false;

		// Render in the application's own orientation and let the presentation
		// engine apply the device rotation (identity pre-transform), which is what
		// Android needs for its 90/270 degree surface transforms.
		const bool rotated = (caps.currentTransform
			& (VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR | VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR)) != 0;
		VkExtent2D minExtent = caps.minImageExtent;
		VkExtent2D maxExtent = caps.maxImageExtent;
		VkExtent2D extent = caps.currentExtent;
		if (rotated || extent.width == UINT32_MAX)
		{
			int w = 0, h = 0;
			SDL_GetWindowSizeInPixels(window, &w, &h);
			extent.width = (uint32_t)std::max(w, 1);
			extent.height = (uint32_t)std::max(h, 1);
			if (rotated)
			{
				std::swap(minExtent.width, minExtent.height);
				std::swap(maxExtent.width, maxExtent.height);
			}
		}
		extent.width = std::clamp(extent.width, minExtent.width, maxExtent.width);
		extent.height = std::clamp(extent.height, minExtent.height, maxExtent.height);
		swapchainExtent = extent;

		uint32_t imageCount = caps.minImageCount + 1;
		if (caps.maxImageCount > 0 && imageCount > caps.maxImageCount)
			imageCount = caps.maxImageCount;

		VkSwapchainCreateInfoKHR info{};
		info.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
		info.flags = 0;
		info.surface = surface;
		info.minImageCount = imageCount;
		info.imageFormat = chosen.format;
		info.imageColorSpace = chosen.colorSpace;
		info.imageExtent = extent;
		info.imageArrayLayers = 1;
		info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
		info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
		info.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
		info.compositeAlpha = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)
			? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR : VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
		info.presentMode = presentMode;
		info.clipped = VK_TRUE;

		if (vkCreateSwapchainKHR(device, &info, nullptr, &swapchain) != VK_SUCCESS)
			return false;

		uint32_t count = 0;
		vkGetSwapchainImagesKHR(device, swapchain, &count, nullptr);
		swapImages.resize(count);
		if (count == 0 || vkGetSwapchainImagesKHR(device, swapchain, &count, swapImages.data()) != VK_SUCCESS)
			return false;

		++swapchainRebuildCount;
		{
			int windowW = 0, windowH = 0;
			SDL_GetWindowSizeInPixels(window, &windowW, &windowH);
			Sexy::LogInfoLn(
				"Vulkan swapchain #{}: {}x{} (requested {} images, got {}), format {}, presentMode {}, "
				"preTransform identity, currentTransform 0x{:x}, caps.currentExtent {}x{}, caps.min {}x{}, caps.max {}x{}, "
				"window {}x{}, compositeAlpha 0x{:x}",
				swapchainRebuildCount, extent.width, extent.height, imageCount, count,
				(int)chosen.format, (int)presentMode, (unsigned)caps.currentTransform,
				caps.currentExtent.width, caps.currentExtent.height,
				caps.minImageExtent.width, caps.minImageExtent.height,
				caps.maxImageExtent.width, caps.maxImageExtent.height,
				windowW, windowH, (unsigned)info.compositeAlpha);
		}

		swapViews.resize(count, VK_NULL_HANDLE);
		framebuffers.resize(count, VK_NULL_HANDLE);
		for (uint32_t i = 0; i < count; i++)
		{
			VkImageViewCreateInfo viewInfo{};
			viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
			viewInfo.image = swapImages[i];
			viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
			viewInfo.format = swapchainFormat;
			viewInfo.components = { VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
									VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY };
			viewInfo.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
			if (vkCreateImageView(device, &viewInfo, nullptr, &swapViews[i]) != VK_SUCCESS)
				return false;

			VkFramebufferCreateInfo fbInfo{};
			fbInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
			fbInfo.renderPass = renderPass;
			fbInfo.attachmentCount = 1;
			fbInfo.pAttachments = &swapViews[i];
			fbInfo.width = extent.width;
			fbInfo.height = extent.height;
			fbInfo.layers = 1;
			if (vkCreateFramebuffer(device, &fbInfo, nullptr, &framebuffers[i]) != VK_SUCCESS)
				return false;
		}

		presentSemaphores.resize(count, VK_NULL_HANDLE);
		for (uint32_t i = 0; i < count; i++)
		{
			VkSemaphoreCreateInfo semInfo{};
			semInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
			if (vkCreateSemaphore(device, &semInfo, nullptr, &presentSemaphores[i]) != VK_SUCCESS)
				return false;
		}

		return true;
	}

	bool RecreateSwapchain()
	{
		// Rebuilds are expected to be rare (resize/rotation/background resume).
		// If the swapchain is rebuilt every frame this log is the first evidence:
		// it shows the stale extent next to the window size that triggered it.
		const uint32_t nextRebuild = swapchainRebuildCount + 1;
		if (nextRebuild <= 5 || nextRebuild % 100 == 0)
		{
			int windowW = 0, windowH = 0;
			SDL_GetWindowSizeInPixels(window, &windowW, &windowH);
			Sexy::LogInfoLn("Vulkan: rebuilding swapchain (swapchain {}x{}, window {}x{}, dirty {})",
							swapchainExtent.width, swapchainExtent.height, windowW, windowH,
							swapchainDirty ? 1 : 0);
		}

		vkDeviceWaitIdle(device);
		DestroySwapchain();
		if (!CreateSwapchain())
		{
			swapchainDirty = true;
			return false;
		}
		swapchainDirty = false;
		return true;
	}

	// Rebuilds the VkSurfaceKHR from the window's current native handle and then
	// recreates the swapchain. Needed on Android because the ANativeWindow is
	// torn down while backgrounded; the old surface can never present again.
	bool RecreateSurface()
	{
		if (device == VK_NULL_HANDLE)
			return false;

		vkDeviceWaitIdle(device);
		DestroySwapchain();

		if (surface != VK_NULL_HANDLE)
		{
			vkDestroySurfaceKHR(instance, surface, nullptr);
			surface = VK_NULL_HANDLE;
		}
		if (!CreateWindowSurface())
		{
			swapchainDirty = true;
			return false;	// surfaceLost stays set, retried next frame
		}
		if (!CreateSwapchain())
		{
			swapchainDirty = true;
			return false;	// retry the full rebuild on the next frame
		}
		swapchainDirty = false;
		surfaceLost = false;
		return true;
	}

	bool CreateRenderPass()
	{
		VkAttachmentDescription color{};
		color.format = swapchainFormat;
		color.samples = VK_SAMPLE_COUNT_1_BIT;
		color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
		color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
		color.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		color.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

		VkAttachmentReference colorRef{ 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };

		VkSubpassDescription subpass{};
		subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
		subpass.colorAttachmentCount = 1;
		subpass.pColorAttachments = &colorRef;

		VkSubpassDependency deps[2] = {};
		deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
		deps[0].dstSubpass = 0;
		deps[0].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		deps[0].srcAccessMask = 0;
		deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
		deps[1].srcSubpass = 0;
		deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
		deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		deps[1].dstStageMask = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
		deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
		deps[1].dstAccessMask = 0;

		VkRenderPassCreateInfo info{};
		info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
		info.attachmentCount = 1;
		info.pAttachments = &color;
		info.subpassCount = 1;
		info.pSubpasses = &subpass;
		info.dependencyCount = 2;
		info.pDependencies = deps;
		return vkCreateRenderPass(device, &info, nullptr, &renderPass) == VK_SUCCESS;
	}

	void DestroyPipelines()
	{
		for (auto& row : pipelines)
			for (VkPipeline& pipeline : row)
			{
				if (pipeline != VK_NULL_HANDLE)
					vkDestroyPipeline(device, pipeline, nullptr);
				pipeline = VK_NULL_HANDLE;
			}
		if (pipelineLayout != VK_NULL_HANDLE)
			vkDestroyPipelineLayout(device, pipelineLayout, nullptr);
		pipelineLayout = VK_NULL_HANDLE;
		if (setLayout != VK_NULL_HANDLE)
			vkDestroyDescriptorSetLayout(device, setLayout, nullptr);
		setLayout = VK_NULL_HANDLE;
		if (vertShader != VK_NULL_HANDLE)
			vkDestroyShaderModule(device, vertShader, nullptr);
		vertShader = VK_NULL_HANDLE;
		if (fragShader != VK_NULL_HANDLE)
			vkDestroyShaderModule(device, fragShader, nullptr);
		fragShader = VK_NULL_HANDLE;
	}

	bool CreatePipelines()
	{
		VkDescriptorSetLayoutBinding binding{};
		binding.binding = 0;
		binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		binding.descriptorCount = 1;
		binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;

		VkDescriptorSetLayoutCreateInfo setInfo{};
		setInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
		setInfo.bindingCount = 1;
		setInfo.pBindings = &binding;
		if (vkCreateDescriptorSetLayout(device, &setInfo, nullptr, &setLayout) != VK_SUCCESS)
			return false;

		VkPushConstantRange push{};
		push.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
		push.offset = 0;
		push.size = sizeof(PushData);

		VkPipelineLayoutCreateInfo layoutInfo{};
		layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
		layoutInfo.setLayoutCount = 1;
		layoutInfo.pSetLayouts = &setLayout;
		layoutInfo.pushConstantRangeCount = 1;
		layoutInfo.pPushConstantRanges = &push;
		if (vkCreatePipelineLayout(device, &layoutInfo, nullptr, &pipelineLayout) != VK_SUCCESS)
			return false;

		VkShaderModuleCreateInfo shaderInfo{};
		shaderInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
		shaderInfo.codeSize = kPvzvertSpirvSize;
		shaderInfo.pCode = kPvzvertSpirv;
		if (vkCreateShaderModule(device, &shaderInfo, nullptr, &vertShader) != VK_SUCCESS)
			return false;
		shaderInfo.codeSize = kPvzfragSpirvSize;
		shaderInfo.pCode = kPvzfragSpirv;
		if (vkCreateShaderModule(device, &shaderInfo, nullptr, &fragShader) != VK_SUCCESS)
			return false;

		VkPipelineShaderStageCreateInfo stages[2] = {};
		stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
		stages[0].module = vertShader;
		stages[0].pName = "main";
		stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
		stages[1].module = fragShader;
		stages[1].pName = "main";

		VkVertexInputBindingDescription vertexBinding{};
		vertexBinding.binding = 0;
		vertexBinding.stride = sizeof(GLVertex);
		vertexBinding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;

		VkVertexInputAttributeDescription attributes[3] = {};
		attributes[0] = { 0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0 };
		attributes[1] = { 1, 0, VK_FORMAT_R8G8B8A8_UNORM, sizeof(float) * 3 };
		attributes[2] = { 2, 0, VK_FORMAT_R32G32_SFLOAT, sizeof(float) * 3 + sizeof(uint32_t) };

		VkPipelineVertexInputStateCreateInfo vertexInput{};
		vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
		vertexInput.vertexBindingDescriptionCount = 1;
		vertexInput.pVertexBindingDescriptions = &vertexBinding;
		vertexInput.vertexAttributeDescriptionCount = 3;
		vertexInput.pVertexAttributeDescriptions = attributes;

		VkPipelineViewportStateCreateInfo viewportState{};
		viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
		viewportState.viewportCount = 1;
		viewportState.scissorCount = 1;

		VkPipelineRasterizationStateCreateInfo raster{};
		raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
		raster.polygonMode = VK_POLYGON_MODE_FILL;
		raster.cullMode = VK_CULL_MODE_NONE;
		raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
		raster.lineWidth = 1.0f;

		VkPipelineMultisampleStateCreateInfo multisample{};
		multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
		multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

		VkPipelineColorBlendAttachmentState blendAttachment{};
		blendAttachment.blendEnable = VK_TRUE;
		blendAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT
			| VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
		blendAttachment.colorBlendOp = VK_BLEND_OP_ADD;
		blendAttachment.alphaBlendOp = VK_BLEND_OP_ADD;

		VkPipelineColorBlendStateCreateInfo blendState{};
		blendState.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
		blendState.attachmentCount = 1;
		blendState.pAttachments = &blendAttachment;

		VkDynamicState dynamicStates[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
		VkPipelineDynamicStateCreateInfo dynamic{};
		dynamic.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
		dynamic.dynamicStateCount = 2;
		dynamic.pDynamicStates = dynamicStates;

		VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
		inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;

		VkGraphicsPipelineCreateInfo pipelineInfo{};
		pipelineInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
		pipelineInfo.stageCount = 2;
		pipelineInfo.pStages = stages;
		pipelineInfo.pVertexInputState = &vertexInput;
		pipelineInfo.pInputAssemblyState = &inputAssembly;
		pipelineInfo.pViewportState = &viewportState;
		pipelineInfo.pRasterizationState = &raster;
		pipelineInfo.pMultisampleState = &multisample;
		pipelineInfo.pColorBlendState = &blendState;
		pipelineInfo.pDynamicState = &dynamic;
		pipelineInfo.layout = pipelineLayout;
		pipelineInfo.renderPass = renderPass;
		pipelineInfo.subpass = 0;

		struct BlendDesc { VkBlendFactor src; VkBlendFactor dst; };
		const BlendDesc blendDescs[3] = {
			{ VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA },
			{ VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE },
			{ VK_BLEND_FACTOR_ONE,       VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA },
		};

		for (int blend = 0; blend < 3; blend++)
		{
			blendAttachment.srcColorBlendFactor = blendDescs[blend].src;
			blendAttachment.dstColorBlendFactor = blendDescs[blend].dst;
			blendAttachment.srcAlphaBlendFactor = blendDescs[blend].src;
			blendAttachment.dstAlphaBlendFactor = blendDescs[blend].dst;

			for (int line = 0; line < 2; line++)
			{
				inputAssembly.topology = line ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST
											  : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
				if (vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &pipelineInfo,
											  nullptr, &pipelines[blend][line]) != VK_SUCCESS)
					return false;
			}
		}
		return true;
	}

	bool CreateSamplers()
	{
		for (int linear = 0; linear < 2; linear++)
		{
			for (int repeat = 0; repeat < 2; repeat++)
			{
				VkSamplerCreateInfo info{};
				info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
				info.magFilter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
				info.minFilter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
				info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
				info.addressModeU = repeat ? VK_SAMPLER_ADDRESS_MODE_REPEAT : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
				info.addressModeV = info.addressModeU;
				info.addressModeW = info.addressModeU;
				info.minLod = 0.0f;
				info.maxLod = 0.0f;
				info.borderColor = VK_BORDER_COLOR_INT_OPAQUE_BLACK;
				if (vkCreateSampler(device, &info, nullptr, &samplers[linear][repeat]) != VK_SUCCESS)
					return false;
			}
		}
		return true;
	}

	bool CreateFrameResources()
	{
		for (FrameSlot& slot : frames)
		{
			VkCommandPoolCreateInfo poolInfo{};
			poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
			poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
			poolInfo.queueFamilyIndex = queueFamily;
			if (vkCreateCommandPool(device, &poolInfo, nullptr, &slot.pool) != VK_SUCCESS)
				return false;

			VkCommandBufferAllocateInfo alloc{};
			alloc.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
			alloc.commandPool = slot.pool;
			alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
			alloc.commandBufferCount = 1;
			if (vkAllocateCommandBuffers(device, &alloc, &slot.cmd) != VK_SUCCESS)
				return false;

			VkSemaphoreCreateInfo semInfo{};
			semInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
			if (vkCreateSemaphore(device, &semInfo, nullptr, &slot.imageAvailable) != VK_SUCCESS)
				return false;

			VkFenceCreateInfo fenceInfo{};
			fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
			fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
			if (vkCreateFence(device, &fenceInfo, nullptr, &slot.fence) != VK_SUCCESS)
				return false;
		}

		if (timestampsEnabled)
		{
			VkQueryPoolCreateInfo queryInfo{};
			queryInfo.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
			queryInfo.queryType = VK_QUERY_TYPE_TIMESTAMP;
			queryInfo.queryCount = kFramesInFlight * 2;
			if (vkCreateQueryPool(device, &queryInfo, nullptr, &timestampPool) != VK_SUCCESS)
			{
				timestampPool = VK_NULL_HANDLE;
				timestampsEnabled = false;
			}
		}
		return true;
	}

	bool CreateDescriptorCache()
	{
		constexpr uint32_t kMaxCachedSets = 4096;

		VkDescriptorPoolSize size{};
		size.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		size.descriptorCount = kMaxCachedSets;

		VkDescriptorPoolCreateInfo info{};
		info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
		info.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
		info.maxSets = kMaxCachedSets;
		info.poolSizeCount = 1;
		info.pPoolSizes = &size;
		return vkCreateDescriptorPool(device, &info, nullptr, &cachePool) == VK_SUCCESS;
	}

	bool EnsureBuffer(Buffer& buffer, VkDeviceSize required, VkBufferUsageFlags usage)
	{
		if (buffer.buffer != VK_NULL_HANDLE && buffer.capacity >= required)
			return true;

		DestroyBuffer(buffer);
		VkDeviceSize capacity = 1 << 16;
		while (capacity < required)
			capacity <<= 1;
		return CreateBuffer(capacity, usage,
							VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
							buffer);
	}

	bool CreateDummyTexture()
	{
		dummyTexture.format = VK_FORMAT_R8G8B8A8_UNORM;
		dummyTexture.width = 1;
		dummyTexture.height = 1;
		const uint32_t white = 0xFFFFFFFFu;
		if (!CreateImage(1, 1, dummyTexture.format,
						 VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
						 dummyTexture.image, dummyTexture.memory))
			return false;

		Buffer staging;
		if (!CreateBuffer(4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
						  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, staging))
			return false;
		memcpy(staging.mapped, &white, 4);

		bool ok = ImmediateSubmit([&](VkCommandBuffer cmd) {
			TransitionImage(cmd, dummyTexture.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
						   0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
			VkBufferImageCopy region{};
			region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
			region.imageExtent = { 1, 1, 1 };
			vkCmdCopyBufferToImage(cmd, staging.buffer, dummyTexture.image,
								   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
			TransitionImage(cmd, dummyTexture.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
							VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
							VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
							VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
		});
		DestroyBuffer(staging);
		if (!ok)
			return false;

		VkImageViewCreateInfo viewInfo{};
		viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
		viewInfo.image = dummyTexture.image;
		viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
		viewInfo.format = dummyTexture.format;
		viewInfo.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
		return vkCreateImageView(device, &viewInfo, nullptr, &dummyTexture.view) == VK_SUCCESS;
	}

	// Creates a VkSurfaceKHR from the window's current native handle. SDL creates
	// the platform-specific surface internally (Win32, Android, ...). Called on
	// first init and again whenever the native window is replaced (Android
	// background/foreground transitions).
	bool CreateWindowSurface()
	{
		if (!SDL_Vulkan_CreateSurface(window, instance, nullptr, &surface))
		{
			Sexy::LogErrorLn("Vulkan: failed to create the window surface: {}", SDL_GetError());
			return false;
		}
		return true;
	}

	bool CreateInstance()
	{
		uint32_t apiVersion = VK_API_VERSION_1_0;
		if (vkEnumerateInstanceVersion(&apiVersion) != VK_SUCCESS)
			apiVersion = VK_API_VERSION_1_0;
		if (VK_VERSION_MAJOR(apiVersion) < 1
			|| (VK_VERSION_MAJOR(apiVersion) == 1 && VK_VERSION_MINOR(apiVersion) < 1))
		{
			Sexy::LogErrorLn("Vulkan: runtime does not support Vulkan 1.1.");
			return false;
		}

		// Let SDL report the instance extensions its window backend needs
		// (VK_KHR_surface plus the platform surface extension).
		Uint32 extensionCount = 0;
		const char* const* extensionNames = SDL_Vulkan_GetInstanceExtensions(&extensionCount);
		if (extensionNames == nullptr)
		{
			Sexy::LogErrorLn("Vulkan: failed to query instance extensions: {}", SDL_GetError());
			return false;
		}
		std::vector<const char*> extensions(extensionNames, extensionNames + extensionCount);

		VkApplicationInfo app{};
		app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
		app.pApplicationName = "PvZ Portable";
		app.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
		app.pEngineName = "SexyAppFramework";
		app.engineVersion = VK_MAKE_VERSION(1, 0, 0);
		app.apiVersion = VK_API_VERSION_1_1;

		VkInstanceCreateInfo info{};
		info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
		info.pApplicationInfo = &app;
		info.enabledExtensionCount = extensionCount;
		info.ppEnabledExtensionNames = extensions.empty() ? nullptr : extensions.data();

		VkResult result = vkCreateInstance(&info, nullptr, &instance);
		if (result != VK_SUCCESS)
		{
			Sexy::LogErrorLn("Vulkan: vkCreateInstance failed ({})", (int)result);
			return false;
		}

		return CreateWindowSurface();
	}

	bool PickPhysicalDevice()
	{
		uint32_t count = 0;
		if (vkEnumeratePhysicalDevices(instance, &count, nullptr) != VK_SUCCESS || count == 0)
		{
			Sexy::LogErrorLn("Vulkan: no physical devices found.");
			return false;
		}
		std::vector<VkPhysicalDevice> devices(count);
		vkEnumeratePhysicalDevices(instance, &count, devices.data());

		int bestScore = -1;
		VkPhysicalDevice best = VK_NULL_HANDLE;
		uint32_t bestFamily = 0;

		for (VkPhysicalDevice dev : devices)
		{
			uint32_t familyCount = 0;
			vkGetPhysicalDeviceQueueFamilyProperties(dev, &familyCount, nullptr);
			std::vector<VkQueueFamilyProperties> families(familyCount);
			vkGetPhysicalDeviceQueueFamilyProperties(dev, &familyCount, families.data());

			for (uint32_t i = 0; i < familyCount; i++)
			{
				if ((families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) == 0)
					continue;
				VkBool32 present = VK_FALSE;
				vkGetPhysicalDeviceSurfaceSupportKHR(dev, i, surface, &present);
				if (present != VK_TRUE)
					continue;

				VkPhysicalDeviceProperties props;
				vkGetPhysicalDeviceProperties(dev, &props);
				if (props.apiVersion < VK_API_VERSION_1_1)
					continue;

				int score = (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) ? 3
						  : (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) ? 2 : 1;
				if (score > bestScore)
				{
					bestScore = score;
					best = dev;
					bestFamily = i;
				}
			}
		}

		if (best == VK_NULL_HANDLE)
		{
			Sexy::LogErrorLn("Vulkan: no device with Vulkan 1.1 graphics/present support.");
			return false;
		}

		physicalDevice = best;
		queueFamily = bestFamily;

		VkPhysicalDeviceProperties props;
		vkGetPhysicalDeviceProperties(physicalDevice, &props);
		// GPU 信息：与 Unity 的 Vulkan 启动日志保持一致
		const uint32_t requestedApi = VK_API_VERSION_1_1;   // 与 CreateInstance 中 app.apiVersion 相同
		Sexy::LogInfoLn("Vulkan API version {}.{}.{} ({}.{}.{} supported by driver, {}.{}.{} requested)",
			VK_VERSION_MAJOR(requestedApi), VK_VERSION_MINOR(requestedApi), VK_VERSION_PATCH(requestedApi),
			VK_VERSION_MAJOR(props.apiVersion), VK_VERSION_MINOR(props.apiVersion), VK_VERSION_PATCH(props.apiVersion),
			VK_VERSION_MAJOR(requestedApi), VK_VERSION_MINOR(requestedApi), VK_VERSION_PATCH(requestedApi));
		Sexy::LogInfoLn("Vulkan vendor=[{}] id=[{:04x}]", VulkanVendorName(props.vendorID), props.vendorID);
		Sexy::LogInfoLn("Vulkan renderer=[{}] id=[{:04x}]", props.deviceName, props.deviceID);
		Sexy::LogInfoLn("Vulkan device type {}", (int)props.deviceType);
		// driverVersion 是 uint32，Unity 同时打印十六进制与有符号十进制（高位为 1 时是负数）
		Sexy::LogInfoLn("Vulkan driverversion=[0x{:08x}] uint=[{}]", props.driverVersion, (int32_t)props.driverVersion);
		return true;
	}

	bool CreateDevice()
	{
		uint32_t extensionCount = 0;
		vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &extensionCount, nullptr);
		std::vector<VkExtensionProperties> extensions(extensionCount);
		vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &extensionCount, extensions.data());

		bool hasSwapchain = false;
		for (const auto& ext : extensions)
		{
			if (strcmp(ext.extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME) == 0)
			{
				hasSwapchain = true;
				break;
			}
		}
		if (!hasSwapchain)
		{
			Sexy::LogErrorLn("Vulkan: VK_KHR_swapchain is not supported.");
			return false;
		}

		float priority = 1.0f;
		VkDeviceQueueCreateInfo queueInfo{};
		queueInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
		queueInfo.queueFamilyIndex = queueFamily;
		queueInfo.queueCount = 1;
		queueInfo.pQueuePriorities = &priority;

		const char* deviceExtensions[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };

		VkDeviceCreateInfo info{};
		info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
		info.queueCreateInfoCount = 1;
		info.pQueueCreateInfos = &queueInfo;
		info.enabledExtensionCount = 1;
		info.ppEnabledExtensionNames = deviceExtensions;

		if (vkCreateDevice(physicalDevice, &info, nullptr, &device) != VK_SUCCESS)
		{
			Sexy::LogErrorLn("Vulkan: vkCreateDevice failed.");
			return false;
		}

		vkGetDeviceQueue(device, queueFamily, 0, &queue);
		return queue != VK_NULL_HANDLE;
	}

	void DestroyAll()
	{
		if (device != VK_NULL_HANDLE)
			vkDeviceWaitIdle(device);

		pendingUploads.clear();

		if (device != VK_NULL_HANDLE)
		{
			for (auto& entry : textures)
				DestroyTextureNow(entry.second);
			textures.clear();
			DestroyTextureNow(dummyTexture);
		}
		else
		{
			textures.clear();
			dummyTexture = Texture{};
		}

		for (Garbage& g : garbage)
		{
			if (g.view != VK_NULL_HANDLE) vkDestroyImageView(device, g.view, nullptr);
			if (g.image != VK_NULL_HANDLE) vkDestroyImage(device, g.image, nullptr);
			if (g.memory != VK_NULL_HANDLE) vkFreeMemory(device, g.memory, nullptr);
		}
		garbage.clear();

		if (device != VK_NULL_HANDLE)
		{
			for (FrameSlot& slot : frames)
			{
				DestroyBuffer(slot.vertexBuffer);
				DestroyBuffer(slot.indexBuffer);
				DestroyBuffer(slot.uploadStaging);
				if (slot.imageAvailable != VK_NULL_HANDLE) vkDestroySemaphore(device, slot.imageAvailable, nullptr);
				if (slot.fence != VK_NULL_HANDLE) vkDestroyFence(device, slot.fence, nullptr);
				if (slot.pool != VK_NULL_HANDLE) vkDestroyCommandPool(device, slot.pool, nullptr);
				slot = FrameSlot{};
			}

			if (cachePool != VK_NULL_HANDLE)
				vkDestroyDescriptorPool(device, cachePool, nullptr);
			cachePool = VK_NULL_HANDLE;

			if (timestampPool != VK_NULL_HANDLE)
				vkDestroyQueryPool(device, timestampPool, nullptr);
			timestampPool = VK_NULL_HANDLE;

			for (auto& row : samplers)
				for (VkSampler& sampler : row)
				{
					if (sampler != VK_NULL_HANDLE) vkDestroySampler(device, sampler, nullptr);
					sampler = VK_NULL_HANDLE;
				}

			if (immediateFence != VK_NULL_HANDLE) vkDestroyFence(device, immediateFence, nullptr);
			if (immediatePool != VK_NULL_HANDLE) vkDestroyCommandPool(device, immediatePool, nullptr);
			immediateFence = VK_NULL_HANDLE;
			immediatePool = VK_NULL_HANDLE;
			DestroyBuffer(readbackStaging);
		}

		DestroySwapchain();
		if (device != VK_NULL_HANDLE)
			DestroyPipelines();
		if (renderPass != VK_NULL_HANDLE && device != VK_NULL_HANDLE)
			vkDestroyRenderPass(device, renderPass, nullptr);
		renderPass = VK_NULL_HANDLE;

		if (device != VK_NULL_HANDLE)
		{
			vkDestroyDevice(device, nullptr);
			device = VK_NULL_HANDLE;
			queue = VK_NULL_HANDLE;
		}

		if (surface != VK_NULL_HANDLE && instance != VK_NULL_HANDLE)
			vkDestroySurfaceKHR(instance, surface, nullptr);
		surface = VK_NULL_HANDLE;

		if (instance != VK_NULL_HANDLE)
		{
			vkDestroyInstance(instance, nullptr);
			instance = VK_NULL_HANDLE;
		}
	}
};

// ---------------------------------------------------------------------------
// VkRenderer
// ---------------------------------------------------------------------------

VkRenderer::VkRenderer()
	: mImpl(std::make_unique<Impl>())
{
	for (int i = 0; i < 16; i++)
		mProjection[i] = (i % 5 == 0) ? 1.0f : 0.0f;
}

VkRenderer::~VkRenderer()
{
	Shutdown();
}

bool VkRenderer::Init(SDL_Window* theWindow)
{
	mImpl->window = theWindow;

	if (!mImpl->CreateInstance())
		return false;
	if (!mImpl->PickPhysicalDevice())
		return false;
	if (!mImpl->CreateDevice())
		return false;

	VkPhysicalDeviceProperties props;
	vkGetPhysicalDeviceProperties(mImpl->physicalDevice, &props);
	mMaxTextureSize = (int)std::min<uint32_t>(props.limits.maxImageDimension2D, 16384);

	// GPU frame timing needs a queue family that can write timestamps.
	{
		uint32_t familyCount = 0;
		vkGetPhysicalDeviceQueueFamilyProperties(mImpl->physicalDevice, &familyCount, nullptr);
		std::vector<VkQueueFamilyProperties> families(familyCount);
		vkGetPhysicalDeviceQueueFamilyProperties(mImpl->physicalDevice, &familyCount, families.data());
		mImpl->timestampsEnabled = mImpl->queueFamily < familyCount
			&& families[mImpl->queueFamily].timestampValidBits > 0
			&& props.limits.timestampPeriod > 0.0f;
		mImpl->timestampPeriodMs = (double)props.limits.timestampPeriod * 0.000001;
		Sexy::LogInfoLn("Vulkan: GPU timestamps {} (period {:.6f} ns)",
						mImpl->timestampsEnabled ? "enabled" : "unavailable",
						(double)props.limits.timestampPeriod);
	}

	// The render pass needs the swapchain format, so pick it before creating it.
	VkSurfaceFormatKHR chosenFormat{};
	if (!mImpl->ChooseSurfaceFormat(chosenFormat))
	{
		Sexy::LogErrorLn("Vulkan: failed to query the surface format.");
		return false;
	}
	mImpl->swapchainFormat = chosenFormat.format;

	if (!mImpl->CreateRenderPass())
	{
		Sexy::LogErrorLn("Vulkan: failed to create the render pass.");
		return false;
	}
	if (!mImpl->CreateSwapchain())
	{
		Sexy::LogErrorLn("Vulkan: failed to create the swapchain.");
		return false;
	}
	if (!mImpl->CreatePipelines())
	{
		Sexy::LogErrorLn("Vulkan: failed to create pipelines.");
		return false;
	}
	if (!mImpl->CreateSamplers())
	{
		Sexy::LogErrorLn("Vulkan: failed to create samplers.");
		return false;
	}

	VkCommandPoolCreateInfo poolInfo{};
	poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
	poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
	poolInfo.queueFamilyIndex = mImpl->queueFamily;
	if (vkCreateCommandPool(mImpl->device, &poolInfo, nullptr, &mImpl->immediatePool) != VK_SUCCESS)
		return false;

	VkFenceCreateInfo fenceInfo{};
	fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
	fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
	if (vkCreateFence(mImpl->device, &fenceInfo, nullptr, &mImpl->immediateFence) != VK_SUCCESS)
		return false;

	if (!mImpl->CreateFrameResources())
	{
		Sexy::LogErrorLn("Vulkan: failed to create frame resources.");
		return false;
	}

	if (!mImpl->CreateDescriptorCache())
	{
		Sexy::LogErrorLn("Vulkan: failed to create the descriptor pool.");
		return false;
	}

	if (!mImpl->CreateDummyTexture())
	{
		Sexy::LogErrorLn("Vulkan: failed to create the fallback texture.");
		return false;
	}

	mInitialized = true;
	return true;
}

void VkRenderer::Shutdown()
{
	if (mImpl)
		mImpl->DestroyAll();
	mInitialized = false;
}

void VkRenderer::SetProjection(const float theMatrix[16])
{
	memcpy(mProjection, theMatrix, sizeof(mProjection));
}

void VkRenderer::SetViewport(int x, int y, int w, int h)
{
	mViewportX = x;
	mViewportY = y;
	mViewportW = w;
	mViewportH = h;
}

void VkRenderer::AddBatch(const GLVertex* theVertices, int theNumVertices,
						  const GfxDrawCommand* theCommands, int theNumCommands)
{
	if (theNumVertices <= 0 || theNumCommands <= 0)
		return;

	// The main thread emits several batches per frame (every mid-frame flush),
	// while mVertices accumulates across batches. Index the new batch from its
	// own base so each draw still addresses its own vertex range.
	const uint32_t vertexBase = (uint32_t)mVertices.size();
	mVertices.insert(mVertices.end(), theVertices, theVertices + theNumVertices);

	for (int c = 0; c < theNumCommands; c++)
	{
		const GfxDrawCommand& command = theCommands[c];
		if (command.count <= 0)
			continue;

		uint32_t indexOffset = (uint32_t)mIndices.size();
		bool lines = false;
		bool indexed = true;
		const uint32_t first = vertexBase + (uint32_t)command.first;

		switch (command.topology)
		{
		case GfxTopology::Triangles:
			// A triangle list needs no indices: draw it non-indexed instead of
			// generating a 0,1,2... index run and uploading it every frame.
			indexed = false;
			break;

		case GfxTopology::TriangleStrip:
			for (int i = 0; i + 2 < command.count; i++)
			{
				mIndices.push_back(first + (uint32_t)i);
				mIndices.push_back(first + (uint32_t)i + 1);
				mIndices.push_back(first + (uint32_t)i + 2);
			}
			break;

		case GfxTopology::TriangleFan:
			for (int i = 1; i + 1 < command.count; i++)
			{
				mIndices.push_back(first);
				mIndices.push_back(first + (uint32_t)i);
				mIndices.push_back(first + (uint32_t)i + 1);
			}
			break;

		case GfxTopology::Lines:
			lines = true;
			for (int i = 0; i + 1 < command.count; i++)
			{
				mIndices.push_back(first + (uint32_t)i);
				mIndices.push_back(first + (uint32_t)i + 1);
			}
			break;
		}

		uint32_t count = indexed ? (uint32_t)mIndices.size() - indexOffset : (uint32_t)command.count;
		if (count == 0)
			continue;

		DrawRecord record;
		record.first = indexed ? indexOffset : first;
		record.count = count;
		record.indexed = indexed;
		record.lines = lines;
		record.state = command.state;
		mDraws.push_back(record);
	}
}

void VkRenderer::Present()
{
	if (!mInitialized || mImpl->device == VK_NULL_HANDLE)
	{
		mVertices.clear();
		mIndices.clear();
		mDraws.clear();
		return;
	}

	Impl& impl = *mImpl;

	// Diagnostics: SDL_GetPerformanceFrequency is constant for the process.
	static const uint64_t kTickRate = SDL_GetPerformanceFrequency();
	const uint64_t frameStartTicks = SDL_GetPerformanceCounter();
	uint64_t fenceDoneTicks = frameStartTicks;
	uint64_t acquireDoneTicks = frameStartTicks;
	uint64_t recordDoneTicks = frameStartTicks;

	int drawableW = 0, drawableH = 0;
	SDL_GetWindowSizeInPixels(impl.window, &drawableW, &drawableH);
	if (drawableW <= 0 || drawableH <= 0)
	{
		mVertices.clear();
		mIndices.clear();
		mDraws.clear();
		return;
	}

	// While the app is minimized/hidden (including an Android background pause)
	// the presentation engine stops consuming images. Acquiring the next image
	// would block the render thread, so skip presenting entirely; the surface is
	// rebuilt on resume before rendering continues.
	if ((SDL_GetWindowFlags(impl.window) & SDL_WINDOW_MINIMIZED) != 0)
	{
		mVertices.clear();
		mIndices.clear();
		mDraws.clear();
		return;
	}

	// The window surface was invalidated (e.g. Android returned from the
	// background). Rebuild it before rendering; if the new native window is not
	// ready yet, retry on the next frame instead of presenting to a dead surface.
	if (impl.surfaceLost && !impl.RecreateSurface())
	{
		mVertices.clear();
		mIndices.clear();
		mDraws.clear();
		return;
	}

	// Texture updates queued since the previous frame are recorded into this
	// frame's command buffer after the slot fence has been waited (see below),
	// so they cost no extra submission and no GPU round trip.
	if (impl.swapchainDirty
		|| impl.swapchainExtent.width != (uint32_t)drawableW
		|| impl.swapchainExtent.height != (uint32_t)drawableH)
	{
		if (!impl.RecreateSwapchain())
		{
			mVertices.clear();
			mIndices.clear();
			mDraws.clear();
			return;
		}
	}

	Impl::FrameSlot& slot = impl.frames[impl.frameSlot];

	{
		VkResult wait = vkWaitForFences(impl.device, 1, &slot.fence, VK_TRUE, UINT64_MAX);
		if (wait != VK_SUCCESS)
		{
			mVertices.clear();
			mIndices.clear();
			mDraws.clear();
			return;
		}
	}

	fenceDoneTicks = SDL_GetPerformanceCounter();

	// The fence above guarantees the previous submission on this slot has finished,
	// so its timestamp pair is readable now and describes the previous frame.
	if (impl.timestampsEnabled)
	{
		uint64_t stamps[2] = { 0, 0 };
		if (vkGetQueryPoolResults(impl.device, impl.timestampPool, impl.frameSlot * 2, 2,
								  sizeof(stamps), stamps, sizeof(uint64_t),
								  VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
		{
			impl.statGpuMs += (double)(stamps[1] - stamps[0]) * impl.timestampPeriodMs;
			impl.statGpuSamples += 1.0;
		}
	}

	impl.PurgeGarbage();

	uint32_t imageIndex = 0;
	// A finite timeout keeps a lost/dead surface from blocking the render thread
	// forever, which would otherwise hang rendering permanently.
	constexpr uint64_t kAcquireTimeoutNs = 1000000000ull;
	VkResult acquire = vkAcquireNextImageKHR(impl.device, impl.swapchain, kAcquireTimeoutNs,
											 slot.imageAvailable, VK_NULL_HANDLE, &imageIndex);
	if (acquire == VK_ERROR_OUT_OF_DATE_KHR)
	{
		if (!impl.RecreateSwapchain())
		{
			mVertices.clear();
			mIndices.clear();
			mDraws.clear();
			return;
		}
		acquire = vkAcquireNextImageKHR(impl.device, impl.swapchain, kAcquireTimeoutNs,
										slot.imageAvailable, VK_NULL_HANDLE, &imageIndex);
	}
	if (acquire == VK_ERROR_SURFACE_LOST_KHR)
	{
		// Rebuild the surface and swapchain on the next frame.
		impl.surfaceLost = true;
		impl.swapchainDirty = true;
		mVertices.clear();
		mIndices.clear();
		mDraws.clear();
		return;
	}
	if (acquire == VK_TIMEOUT)
	{
		// No image became available in time: try a rebuild on the next frame.
		impl.swapchainDirty = true;
		mVertices.clear();
		mIndices.clear();
		mDraws.clear();
		return;
	}
	if (acquire != VK_SUCCESS && acquire != VK_SUBOPTIMAL_KHR)
	{
		mVertices.clear();
		mIndices.clear();
		mDraws.clear();
		return;
	}

	acquireDoneTicks = SDL_GetPerformanceCounter();

	vkResetCommandPool(impl.device, slot.pool, 0);

	VkDeviceSize vertexBytes = mVertices.size() * sizeof(GLVertex);
	VkDeviceSize indexBytes = mIndices.size() * sizeof(uint32_t);
	if (!impl.EnsureBuffer(slot.vertexBuffer, std::max<VkDeviceSize>(vertexBytes, 4),
						   VK_BUFFER_USAGE_VERTEX_BUFFER_BIT)
		|| !impl.EnsureBuffer(slot.indexBuffer, std::max<VkDeviceSize>(indexBytes, 4),
							  VK_BUFFER_USAGE_INDEX_BUFFER_BIT))
	{
		mVertices.clear();
		mIndices.clear();
		mDraws.clear();
		return;
	}

	if (vertexBytes > 0 && slot.vertexBuffer.mapped != nullptr)
		memcpy(slot.vertexBuffer.mapped, mVertices.data(), (size_t)vertexBytes);
	if (indexBytes > 0 && slot.indexBuffer.mapped != nullptr)
		memcpy(slot.indexBuffer.mapped, mIndices.data(), (size_t)indexBytes);

	VkCommandBufferBeginInfo begin{};
	begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	vkBeginCommandBuffer(slot.cmd, &begin);

	if (impl.timestampsEnabled)
	{
		const uint32_t queryBase = impl.frameSlot * 2;
		vkCmdResetQueryPool(slot.cmd, impl.timestampPool, queryBase, 2);
		vkCmdWriteTimestamp(slot.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, impl.timestampPool, queryBase);
	}

	// Uploads are recorded ahead of the render pass so freshly uploaded textures
	// are in SHADER_READ_ONLY_OPTIMAL before any draw samples them.
	impl.RecordUploads(slot.cmd, slot.uploadStaging);

	if (vertexBytes > 0 || indexBytes > 0)
	{
		VkBufferMemoryBarrier barriers[2] = {};
		barriers[0].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
		barriers[0].srcAccessMask = VK_ACCESS_HOST_WRITE_BIT;
		barriers[0].dstAccessMask = VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT;
		barriers[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		barriers[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		barriers[0].buffer = slot.vertexBuffer.buffer;
		barriers[0].offset = 0;
		barriers[0].size = VK_WHOLE_SIZE;
		barriers[1] = barriers[0];
		barriers[1].dstAccessMask = VK_ACCESS_INDEX_READ_BIT;
		barriers[1].buffer = slot.indexBuffer.buffer;

		vkCmdPipelineBarrier(slot.cmd, VK_PIPELINE_STAGE_HOST_BIT,
							 VK_PIPELINE_STAGE_VERTEX_INPUT_BIT, 0,
							 0, nullptr, 2, barriers, 0, nullptr);
	}

	VkClearValue clearValue{};
	clearValue.color = { { 0.0f, 0.0f, 0.0f, 1.0f } };

	VkRenderPassBeginInfo passBegin{};
	passBegin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
	passBegin.renderPass = impl.renderPass;
	passBegin.framebuffer = impl.framebuffers[imageIndex];
	passBegin.renderArea = { { 0, 0 }, impl.swapchainExtent };
	passBegin.clearValueCount = 1;
	passBegin.pClearValues = &clearValue;
	vkCmdBeginRenderPass(slot.cmd, &passBegin, VK_SUBPASS_CONTENTS_INLINE);

	if (!mDraws.empty())
	{
		int vx = mViewportX, vy = mViewportY, vw = mViewportW, vh = mViewportH;
		if (vw <= 0 || vh <= 0)
		{
			vx = 0;
			vy = 0;
			vw = (int)impl.swapchainExtent.width;
			vh = (int)impl.swapchainExtent.height;
		}

		VkViewport viewport{ (float)vx, (float)vy, (float)vw, (float)vh, 0.0f, 1.0f };
		VkRect2D scissor{ { 0, 0 }, impl.swapchainExtent };
		vkCmdSetViewport(slot.cmd, 0, 1, &viewport);
		vkCmdSetScissor(slot.cmd, 0, 1, &scissor);

		VkDeviceSize offset = 0;
		vkCmdBindVertexBuffers(slot.cmd, 0, 1, &slot.vertexBuffer.buffer, &offset);
		vkCmdBindIndexBuffer(slot.cmd, slot.indexBuffer.buffer, 0, VK_INDEX_TYPE_UINT32);

		// Consecutive draws frequently share pipeline/texture/uniform state.
		// Skipping redundant binds and pushes keeps the per-draw cost down on
		// tile-based mobile GPUs, where descriptor binds are not free.
		VkPipeline boundPipeline = VK_NULL_HANDLE;
		VkDescriptorSet boundSet = VK_NULL_HANDLE;
		PushData lastPush{};
		bool pushValid = false;

		for (const DrawRecord& draw : mDraws)
		{
			const GfxDrawState& state = draw.state;

			Impl::Texture* texture = &impl.dummyTexture;
			if (state.useTexture && state.texture != 0)
			{
				auto it = impl.textures.find(state.texture);
				if (it != impl.textures.end())
					texture = &it->second;
			}

			VkDescriptorSet descriptorSet = impl.GetTextureSet(*texture, state.filter);
			if (descriptorSet != VK_NULL_HANDLE && descriptorSet != boundSet)
			{
				vkCmdBindDescriptorSets(slot.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
										impl.pipelineLayout, 0, 1, &descriptorSet, 0, nullptr);
				boundSet = descriptorSet;
			}

			int blend = (int)state.blend;
			if (blend < 0 || blend > 2)
				blend = 0;
			VkPipeline pipeline = impl.pipelines[blend][draw.lines ? 1 : 0];
			if (pipeline != boundPipeline)
			{
				vkCmdBindPipeline(slot.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
				boundPipeline = pipeline;
			}

			PushData push{};
			memcpy(push.viewProj, mProjection, sizeof(push.viewProj));
			memcpy(push.uvBounds, state.uvBounds, sizeof(push.uvBounds));
			push.useTexture = state.useTexture;
			push.clampUv = state.clampUv;
			push.mixedBlend = state.mixedBlend;
			if (!pushValid || memcmp(&push, &lastPush, sizeof(PushData)) != 0)
			{
				vkCmdPushConstants(slot.cmd, impl.pipelineLayout,
								   VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
								   0, sizeof(push), &push);
				lastPush = push;
				pushValid = true;
			}

			if (draw.indexed)
				vkCmdDrawIndexed(slot.cmd, draw.count, 1, draw.first, 0, 0);
			else
				vkCmdDraw(slot.cmd, draw.count, 1, draw.first, 0);
		}
	}

	vkCmdEndRenderPass(slot.cmd);
	if (impl.timestampsEnabled)
		vkCmdWriteTimestamp(slot.cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
							impl.timestampPool, impl.frameSlot * 2 + 1);
	vkEndCommandBuffer(slot.cmd);
	recordDoneTicks = SDL_GetPerformanceCounter();

	VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	VkSubmitInfo submit{};
	submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
	submit.waitSemaphoreCount = 1;
	submit.pWaitSemaphores = &slot.imageAvailable;
	submit.pWaitDstStageMask = &waitStage;
	submit.commandBufferCount = 1;
	submit.pCommandBuffers = &slot.cmd;
	submit.signalSemaphoreCount = 1;
	submit.pSignalSemaphores = &impl.presentSemaphores[imageIndex];

	vkResetFences(impl.device, 1, &slot.fence);
	if (vkQueueSubmit(impl.queue, 1, &submit, slot.fence) != VK_SUCCESS)
	{
		mVertices.clear();
		mIndices.clear();
		mDraws.clear();
		return;
	}

	VkPresentInfoKHR present{};
	present.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
	present.waitSemaphoreCount = 1;
	present.pWaitSemaphores = &impl.presentSemaphores[imageIndex];
	present.swapchainCount = 1;
	present.pSwapchains = &impl.swapchain;
	present.pImageIndices = &imageIndex;

	VkResult presentResult = vkQueuePresentKHR(impl.queue, &present);
	// VK_SUBOPTIMAL_KHR is only a hint. On Android the surface keeps reporting it
	// because the app renders with an identity pre-transform and lets the
	// compositor rotate the image; recreating the swapchain every frame would
	// stall the GPU. Only an actually out-of-date surface needs a rebuild.
	if (presentResult == VK_ERROR_SURFACE_LOST_KHR)
	{
		impl.surfaceLost = true;
		impl.swapchainDirty = true;
	}
	else if (presentResult == VK_ERROR_OUT_OF_DATE_KHR)
		impl.swapchainDirty = true;

	// ---- frame statistics -------------------------------------------------
	{
		constexpr uint64_t kStatsIntervalMs = 2000;
		const double kMsPerTick = 1000.0 / (double)kTickRate;
		const uint64_t endTicks = SDL_GetPerformanceCounter();

		impl.statFrames++;
		impl.statWaitMs += (double)(fenceDoneTicks - frameStartTicks) * kMsPerTick;
		impl.statAcquireMs += (double)(acquireDoneTicks - fenceDoneTicks) * kMsPerTick;
		impl.statRecordMs += (double)(recordDoneTicks - acquireDoneTicks) * kMsPerTick;
		impl.statTotalMs += (double)(endTicks - frameStartTicks) * kMsPerTick;
		impl.statDraws += (double)mDraws.size();
		impl.statVerts += (double)mVertices.size();
		impl.statIndices += (double)mIndices.size();

		const uint64_t nowTick = SDL_GetTicks();
		if (impl.statLastTick == 0)
			impl.statLastTick = nowTick;
		else if (nowTick - impl.statLastTick >= kStatsIntervalMs)
		{
			const double frames = (double)(impl.statFrames > 0 ? impl.statFrames : 1);
			const double seconds = (double)(nowTick - impl.statLastTick) / 1000.0;
			const double gpuMs = impl.statGpuSamples > 0.0 ? impl.statGpuMs / impl.statGpuSamples : 0.0;

			Sexy::LogInfoLn(
				"Vulkan frame: {:.1f} fps | draws {:.1f} verts {:.0f} idx {:.0f} | gpu {:.2f} ms | "
				"wait {:.2f} ms | acquire {:.2f} ms | record {:.2f} ms | total {:.2f} ms | uploads {:.2f}/frame",
				frames / seconds,
				impl.statDraws / frames, impl.statVerts / frames, impl.statIndices / frames,
				gpuMs,
				impl.statWaitMs / frames, impl.statAcquireMs / frames,
				impl.statRecordMs / frames, impl.statTotalMs / frames,
				impl.statUploads / frames);

			impl.statFrames = 0;
			impl.statLastTick = nowTick;
			impl.statGpuMs = 0.0;
			impl.statGpuSamples = 0.0;
			impl.statWaitMs = 0.0;
			impl.statAcquireMs = 0.0;
			impl.statRecordMs = 0.0;
			impl.statTotalMs = 0.0;
			impl.statDraws = 0.0;
			impl.statVerts = 0.0;
			impl.statIndices = 0.0;
			impl.statUploads = 0.0;
		}
	}

	impl.frameSlot = (impl.frameSlot + 1) % kFramesInFlight;
	impl.frameCounter++;

	mVertices.clear();
	mIndices.clear();
	mDraws.clear();
}

void VkRenderer::InvalidateSurface()
{
	if (!mInitialized || mImpl->device == VK_NULL_HANDLE)
		return;

	// Only flags the surface; the actual rebuild happens on the render thread at
	// the start of the next frame, where it can be retried until the new native
	// window is available.
	mImpl->surfaceLost = true;
}

uint32_t VkRenderer::CreateTexture()
{
	if (!mInitialized)
		return 0;
	return mImpl->nextTextureId++;
}

void VkRenderer::UploadTexture(uint32_t theHandle, int theWidth, int theHeight, PixelFormat theFormat,
							   bool theCreate, bool theRepeat, const void* theData)
{
	if (!mInitialized || theHandle == 0 || theWidth <= 0 || theHeight <= 0 || theData == nullptr)
		return;

	Impl& impl = *mImpl;

	// Queue the update; it is applied in one batched GPU submission at the start
	// of the next frame. Copying the pixels here keeps the caller's buffer from
	// going out of scope before the flush runs.
	Impl::PendingUpload upload;
	upload.handle = theHandle;
	upload.width = theWidth;
	upload.height = theHeight;
	upload.format = theFormat;
	upload.create = theCreate;
	upload.repeat = theRepeat;
	size_t pixelSize = (theFormat == PixelFormat_R5G6B5) ? 2u : 4u;
	size_t dataSize = (size_t)theWidth * (size_t)theHeight * pixelSize;
	upload.data.assign(static_cast<const uint8_t*>(theData),
					   static_cast<const uint8_t*>(theData) + dataSize);

	// Coalesce repeated updates of the same texture within one frame so a
	// screen that redraws a texture several times only uploads it once.
	for (Impl::PendingUpload& pending : impl.pendingUploads)
	{
		if (pending.handle == theHandle)
		{
			pending = std::move(upload);
			return;
		}
	}
	impl.pendingUploads.push_back(std::move(upload));
}

void VkRenderer::DestroyTexture(uint32_t theHandle)
{
	if (!mInitialized || theHandle == 0)
		return;

	// Drop any queued upload for this texture before it is destroyed.
	auto& pending = mImpl->pendingUploads;
	for (size_t i = 0; i < pending.size();)
	{
		if (pending[i].handle == theHandle)
			pending.erase(pending.begin() + i);
		else
			i++;
	}

	auto it = mImpl->textures.find(theHandle);
	if (it == mImpl->textures.end())
		return;

	Impl::Garbage garbage;
	garbage.frame = mImpl->frameCounter;
	garbage.image = it->second.image;
	garbage.view = it->second.view;
	garbage.memory = it->second.memory;
	garbage.sets[0] = it->second.sets[0];
	garbage.sets[1] = it->second.sets[1];
	it->second.sets[0] = VK_NULL_HANDLE;
	it->second.sets[1] = VK_NULL_HANDLE;
	mImpl->garbage.push_back(garbage);
	mImpl->textures.erase(it);
}

bool VkRenderer::ReadbackTexture(uint32_t theHandle, int x, int y, int w, int h,
								 std::vector<uint32_t>& theOut)
{
	if (!mInitialized || theHandle == 0 || w <= 0 || h <= 0)
		return false;

	// A readback must observe the latest pixels, so apply queued uploads first.
	// This synchronous path is only taken by readbacks (screen recovery), never
	// by the per-frame upload flush.
	if (!mImpl->pendingUploads.empty())
	{
		Impl& implRef = *mImpl;
		if (!implRef.ImmediateSubmit([&](VkCommandBuffer cmd) {
				implRef.RecordUploads(cmd, implRef.readbackStaging); }))
			return false;
	}

	auto it = mImpl->textures.find(theHandle);
	if (it == mImpl->textures.end())
		return false;

	Impl& impl = *mImpl;
	Impl::Texture& texture = it->second;
	size_t pixelSize = (texture.format == VK_FORMAT_R5G6B5_UNORM_PACK16) ? 2 : 4;
	VkDeviceSize dataSize = (VkDeviceSize)w * h * pixelSize;

	Impl::Buffer staging;
	if (!impl.CreateBuffer(dataSize, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
						   VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, staging))
		return false;

	bool ok = impl.ImmediateSubmit([&](VkCommandBuffer cmd) {
		impl.TransitionImage(cmd, texture.image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
							 VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
							 VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT,
							 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);

		VkBufferImageCopy region{};
		region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
		region.imageOffset = { x, y, 0 };
		region.imageExtent = { (uint32_t)w, (uint32_t)h, 1 };
		vkCmdCopyImageToBuffer(cmd, texture.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
							   staging.buffer, 1, &region);

		impl.TransitionImage(cmd, texture.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
							 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
							 VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT,
							 VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
	});

	if (ok)
	{
		theOut.resize((size_t)w * h);
		const uint8_t* src = (const uint8_t*)staging.mapped;
		if (texture.format == VK_FORMAT_R5G6B5_UNORM_PACK16)
		{
			const uint16_t* src16 = (const uint16_t*)src;
			for (size_t i = 0; i < theOut.size(); i++)
			{
				uint16_t v = src16[i];
				uint32_t r = ((v >> 11) & 0x1F) * 255 / 31;
				uint32_t g = ((v >> 5) & 0x3F) * 255 / 63;
				uint32_t b = (v & 0x1F) * 255 / 31;
				theOut[i] = r | (g << 8) | (b << 16) | (255u << 24);
			}
		}
		else
		{
			memcpy(theOut.data(), src, (size_t)w * h * 4);
		}
	}

	impl.DestroyBuffer(staging);
	return ok;
}
