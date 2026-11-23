/*
 * Copyright (C) 2026 Zhou Qiankang <wszqkzqk@qq.com>
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 *
 * This file is part of PvZ-Portable.
 */

#ifndef __GLRENDERER_H__
#define __GLRENDERER_H__

#include <cstdint>

#include "graphics/GfxBackend.h"
#include "graphics/GLPlatform.h"

namespace Sexy
{

struct GLVertex;

// OpenGL ES 2.0 (with desktop GL 2.1 fallback) implementation of IGfxBackend.
//
// All entry points must run on the render thread with the GL context current.
// Calls are issued directly against the GL API (no async command list), which
// keeps this backend symmetric with VkRenderer: both record into the current
// frame's command stream on the render thread.
class GLRenderer : public IGfxBackend
{
public:
	GLRenderer();
	~GLRenderer() override;

	bool Init(SDL_Window* theWindow) override;
	void Shutdown() override;

	int  MaxTextureSize() const override;

	void SetProjection(const float theMatrix[16]) override;
	void SetViewport(int x, int y, int w, int h) override;

	void AddBatch(const GLVertex* theVertices, int theNumVertices,
				  const GfxDrawCommand* theCommands, int theNumCommands) override;

	void Present() override;

	uint32_t CreateTexture() override;
	void UploadTexture(uint32_t theHandle, int theWidth, int theHeight, PixelFormat theFormat,
					   bool theCreate, bool theRepeat, const void* theData) override;
	void DestroyTexture(uint32_t theHandle) override;

	bool ReadbackTexture(uint32_t theHandle, int x, int y, int w, int h,
						 std::vector<uint32_t>& theOut) override;

private:
	void ApplyState(const GfxDrawState& state);
	void ApplyPendingTransforms();

	SDL_Window*	mWindow = nullptr;

	// SetProjection/SetViewport are called from the game thread; the actual GL
	// calls are deferred to AddBatch on the render thread (same deferred model
	// as VkRenderer).
	float		mProjection[16] = {};
	bool		mProjectionDirty = false;
	int			mViewportX = 0;
	int			mViewportY = 0;
	int			mViewportW = 0;
	int			mViewportH = 0;
	bool		mViewportDirty = false;

	GLuint		mProgram = 0;
	GLuint		mVbo = 0;
	GLint		mUfViewProjMtx = -1;
	GLint		mUfTexture = -1;
	GLint		mUfUseTexture = -1;
	GLint		mUfUvBounds = -1;
	GLint		mUfClampUvEnabled = -1;
	GLint		mUfMixedBlend = -1;

	int			mMaxTextureSize = 0;

	GfxDrawState	mAppliedState;
	bool			mAppliedStateValid = false;
	bool			mAppliedTextureValid = false;
};

}

#endif // __GLRENDERER_H__
