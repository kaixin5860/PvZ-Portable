#include "RenderThread.h"
#include "ThreadUtils.h"
#include "Common.h"

#include <iostream>
#include <future>

using namespace Sexy;

namespace
{
	constexpr size_t kArenaAlign = 16;
	thread_local const uint8_t* gExecutingArena = nullptr;
}

RenderThread::RenderThread()
{
	mHasNewCommands = false;
	mFrameSubmitted = false;
	mShouldExit = false;
	mIsThreaded = false;
}

RenderThread::~RenderThread()
{
	Stop();
}

bool RenderThread::Start(bool threaded)
{
	mIsThreaded = threaded;

	if (mIsThreaded) {
		mWorkerThread = SDL_CreateThread(WorkerLoopRun, "PvzRenderThread", this);
		Sexy::LogInfoLn("Multi-thread rendering has been enabled.");
	}

	return true;
}

void RenderThread::Stop()
{
	if (mIsThreaded) {
		mShouldExit = true;
		mFrameCV.notify_all();

		if (mWorkerThread) {
			int threadReturnValue = 0;
			SDL_WaitThread(mWorkerThread, &threadReturnValue);
			mWorkerThread = nullptr;
		}

		mShouldExit = false;
	}
}

void RenderThread::SubmitAndWait(SubmitCommand command)
{
	if (mIsThreaded) {
		auto promise = std::make_shared<std::promise<void>>();
		auto future = promise->get_future();

		{
			std::lock_guard<std::mutex> lock(mFrontBuffer.mtx);
			mFrontBuffer.commands.emplace_back(
				[cmd = std::move(command), promise]() mutable {
					cmd();
					promise->set_value();
				}
			);
		}
		// The pending flag must flip under mFrameMutex: setting it outside the
		// mutex that the worker's predicate uses can drop the wakeup between its
		// predicate check and its sleep, leaving the worker idle forever while
		// this thread waits on the future.
		{
			std::lock_guard<std::mutex> lock(mFrameMutex);
			mHasNewCommands.store(true);
		}
		mFrameCV.notify_one();

		future.wait();  // 阻塞直到命令执行完毕
	} else {
		// 单线程直接执行
		command();
	}
}

void RenderThread::Submit(SubmitCommand command)
{
	if (mIsThreaded) {
		std::lock_guard<std::mutex> lock(mFrontBuffer.mtx);
		mFrontBuffer.commands.push_back(std::move(command));
	} else {
		// 单线程直接执行命令
		command();
	}
}

void RenderThread::SubmitWithArena(size_t size, const void* data, const std::function<SubmitCommand(size_t)>& build)
{
	if (!mIsThreaded || size == 0 || data == nullptr) return;

	std::lock_guard<std::mutex> lock(mFrontBuffer.mtx);

	auto& arena = mFrontBuffer.vertexArena;
	const size_t offset = (arena.size() + kArenaAlign - 1) & ~(kArenaAlign - 1);
	if (offset > arena.size())
		arena.resize(offset); // 对齐填充，最多 kArenaAlign - 1 字节

	const uint8_t* src = static_cast<const uint8_t*>(data);
	arena.insert(arena.end(), src, src + size);

	mFrontBuffer.commands.emplace_back(build(offset));
}

const uint8_t* RenderThread::ExecutingArena()
{
	return gExecutingArena;
}

void RenderThread::EndFrame()
{
	if (mIsThreaded) {
		{
			std::lock_guard<std::mutex> lock(mFrameMutex);
			mFrameSubmitted = true;
			mHasNewCommands = true;
		}
		mFrameCV.notify_one();
	}
	// 单线程无操作
}

void RenderThread::WaitForFrame()
{
	if (mIsThreaded) {
		std::unique_lock<std::mutex> lock(mFrameMutex);

		// 尝试超时等待
		mFrameCV.wait_for(lock, std::chrono::milliseconds(1000), [this]() { 
			return !mFrameSubmitted || mShouldExit;
		});
	}
	// 单线程无操作
}

bool RenderThread::IsThreaded() const
{
    return mIsThreaded;
}

RenderThread::Frame RenderThread::SwapAndGetFrame()
{
	Frame frame;

	{
		std::lock_guard<std::mutex> frameLock(mFrameMutex);
		std::lock_guard<std::mutex> lock1(mFrontBuffer.mtx);
		std::lock_guard<std::mutex> lock2(mBackBuffer.mtx);

		std::swap(mFrontBuffer.commands, mBackBuffer.commands);
		std::swap(mFrontBuffer.vertexArena, mBackBuffer.vertexArena);

		frame.commands = std::move(mBackBuffer.commands);
		frame.vertexArena = std::move(mBackBuffer.vertexArena);
		mBackBuffer.commands.clear();
		mBackBuffer.vertexArena.clear();

		// Clearing the flag in the same critical section as the swap keeps it
		// paired with the queue contents: work queued before the swap is taken
		// here, and work queued afterwards re-sets the flag under mFrameMutex.
		mFrameSubmitted = false;
		mHasNewCommands = false;
	}

	mFrameCV.notify_one();

	return frame;
}

void RenderThread::ExecuteFrame(Frame& frame)
{
	gExecutingArena = frame.vertexArena.data();
	for (auto& cmd : frame.commands)
	{
		if (cmd) cmd();
	}
	gExecutingArena = nullptr;
}

void RenderThread::RecycleFrame(Frame&& frame)
{
	frame.commands.clear();
	frame.vertexArena.clear(); // 仅清空内容，保留 capacity 供下一帧复用

	std::lock_guard<std::mutex> lock(mBackBuffer.mtx);
	mBackBuffer.commands = std::move(frame.commands);
	mBackBuffer.vertexArena = std::move(frame.vertexArena);
}

int SDLCALL Sexy::RenderThread::WorkerLoopRun(void *data)
{
	RenderThread* worker = static_cast<RenderThread*>(data);
	worker->WorkerLoop();
    return 0;
}

void RenderThread::WorkerLoop()
{
	ThreadUtils::SetThreadAffinityBigCores();

	while (!mShouldExit)
	{
		Frame frame = SwapAndGetFrame();
		const bool hadCommands = !frame.commands.empty();

		ExecuteFrame(frame);
		RecycleFrame(std::move(frame));

		if (!hadCommands) {
			std::unique_lock<std::mutex> lock(mFrameMutex);
			mFrameCV.wait(lock, [this]() {
				return mHasNewCommands.load() || mShouldExit;
			});
		}
	}

	Frame frame = SwapAndGetFrame();
	ExecuteFrame(frame);
	RecycleFrame(std::move(frame));
}