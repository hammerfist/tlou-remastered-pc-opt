// SPDX-License-Identifier: GPL-2.0-or-later
// gow3: helper thread sizing. Counts follow the hardware threads this process may run on
// (the affinity mask, so `taskset` can emulate a Steam Deck), and speculative helpers run as
// SCHED_IDLE: they use cores the game leaves idle and never take time from its threads.

#pragma once

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#ifdef _WIN32
#include <bit>
#include <windows.h>
#else
#include <sched.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

namespace Gow3Threads {
#ifdef _WIN32
/// Hardware threads available to the process (its affinity mask).
inline unsigned Available() {
    DWORD_PTR process = 0, system = 0;
    if (GetProcessAffinityMask(GetCurrentProcess(), &process, &system) && process) {
        return std::max(1, std::popcount(static_cast<unsigned long long>(process)));
    }
    return std::max(1u, std::thread::hardware_concurrency());
}

/// The calling thread only runs when cores are otherwise idle (lowest Windows priority).
inline void MakeBackground() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_IDLE);
}

/// Performance-core placement of the GPU-side threads (GOW3_PCORE_SETS=0 turns it off).
/// On a hybrid CPU (Intel 12th generation and newer: performance and efficiency cores) Windows
/// may run the GPU command thread or the draw and Vulkan recording threads on an efficiency
/// core, where the draw recording thread (the frame rate limit in heavy scenes) runs at a
/// fraction of its speed. Those threads now ask for the CPU sets of the highest efficiency class
/// (SetThreadSelectedCpuSets: a soft preference the scheduler honours, unlike an affinity mask,
/// which the process's own mask still limits). On CPUs with one class of cores it does nothing.
/// GOW3_DRAW_THREAD_CORE / GOW3_RECORD_THREAD_CORE=<n> pin the draw and Vulkan recording threads
/// to one logical processor, as GOW3_GPU_THREAD_CORE does for the GPU command thread (tests).
inline void PreferPerformanceCores(const char* name) {
    if (const char* env = std::getenv("GOW3_PCORE_SETS"); env && env[0] == '0') {
        return;
    }
    // Resolved at run time, and the record read by byte offset: MinGW's headers declare these
    // only for _WIN32_WINNT >= 0x0A00. Layout of SYSTEM_CPU_SET_INFORMATION (CpuSetInformation):
    // Size u32 @0, Type u32 @4, Id u32 @8, Group u16 @12, LogicalProcessorIndex u8 @14,
    // CoreIndex u8 @15, LastLevelCacheIndex u8 @16, NumaNodeIndex u8 @17, EfficiencyClass u8 @18.
    using GetInfo = BOOL(WINAPI*)(void*, ULONG, PULONG, HANDLE, ULONG);
    using SelectSets = BOOL(WINAPI*)(HANDLE, const ULONG*, ULONG);
    static const struct Sets {
        ULONG ids[256]{};
        ULONG count = 0;
        SelectSets select = nullptr;
    } sets = [] {
        Sets result;
        const HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
        if (!kernel) {
            return result;
        }
        const auto get_info =
            reinterpret_cast<GetInfo>(reinterpret_cast<void*>(GetProcAddress(kernel, "GetSystemCpuSetInformation")));
        const auto select = reinterpret_cast<SelectSets>(
            reinterpret_cast<void*>(GetProcAddress(kernel, "SetThreadSelectedCpuSets")));
        if (!get_info || !select) {
            return result;
        }
        ULONG bytes = 0;
        get_info(nullptr, 0, &bytes, GetCurrentProcess(), 0);
        if (bytes == 0 || bytes > (1u << 20)) {
            return result;
        }
        auto* buffer = static_cast<unsigned char*>(std::malloc(bytes));
        if (!buffer) {
            return result;
        }
        if (get_info(buffer, bytes, &bytes, GetCurrentProcess(), 0)) {
            unsigned char lowest = 0xff, highest = 0;
            for (ULONG at = 0; at + 19 <= bytes;) {
                ULONG size, type;
                std::memcpy(&size, buffer + at, 4);
                std::memcpy(&type, buffer + at + 4, 4);
                if (size < 20 || at + size > bytes) {
                    break;
                }
                if (type == 0) { // CpuSetInformation
                    lowest = std::min(lowest, buffer[at + 18]);
                    highest = std::max(highest, buffer[at + 18]);
                }
                at += size;
            }
            if (highest > lowest) { // hybrid: keep the sets of the fastest class
                for (ULONG at = 0; at + 19 <= bytes && result.count < 256;) {
                    ULONG size, type, id;
                    std::memcpy(&size, buffer + at, 4);
                    std::memcpy(&type, buffer + at + 4, 4);
                    if (size < 20 || at + size > bytes) {
                        break;
                    }
                    if (type == 0 && buffer[at + 18] == highest) {
                        std::memcpy(&id, buffer + at + 8, 4);
                        result.ids[result.count++] = id;
                    }
                    at += size;
                }
                result.select = select;
            }
        }
        std::free(buffer);
        return result;
    }();
    if (sets.select && sets.count != 0 && sets.select(GetCurrentThread(), sets.ids, sets.count)) {
        std::printf("%s: performance cores (%lu CPU sets)\n", name, sets.count);
    }
}

