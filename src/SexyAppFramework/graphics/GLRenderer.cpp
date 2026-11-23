/*
 * Copyright (C) 2026 Zhou Qiankang <wszqkzqk@qq.com>
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 *
 * This file is part of PvZ-Portable.
 */

#define GLAD_GLES2_IMPLEMENTATION
#include "graphics/GLRenderer.h"
#include "graphics/GLInterface.h"
#include "graphics/GLPlatform.h"
#include "SexyAppBase.h"

#include <SDL3/SDL.h>

#include <cstdlib>
#include <cstring>
#include <vector>

#ifndef GL_FRAMEBUFFER_SRGB
#define GL_FRAMEBUFFER_SRGB 0x8DB9 // Not in GLES 2.0 headers, but needed to disable sRGB on Windows.
#endif

using namespace Sexy;

namespace
{
	constexpr int kMaxVertices = 16384;

	GLenum TopologyToGL(GfxTopology theTopology)
	{
		switch (theTopology)
		{
		case GfxTopology::Triangles:     return GL_TRIANGLES;
		case GfxTopology::TriangleStrip: return GL_TRIANGLE_STRIP;
		case GfxTopology::TriangleFan:   return GL_TRIANGLE_FAN;
		case GfxTopology::Lines:         return GL_LINE_STRIP;
		}
		return GL_TRIANGLES;
	}

	void BlendToGL(GfxBlend theBlend, GLenum& theSrc, GLenum& theDst)
	{
		switch (theBlend)
		{
		case GfxBlend::Additive: theSrc = GL_SRC_ALPHA; theDst = GL_ONE;               break;
		case GfxBlend::Mixed:    theSrc = GL_ONE;       theDst = GL_ONE_MINUS_SRC_ALPHA; break;
		case GfxBlend::Normal:
		default:                 theSrc = GL_SRC_ALPHA; theDst = GL_ONE_MINUS_SRC_ALPHA; break;
		}
	}

	// Unified GLSL body; VERT_IN / V2F / FRAG_OUT / TEX2D macros from GLPlatform.h.
	constexpr const char* kShaderCode = R"DELIMITER(
V2F vec4 v_color;
V2F vec2 v_uv;
V2F float v_additive;

#ifdef VERTEX
	uniform mat4 u_viewProj;
	VERT_IN vec3 a_position;
	VERT_IN vec4 a_color;
	VERT_IN vec2 a_uv;
	void main() {
		v_color = a_color;
		v_uv = a_uv;
		v_additive = a_position.z;
		gl_Position = u_viewProj * vec4(a_position.xy, 0.0, 1.0);
	}
#endif
#ifdef FRAGMENT
	uniform sampler2D u_texture;
	uniform int u_useTexture;
	uniform vec4 u_uvBounds;
	uniform int u_clampUvEnabled;
	uniform int u_mixedBlend;
	void main() {
		vec4 fragColor = v_color;
		if (u_useTexture != 0) {
			vec2 uv = (u_clampUvEnabled != 0) ? clamp(v_uv, u_uvBounds.xy, u_uvBounds.zw) : v_uv;
			fragColor = TEX2D(u_texture, uv) * v_color;
		}
		if (u_mixedBlend != 0) {
			// Premultiplied normal uses the source alpha; additive clears it to keep the destination.
			fragColor.rgb *= fragColor.a;
			if (v_additive != 0.0)
				fragColor.a = 0.0;
		}
		FRAG_OUT = fragColor;
	}
#endif
)DELIMITER";

	GLuint ShaderCompile(const char* src, uint32_t srcLen, GLenum type)
	{
		// GLSL ES 1.00 for native ES contexts; GLSL 1.20 for desktop GL fallback.
		const char* versionLine = gDesktopGLFallback
			? "#version 120\n"
			: "#version 100\nprecision mediump float;\n";
		const char* macros = (type == GL_VERTEX_SHADER)
			? GLSL_VERT_MACROS "#define VERTEX\n"
			: GLSL_FRAG_MACROS "#define FRAGMENT\n";

		const GLchar* strings[3]  = { versionLine, macros, src };
		GLint         lengths[3]  = { (GLint)strlen(versionLine), (GLint)strlen(macros), (GLint)srcLen };

		GLuint shader = glCreateShader(type);
		glShaderSource(shader, 3, strings, lengths);
		glCompileShader(shader);

		GLint ok;
		glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
		if (!ok)
		{
			GLint logLen;
			glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &logLen);
			char* log = (char*)malloc(logLen);
			glGetShaderInfoLog(shader, logLen, &logLen, log);
			Sexy::LogInfoLn("Shader error: {}\n{}{}{}", log, strings[0], strings[1], strings[2]);
			free(log);
			glDeleteShader(shader);
			if (gSexyAppBase != nullptr)
				gSexyAppBase->Shutdown();
			else
				exit(1);
			return 0;
		}
		return shader;
	}

	GLuint ShaderLoad(const char* src)
	{
		GLuint vert = ShaderCompile(src, (uint32_t)strlen(src), GL_VERTEX_SHADER);
		GLuint frag = ShaderCompile(src, (uint32_t)strlen(src), GL_FRAGMENT_SHADER);
		if (vert == 0 || frag == 0)
		{
			if (vert != 0)
				glDeleteShader(vert);
			if (frag != 0)
				glDeleteShader(frag);
			return 0;
		}

		GLuint prog = glCreateProgram();
		glAttachShader(prog, vert);
		glAttachShader(prog, frag);

		const char* attribs[] = { "a_position", "a_color", "a_uv" };
		for (int i = 0; i < 3; i++)
			glBindAttribLocation(prog, i, attribs[i]);

		glLinkProgram(prog);
		glDeleteShader(vert);
		glDeleteShader(frag);
		return prog;
	}
}

