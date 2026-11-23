#ifndef __GFXDEVICEWORKER_H__
#define __GFXDEVICEWORKER_H__

#include <SDL3/SDL.h>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <functional>
#include <vector>
#include <string>

namespace Sexy
{

class RenderThread
{
public:
	using SubmitCommand = std::function<void()>;

	RenderThread();
	~RenderThread();

	RenderThread(const RenderThread&) = delete;
    RenderThread& operator=(const RenderThread&) = delete;
    RenderThread(RenderThread&&) = delete;
    RenderThread& operator=(RenderThread&&) = delete;

	bool Start(bool threaded);
	void Stop();

	// 提交等待用于初始化图形资源？
	// 但是D3D11图形资源初始化是线程安全的，但是OpenGL图形API需要。
	void SubmitAndWait(SubmitCommand command); 

	// 提交渲染命令，也可以提交图形资源清理。
	void Submit(SubmitCommand command);

	// 将顶点数据追加到当前帧的 arena，并一次性提交引用该偏移量的命令。
	// build(offset) 在锁内构造命令，保证 arena 与该命令始终处于同一帧。
	void SubmitWithArena(size_t size, const void* data, const std::function<SubmitCommand(size_t)>& build);

	// 仅在渲染线程执行命令期间有效，返回当前帧 arena 的起始地址。
	static const uint8_t* ExecutingArena();

	void EndFrame(); // 双缓冲？

	// 等待GPU完成当前帧的渲染。
	void WaitForFrame();

	bool IsThreaded() const;
private:
	struct Frame
	{
		std::vector<SubmitCommand> commands;
		std::vector<uint8_t> vertexArena;
	};

	Frame SwapAndGetFrame();
	void ExecuteFrame(Frame& frame);
	void RecycleFrame(Frame&& frame);
	static int SDLCALL WorkerLoopRun(void* data);
	void WorkerLoop();

	struct CommandBuffer
	{
		std::vector<SubmitCommand> commands;
		std::vector<uint8_t> vertexArena;
		std::mutex mtx;
	};

	CommandBuffer mFrontBuffer;
	CommandBuffer mBackBuffer;

	std::atomic<bool> mHasNewCommands;
	std::condition_variable mFrameCV;
	std::mutex mFrameMutex;
	bool mFrameSubmitted;

	std::atomic<bool> mShouldExit;
	bool mIsThreaded; // 是否为线程模式

	SDL_Thread* mWorkerThread;
};

}

#endif // __GFXDEVICEWORKER_H__
