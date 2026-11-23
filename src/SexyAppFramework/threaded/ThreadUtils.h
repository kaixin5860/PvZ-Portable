#pragma once

#include <string>

class ThreadUtils
{
public:
    static void SetThreadName(const std::string& name);
    static void SetThreadAffinityBigCores();
};