GLRenderer::GLRenderer() = default;
GLRenderer::~GLRenderer() = default;

bool GLRenderer::Init(SDL_Window* theWindow)
{
	mWindow = theWindow;
	PlatformGLInit();

	mProgram = ShaderLoad(kShaderCode);
	if (mProgram == 0)
		return false;

	mUfViewProjMtx   = glGetUniformLocation(mProgram, "u_viewProj");
	mUfTexture       = glGetUniformLocation(mProgram, "u_texture");
	mUfUseTexture    = glGetUniformLocation(mProgram, "u_useTexture");
	mUfUvBounds      = glGetUniformLocation(mProgram, "u_uvBounds");
	mUfClampUvEnabled = glGetUniformLocation(mProgram, "u_clampUvEnabled");
	mUfMixedBlend    = glGetUniformLocation(mProgram, "u_mixedBlend");

	glGenBuffers(1, &mVbo);
	glBindBuffer(GL_ARRAY_BUFFER, mVbo);
	glBufferData(GL_ARRAY_BUFFER, sizeof(GLVertex) * kMaxVertices, nullptr, GL_DYNAMIC_DRAW);

	glVertexAttribPointer(0, 3, GL_FLOAT,         GL_FALSE, sizeof(GLVertex), (const void*)0);
	glEnableVertexAttribArray(0);
	glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE,  GL_TRUE,  sizeof(GLVertex), (const void*)(sizeof(float) * 3));
	glEnableVertexAttribArray(1);
	glVertexAttribPointer(2, 2, GL_FLOAT,         GL_FALSE, sizeof(GLVertex), (const void*)(sizeof(float) * 3 + sizeof(uint32_t)));
	glEnableVertexAttribArray(2);

	glGetIntegerv(GL_MAX_TEXTURE_SIZE, &mMaxTextureSize);
	glClearColor(0, 0, 0, 1);
	glClear(GL_COLOR_BUFFER_BIT);

	glUseProgram(mProgram);
	glUniform1i(mUfTexture, 0);
	glUniform1i(mUfClampUvEnabled, 1);
	glUniform1i(mUfMixedBlend, 0);

	glEnable(GL_BLEND);
	glDisable(GL_DITHER);
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_CULL_FACE);
	glDisable(GL_FRAMEBUFFER_SRGB); // Prevent double gamma correction (already sRGB passthrough)
	glGetError(); // clear GL_INVALID_ENUM on pure GLES implementations

	mAppliedStateValid = false;
	mAppliedTextureValid = false;
	return true;
}

void GLRenderer::Shutdown()
{
	if (mVbo != 0)
	{
		glDeleteBuffers(1, &mVbo);
		mVbo = 0;
	}
	if (mProgram != 0)
	{
		glDeleteProgram(mProgram);
		mProgram = 0;
	}
}

int GLRenderer::MaxTextureSize() const
{
	return mMaxTextureSize;
}

void GLRenderer::SetProjection(const float theMatrix[16])
{
	// May be called from the game thread; defer the GL call to AddBatch.
	memcpy(mProjection, theMatrix, sizeof(mProjection));
	mProjectionDirty = true;
}

void GLRenderer::SetViewport(int x, int y, int w, int h)
{
	// May be called from the game thread; defer the GL call to AddBatch.
	mViewportX = x;
	mViewportY = y;
	mViewportW = w;
	mViewportH = h;
	mViewportDirty = true;
}

// Applies projection/viewport updates pending from the game thread.
// Runs on the render thread at the start of each batch.
void GLRenderer::ApplyPendingTransforms()
{
	if (mViewportDirty)
	{
		mViewportDirty = false;
		glViewport(mViewportX, mViewportY, mViewportW, mViewportH);
	}
	if (mProjectionDirty)
	{
		mProjectionDirty = false;
		glUseProgram(mProgram);
		glUniformMatrix4fv(mUfViewProjMtx, 1, GL_FALSE, mProjection);
	}
}