/// GOW3_DRAW_THREAD_CORE / GOW3_RECORD_THREAD_CORE (see PreferPerformanceCores).
inline void PinFromEnvironment(const char* name) {
    const char* variable = !std::strcmp(name, "draw recording thread")     ? "GOW3_DRAW_THREAD_CORE"
                           : !std::strcmp(name, "Vulkan recording thread") ? "GOW3_RECORD_THREAD_CORE"
                                                                            : nullptr;
    const char* env = variable ? std::getenv(variable) : nullptr;
    if (!env || !*env) {
        return;
    }
    const int core = std::atoi(env);
    if (core >= 0 && core < 64) {
        SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR{1} << core);
        std::printf("%s: logical processor %d\n", name, core);
    }
}

/// GOW3_GPU_THREAD_PRIORITY=above|high for the GPU command thread and, since 21 Oct 2026, the
/// draw and Vulkan recording threads. At normal priority they shared cores with the guest's
/// busy job workers in some sessions for the whole session (The Last of Us Remastered: 33-34
/// instead of 46-47 FPS in 5 of 11 runs, these threads at ~49% of a core instead of ~67%;
/// "above": 47 FPS in 4 runs of 4).
inline void ApplyGpuThreadPriority(const char* name) {
    PreferPerformanceCores(name);
    PinFromEnvironment(name);
    const char* env = std::getenv("GOW3_GPU_THREAD_PRIORITY");
    if (!env || !*env) {
        return;
    }
    const int priority = !std::strcmp(env, "high")    ? THREAD_PRIORITY_HIGHEST
                         : !std::strcmp(env, "above") ? THREAD_PRIORITY_ABOVE_NORMAL
                                                      : THREAD_PRIORITY_NORMAL;
    SetThreadPriority(GetCurrentThread(), priority);
    std::printf("%s: priority %s\n", name, env);
}
#else

/// Hardware threads available to the process.
inline unsigned Available() {
    cpu_set_t set;
    CPU_ZERO(&set);
    if (sched_getaffinity(0, sizeof(set), &set) == 0) {
        return std::max(1, CPU_COUNT(&set));
    }
    return std::max(1u, std::thread::hardware_concurrency());
}

/// The calling thread only runs on otherwise idle cores (falls back to the lowest nice level).
inline void MakeBackground() {
    sched_param param{};
    if (sched_setscheduler(0, SCHED_IDLE, &param) != 0) {
        setpriority(PRIO_PROCESS, static_cast<id_t>(gettid()), 19);
    }
}
#endif

} // namespace Gow3Threads
