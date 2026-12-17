/*
 * Portions of this file are based on the PopCap Games Framework
 * Copyright (C) 2005-2009 PopCap Games, Inc.
 *
 * Copyright (C) 2026 Zhou Qiankang <wszqkzqk@qq.com>
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later AND LicenseRef-PopCap
 *
 * This file is part of PvZ-Portable.
 *
 * PvZ-Portable is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * PvZ-Portable is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with PvZ-Portable. If not, see <https://www.gnu.org/licenses/>.
 */

#include <SDL3/SDL.h>

#include <memory>
#include <utility>

#include "SexyAppBase.h"
#include "threaded/RenderThread.h"
#include "graphics/GfxBackend.h"
#include "graphics/GLInterface.h"
#include "graphics/GLImage.h"
#include "graphics/GLPlatform.h"
#include "graphics/GLRenderer.h"
#include "graphics/VkRenderer.h"
#include "widget/WidgetManager.h"

using namespace Sexy;

void SexyAppBase::MakeWindow()
{
	if (mWindow)
	{
		SDL_SetWindowFullscreen(mWindow.get(), !mIsWindowed);
	}
	else
	{
		// For Wayland's icon support on the game window
		SDL_SetHint(SDL_HINT_APP_ID, "io.github.wszqkzqk.pvz-portable");

#if (defined(__ANDROID__) && !defined(__TERMUX__)) || defined(__IPHONEOS__)
		SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
#endif
		if (!SDL_Init(SDL_INIT_VIDEO))
		{
			Sexy::LogErrorLn("Failed to initialize SDL video: {}", SDL_GetError());
			return;
		}

		bool vulkanReady = false;
		if (mRendererType == RendererType::Vulkan)
		{
			// SDL_WINDOW_VULKAN keeps SDL from attaching an EGL surface to the
			// native window, which would make vkCreateAndroidSurfaceKHR fail.
			SDL_WindowFlags vkFlags = SDL_WINDOW_VULKAN //  | SDL_WINDOW_RESIZABLE
				| (!mIsWindowed ? SDL_WINDOW_FULLSCREEN : 0);

			SDLWindowPtr vkWindow(SDL_CreateWindow(
				mTitle.c_str(),
				mWidth, mHeight, vkFlags), &SDL_DestroyWindow);

			if (vkWindow)
			{
				mRenderThread = std::make_unique<RenderThread>();
				if (!mRenderThread->Start(!mNoRenderThread)) {
					Sexy::LogErrorLn("Failed to initialize render thread.");
					return;
				}

				mBackend = std::make_unique<VkRenderer>();
				SDL_Window* rawWindow = vkWindow.get();
				bool initOk = false;
				mRenderThread->SubmitAndWait([this, rawWindow, &initOk]() {
					initOk = mBackend->Init(rawWindow);
				});

				if (initOk)
				{
					vulkanReady = true;
					gRendererType = RendererType::Vulkan;
					gBackend = mBackend.get();
					mWindow = std::move(vkWindow);
				}
				else
				{
					mBackend.reset();
					mRenderThread.reset();
				}
			}
			else
			{
				Sexy::LogErrorLn("Vulkan: SDL_CreateWindow failed: {}", SDL_GetError());
			}
		}
		if (!vulkanReady && mRendererType == RendererType::Vulkan)
			Sexy::LogErrorLn("Vulkan backend unavailable; falling back to OpenGL ES 2.0.");

		if (!vulkanReady)
		{
		SDL_WindowFlags winFlags = SDL_WINDOW_OPENGL // | SDL_WINDOW_RESIZABLE
			| (!mIsWindowed ? SDL_WINDOW_FULLSCREEN : 0);

		// Try OpenGL ES 2.0 first (Linux, most Windows drivers, ANGLE, etc.)
		SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
		SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
		SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);

		SDLWindowPtr window(SDL_CreateWindow(
			mTitle.c_str(),
			mWidth, mHeight, winFlags), &SDL_DestroyWindow);
		SDLGLContextPtr context(nullptr, &SDL_GL_DestroyContext);

		mRenderThread = std::make_unique<RenderThread>();
		if (!mRenderThread->Start(!mNoRenderThread)) {
			Sexy::LogErrorLn("Failed to initialize render thread.");
			return;
		}

		if (window)
			mRenderThread->SubmitAndWait([this, &window, &context]() { context.reset(SDL_GL_CreateContext(window.get())); });

#if defined(__ANDROID__) || defined(__IPHONEOS__)
		// EGL/EAGL surface may be transiently unavailable on mobile
		for (int retry = 0; !context && window && retry < 20; retry++)
		{
			SDL_Delay(100);
			SDL_PumpEvents();
			mRenderThread->SubmitAndWait([this, &window, &context]() { context.reset(SDL_GL_CreateContext(window.get())); });
		}
		if (!context)
		{
			Sexy::LogErrorLn("Failed to create OpenGL ES context.");
			return;
		}
#else
		// Fallback: desktop GL 2.1 compatibility (macOS, old Windows drivers, etc.)
		if (!context)
		{
			window.reset();

			SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_COMPATIBILITY);
			SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
			SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 1);

			window.reset(SDL_CreateWindow(
				mTitle.c_str(),
				mWidth, mHeight, winFlags));

			if (window)
				mRenderThread->SubmitAndWait([this, &window, &context]() { context.reset(SDL_GL_CreateContext(window.get())); });

			if (!context)
			{
				Sexy::LogErrorLn("Failed to create any OpenGL context. "
					"Please check your graphics drivers.");
				return;
			}

			gDesktopGLFallback = true;
		}
#endif

#if defined(__ANDROID__)
		mRenderThread->SubmitAndWait([this, &context]() { SDL_GL_SetSwapInterval(1); });
#elif defined(_WIN32)
		mRenderThread->SubmitAndWait([this, &context]() { SDL_GL_SetSwapInterval(0); });
#endif
		mWindow = std::move(window);
		mGLContextPtr = std::move(context);

		 mBackend = std::make_unique<GLRenderer>();
		 gBackend = mBackend.get();
		 gRendererType = RendererType::OpenGL;
		}
	}

	if (mIsWindowed && mWindow && mEnableWindowAspect)
	{
		int aWindowWidth, aWindowHeight;
		if (SDL_GetWindowSize(mWindow.get(), &aWindowWidth, &aWindowHeight) && aWindowHeight > 0)
		{
			int aTargetWidth = aWindowHeight * mWidth / mHeight;
			if (aTargetWidth > 0 && aTargetWidth != aWindowWidth)
				SDL_SetWindowSize(mWindow.get(), aTargetWidth, aWindowHeight);
		}
	}

	if (mGLInterface == nullptr)
	{
		mGLInterface = std::make_unique<GLInterface>(this);
		if (!InitGLInterface())
		{
			mGLInterface = nullptr;
			return;
		}
	}

	bool isActive = mActive;
	mActive = !!(SDL_GetWindowFlags(mWindow.get()) & SDL_WINDOW_INPUT_FOCUS);

	mPhysMinimized = false;
	if (mMinimized)
	{
		if (mMuteOnLostFocus)
			Unmute(true);

		mMinimized = false;
		isActive = mActive; // set this here so we don't call RehupFocus again.
		RehupFocus();
	}

	if (isActive != mActive)
		RehupFocus();

	ReInitImages();

	mWidgetManager->mImage = mGLInterface->GetScreenImage();
	mWidgetManager->MarkAllDirty();

	mGLInterface->UpdateViewport();
	mWidgetManager->Resize(mScreenBounds, mGLInterface->mPresentationRect);
}