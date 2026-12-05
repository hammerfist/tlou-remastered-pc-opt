// SPDX-License-Identifier: GPL-2.0-or-later
// GOW3_MIMALLOC=ON (CMake): the process's C++ operator new and delete go to mimalloc (MIT).
// The GPU threads allocate and free many small blocks per draw and per submission (vectors,
// maps, std::function, fmt); with the Windows heap those frees cost the GPU command thread
// 10-13% of its time once (RtlFreeHeap walking a free list, see vk_draw_prep.cpp). Only C++
// allocations change: malloc/free of the C runtime (src/runtime*.c) and the guest's own heaps
// stay as they are. Compiled into gow3-probe.exe itself, not the static library, so the linker
// always takes these definitions.
#include <mimalloc-new-delete.h>
