/*
 * Copyright (C) 2026 Zhou Qiankang <wszqkzqk@qq.com>
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 *
 * This file is part of PvZ-Portable.
 */

#ifndef __VKRENDERER_H__
#define __VKRENDERER_H__

#include <cstdint>
#include <memory>
#include <vector>

#include "graphics/GfxBackend.h"

struct SDL_Window;

namespace Sexy
{

struct GLVertex;
enum PixelFormat : int;

// Vulkan 1.1 rendering backend.
//
// The renderer mirrors the GLES2 pipeline: same vertex layout, same shader
// semantics, same blend equations, and the same per-texture sampler/filter
// state. Draw commands are accumulated on the game thread and recorded on the
// render thread; Vulkan entry points come from the platform import library.
class VkRenderer : public IGfxBackend
{
public:
	VkRenderer();
	~VkRenderer();

	VkRenderer(const VkRenderer&) = delete;
	VkRenderer& operator=(const VkRenderer&) = delete;

	// Creates instance/device/swapchain/pipelines. Must run on the render thread.
	bool Init(SDL_Window* theWindow) override;
	void Shutdown() override;

	bool IsValid() const { return mInitialized; }
	int MaxTextureSize() const override { return mMaxTextureSize; }

	// Orthographic projection used for all vertices (column-major).
	void SetProjection(const float theMatrix[16]) override;
	void SetViewport(int x, int y, int w, int h) override;

	// Appends one vertex/draw batch to the frame being accumulated.
	void AddBatch(const GLVertex* theVertices, int theNumVertices,
				  const GfxDrawCommand* theCommands, int theNumCommands) override;

	// Records and submits all accumulated batches, then presents.
	void Present() override;

	// Marks the window surface as stale. On Android the native window is
	// destroyed while the app is backgrounded and replaced on resume, so the
	// VkSurfaceKHR built from the old handle becomes invalid and every present
	// fails, leaving a black screen. The surface is rebuilt on the render thread
	// at the start of the next frame and retried until the new window is ready.
	void InvalidateSurface() override;

	uint32_t CreateTexture() override;
	void UploadTexture(uint32_t theHandle, int theWidth, int theHeight, PixelFormat theFormat,
					   bool theCreate, bool theRepeat, const void* theData) override;
	void DestroyTexture(uint32_t theHandle) override;

	// Reads back texture pixels as RGBA bytes packed into uint32 (memory order R,G,B,A).
	bool ReadbackTexture(uint32_t theHandle, int x, int y, int w, int h,
						 std::vector<uint32_t>& theOut) override;

private:
	struct Impl;

	struct DrawRecord
	{
		uint32_t	first;		// firstIndex (indexed) or firstVertex (non-indexed)
		uint32_t	count;		// indexCount (indexed) or vertexCount (non-indexed)
		bool		indexed;
		bool		lines;
		GfxDrawState state;
	};

	std::unique_ptr<Impl>	mImpl;
	bool					mInitialized = false;
	int						mMaxTextureSize = 4096;

	float					mProjection[16] = {};
	int						mViewportX = 0;
	int						mViewportY = 0;
	int						mViewportW = 0;
	int						mViewportH = 0;

	std::vector<GLVertex>	mVertices;
	std::vector<uint32_t>	mIndices;
	std::vector<DrawRecord>	mDraws;
};

}

#endif // __VKRENDERER_H__
