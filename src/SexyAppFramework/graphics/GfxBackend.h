/*
 * Copyright (C) 2026 Zhou Qiankang <wszqkzqk@qq.com>
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 *
 * This file is part of PvZ-Portable.
 */

#ifndef __GFXBACKEND_H__
#define __GFXBACKEND_H__

#include <cstdint>
#include <vector>

struct SDL_Window;

namespace Sexy
{

// Graphics backend selected at startup ("-renderer vulkan|gl").
enum class RendererType
{
	OpenGL,
	Vulkan
};

// Backend-neutral primitive topology. OpenGL and Vulkan backends both consume this.
enum class GfxTopology
{
	Triangles,
	TriangleStrip,
	TriangleFan,
	Lines
};

// Blend equations used by the draw pipeline.
enum class GfxBlend
{
	Normal,		// glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA)
	Additive,	// glBlendFunc(GL_SRC_ALPHA, GL_ONE)
	Mixed		// glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA) with premultiplied shader output
};

struct GfxDrawState
{
	uint32_t	texture = 0;
	GfxBlend	blend = GfxBlend::Normal;
	int			filter = 0;			// 0 = nearest, 1 = linear
	int			useTexture = 0;
	int			clampUv = 1;
	int			mixedBlend = 0;
	float		uvBounds[4] = { 0.f, 0.f, 1.f, 1.f };
};

struct GfxDrawCommand
{
	GfxTopology		topology;
	int				first;
	int				count;
	GfxDrawState	state;
};

struct GLVertex;
enum PixelFormat : int;

// Abstract rendering backend. Both the OpenGL ES 2.0 and Vulkan backends
// implement this interface so GLInterface can stay backend-agnostic.
class IGfxBackend
{
public:
	virtual ~IGfxBackend() {}

	// Creates backend resources (device/context, shaders, pipelines).
	// Must run on the render thread with the GL context / Vulkan device available.
	virtual bool Init(SDL_Window* theWindow) = 0;
	virtual void Shutdown() = 0;

	virtual int  MaxTextureSize() const = 0;

	virtual void SetProjection(const float theMatrix[16]) = 0;
	virtual void SetViewport(int x, int y, int w, int h) = 0;

	// Appends one vertex/draw batch to the frame being accumulated.
	virtual void AddBatch(const GLVertex* theVertices, int theNumVertices,
						  const GfxDrawCommand* theCommands, int theNumCommands) = 0;

	// Submits all accumulated batches and presents the next frame.
	virtual void Present() = 0;

	virtual uint32_t CreateTexture() = 0;
	virtual void UploadTexture(uint32_t theHandle, int theWidth, int theHeight, PixelFormat theFormat,
							   bool theCreate, bool theRepeat, const void* theData) = 0;
	virtual void DestroyTexture(uint32_t theHandle) = 0;

	// Reads back texture pixels as RGBA bytes packed into uint32 (memory order R,G,B,A).
	virtual bool ReadbackTexture(uint32_t theHandle, int x, int y, int w, int h,
								 std::vector<uint32_t>& theOut) = 0;

	// Marks the window surface as stale (Android background/foreground).
	// Default no-op; only the Vulkan backend rebuilds its surface.
	virtual void InvalidateSurface() {}
};

// Active renderer type, set once in SexyAppBase::MakeWindow.
extern RendererType gRendererType;

// Active backend, set once in SexyAppBase::MakeWindow before GLInterface::Init.
extern IGfxBackend* gBackend;

}

#endif // __GFXBACKEND_H__
