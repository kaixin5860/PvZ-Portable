#include "ThreadUtils.h"
#ifdef _WIN32
#include <windows.h>
#elif defined(__linux__) || defined(__APPLE__)
#include <pthread.h>
#include <sched.h>
#endif

#include <algorithm>
#include <climits>
#include <fstream>
#include <string>
#include <vector>

void ThreadUtils::SetThreadName(const std::string &name)
{
#ifdef _WIN32
    int size = MultiByteToWideChar(CP_UTF8, 0, name.c_str(), -1, nullptr, 0);
    std::wstring wname(size, 0);
    MultiByteToWideChar(CP_UTF8, 0, name.c_str(), -1, &wname[0], size);
    SetThreadDescription(GetCurrentThread(), wname.c_str());
#elif defined(__ANDROID__)
    pthread_setname_np(pthread_self(), name.c_str());
#elif defined(__linux__) || defined(__APPLE__)
    pthread_setname_np(pthread_self(), name.c_str());
#endif
}

void ThreadUtils::SetThreadAffinityBigCores()
{
#ifdef __ANDROID__
    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);

    int maxCpu = -1;
    for (int i = 0; i < CPU_SETSIZE; ++i)
    {
        std::string path = "/sys/devices/system/cpu/cpu" + std::to_string(i) + "/cpu_capacity";
        std::ifstream file(path);
        if (file.is_open())
        {
            maxCpu = i;
            file.close();
        }
    }

    if (maxCpu < 0)
        return;

    std::vector<int> capacities(static_cast<size_t>(maxCpu + 1), -1);
    int maxCapacity = 0;
    int minCapacity = INT32_MAX;

    for (int i = 0; i <= maxCpu; ++i)
    {
        std::string path = "/sys/devices/system/cpu/cpu" + std::to_string(i) + "/cpu_capacity";
        std::ifstream file(path);
        if (file.is_open())
        {
            int cap = -1;
            file >> cap;
            capacities[static_cast<size_t>(i)] = cap;
            if (cap > maxCapacity) maxCapacity = cap;
            if (cap < minCapacity) minCapacity = cap;
        }
    }

    if (maxCapacity <= 0 || maxCapacity == minCapacity)
        return;

    int threshold = (maxCapacity + minCapacity) / 2;

    for (int i = 0; i <= maxCpu; ++i)
    {
        if (capacities[static_cast<size_t>(i)] > threshold
            && capacities[static_cast<size_t>(i)] > minCapacity)
        {
            CPU_SET(i, &cpuset);
        }
    }

    if (CPU_COUNT(&cpuset) > 0)
        sched_setaffinity(0, sizeof(cpuset), &cpuset);
#endif
}