void GLRenderer::ApplyState(const GfxDrawState& state)
{
	if (!mAppliedStateValid || mAppliedState.blend != state.blend)
	{
		GLenum src, dst;
		BlendToGL(state.blend, src, dst);
		glBlendFunc(src, dst);
	}
	if (!mAppliedStateValid || mAppliedState.useTexture != state.useTexture)
		glUniform1i(mUfUseTexture, state.useTexture);
	if (!mAppliedStateValid || mAppliedState.mixedBlend != state.mixedBlend)
		glUniform1i(mUfMixedBlend, state.mixedBlend);

	if (state.useTexture)
	{
		bool textureChanged = !mAppliedTextureValid || mAppliedState.texture != state.texture;
		if (textureChanged)
			glBindTexture(GL_TEXTURE_2D, state.texture);
		if (textureChanged || mAppliedState.filter != state.filter)
		{
			GLint filter = state.filter ? GL_LINEAR : GL_NEAREST;
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
		}
		if (!mAppliedTextureValid || mAppliedState.clampUv != state.clampUv)
			glUniform1i(mUfClampUvEnabled, state.clampUv);
		if (!mAppliedTextureValid || memcmp(mAppliedState.uvBounds, state.uvBounds, sizeof(state.uvBounds)) != 0)
			glUniform4fv(mUfUvBounds, 1, state.uvBounds);

		mAppliedState.texture = state.texture;
		mAppliedState.filter = state.filter;
		mAppliedState.clampUv = state.clampUv;
		memcpy(mAppliedState.uvBounds, state.uvBounds, sizeof(state.uvBounds));
		mAppliedTextureValid = true;
	}
	mAppliedState.blend = state.blend;
	mAppliedState.useTexture = state.useTexture;
	mAppliedState.mixedBlend = state.mixedBlend;
	mAppliedStateValid = true;
}

void GLRenderer::AddBatch(const GLVertex* theVertices, int theNumVertices,
						 const GfxDrawCommand* theCommands, int theNumCommands)
{
	if (theNumCommands <= 0)
		return;

	ApplyPendingTransforms();
	glBindBuffer(GL_ARRAY_BUFFER, mVbo);
	glBufferData(GL_ARRAY_BUFFER, sizeof(GLVertex) * theNumVertices, theVertices, GL_DYNAMIC_DRAW);
	glActiveTexture(GL_TEXTURE0);

	for (int i = 0; i < theNumCommands; i++)
	{
		const GfxDrawCommand& cmd = theCommands[i];
		ApplyState(cmd.state);
		glDrawArrays(TopologyToGL(cmd.topology), cmd.first, cmd.count);
	}
}

void GLRenderer::Present()
{
	SDL_GL_SwapWindow(mWindow);
#ifndef __EMSCRIPTEN__
	// Clear back buffer after swap (content undefined). Emscripten composites
	// after rAF, so no clear is needed there.
	glClear(GL_COLOR_BUFFER_BIT);
#endif
}

uint32_t GLRenderer::CreateTexture()
{
	GLuint tex = 0;
	glGenTextures(1, &tex);
	mAppliedTextureValid = false;
	return tex;
}

void GLRenderer::UploadTexture(uint32_t theHandle, int theWidth, int theHeight, PixelFormat theFormat,
							  bool theCreate, bool theRepeat, const void* theData)
{
	GLint wrap = theRepeat ? GL_REPEAT : GL_CLAMP_TO_EDGE;
	glBindTexture(GL_TEXTURE_2D, theHandle);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap);

	switch (theFormat)
	{
	case PixelFormat_R5G6B5:
		if (theCreate) glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, theWidth, theHeight, 0, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, theData);
		else           glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, theWidth, theHeight, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, theData);
		break;
	case PixelFormat_A4R4G4B4:
		if (theCreate) glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, theWidth, theHeight, 0, GL_RGBA, GL_UNSIGNED_SHORT_4_4_4_4, theData);
		else           glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, theWidth, theHeight, GL_RGBA, GL_UNSIGNED_SHORT_4_4_4_4, theData);
		break;
	default:
		if (theCreate) glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, theWidth, theHeight, 0, GL_RGBA, GL_UNSIGNED_BYTE, theData);
		else           glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, theWidth, theHeight, GL_RGBA, GL_UNSIGNED_BYTE, theData);
		break;
	}
}

void GLRenderer::DestroyTexture(uint32_t theHandle)
{
	GLuint tex = (GLuint)theHandle;
	glDeleteTextures(1, &tex);
	mAppliedTextureValid = false;
}

bool GLRenderer::ReadbackTexture(uint32_t theHandle, int x, int y, int w, int h,
								std::vector<uint32_t>& theOut)
{
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, theHandle);

	// FBO readback (ES 2.0 has no glGetTexImage)
	GLuint fbo;
	glGenFramebuffers(1, &fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, theHandle, 0);

	if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
	{
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
		glDeleteFramebuffers(1, &fbo);
		return false;
	}

	theOut.resize((size_t)w * h);
	glReadPixels(x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, theOut.data());

	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	glDeleteFramebuffers(1, &fbo);
	return true;
}
