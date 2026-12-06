// SPDX-License-Identifier: GPL-2.0-or-later
// gow3 29 Nov 2026 diagnostics for the new renderer's Phase 0 (../tlou-renderer, GOW3_P0_STATS=1):
// per frame (flips), what the game submits and how much GPU work sits between the packets with
// an effect outside the GPU (fences, labels, memory waits, DMA): the "blocks" a renderer could
// record in parallel; and the guest memory the GPU reads and writes: the working set a mirror of
// guest memory on the GPU would hold. Printed every 5 s; off, nothing is counted.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <unordered_set>

#include "common/types.h"
#include "gow3_toggles.h"
#include "video_core/amdgpu/pm4_cmds.h"
#include "video_core/amdgpu/pm4_opcodes.h"

namespace Gow3Phase0 {

inline bool On() {
    static const bool on = [] {
        const char* env = std::getenv("GOW3_P0_STATS");
        return env && env[0] == '1';
    }();
    return on;
}

enum RangeKind : u32 { BufferRead, BufferWrite, ConstantCopy, Texture, NumKinds };

/// Queues: 0 graphics, 1.. compute (vqid + 1, at most 63).
inline constexpr u32 MaxQueues = 64;
inline constexpr u32 NumBuckets = 9; ///< work items per block: 0, 1, 2-3, 4-7, 8-15, 16-63, 64-255, 256-1023, 1024+

struct State {
    std::mutex mutex;
    // Packets (GPU command thread only, under the mutex for the report).
    std::array<u64, MaxQueues> work_since_effect{};
    std::array<std::array<u64, NumBuckets>, 2> blocks{};      ///< [graphics/compute][bucket]
    std::array<u64, 2> block_work{}, block_count{};
    u64 draws = 0, dispatches = 0, gfx_submits = 0, asc_submits = 0;
    std::array<u64, 2> effects{};                              ///< [graphics/compute]
    std::array<u64, 8> effects_by_type{};                      ///< EOP, EOS, ReleaseMem, WriteData, WaitRegMem, DmaData
    // Ranges (any thread): 4 KiB pages per frame and ever.
    u64 frame_flip = ~u64{0};
    std::array<std::unordered_set<u64>, NumKinds> frame_pages, ever_pages;
    std::unordered_set<u64> frame_all;
    std::array<u64, NumKinds> sum_pages{}, max_pages{};
    u64 sum_all = 0, max_all = 0, frames = 0;
    u64 last_flips = 0;
    u64 last_report_ms = 0;
    // Fences (EOP, RELEASE_MEM): with an interrupt for the CPU; writing a label some queue's
    // WAIT_REG_MEM has polled (GPU-consumed); the rest (read by the CPU, or by nobody).
    std::unordered_set<u64> gpu_waited_labels;
    u64 fences_irq = 0, fences_gpu_label = 0, fences_other = 0, fences_no_data = 0;
    std::unordered_map<u64, u64> other_labels; ///< label -> fences this window (top ones reported)
};

inline State& Get() {
    static State state;
    return state;
}

inline u32 Bucket(u64 n) {
    if (n == 0) return 0;
    if (n == 1) return 1;
    if (n < 4) return 2;
    if (n < 8) return 3;
    if (n < 16) return 4;
    if (n < 64) return 5;
    if (n < 256) return 6;
    if (n < 1024) return 7;
    return 8;
}

inline void CloseFrame(State& s) {
    if (s.frame_flip == ~u64{0}) {
        return;
    }
    for (u32 k = 0; k < NumKinds; ++k) {
        const u64 n = s.frame_pages[k].size();
        s.sum_pages[k] += n;
        s.max_pages[k] = std::max(s.max_pages[k], n);
        s.frame_pages[k].clear();
    }
    s.sum_all += s.frame_all.size();
    s.max_all = std::max<u64>(s.max_all, s.frame_all.size());
    s.frame_all.clear();
    ++s.frames;
}

inline void NoteRange(VAddr address, u64 size, RangeKind kind) {
    if (!On() || !address || !size) {
        return;
    }
    auto& s = Get();
    std::scoped_lock lock{s.mutex};
    const u64 flip = AmdGpu::g_gow3_flips.load(std::memory_order_relaxed);
    if (flip != s.frame_flip) {
        CloseFrame(s);
        s.frame_flip = flip;
    }
    const u64 first = address >> 12, last = (address + size - 1) >> 12;
    for (u64 page = first; page <= last && page - first < 65536; ++page) {
        s.frame_pages[kind].insert(page);
        s.ever_pages[kind].insert(page);
        s.frame_all.insert(page);
    }
}

inline void NoteSubmit(bool graphics) {
    if (!On()) {
        return;
    }
    auto& s = Get();
    std::scoped_lock lock{s.mutex};
    ++(graphics ? s.gfx_submits : s.asc_submits);
}

inline void Report(State& s);

/// Every type-3 packet the command processor runs (`queue` 0: graphics, else compute vqid + 1).
inline void NotePacket(u32 queue, AmdGpu::PM4ItOpcode opcode, const AmdGpu::PM4Header* header) {
    if (!On()) {
        return;
    }
    using Op = AmdGpu::PM4ItOpcode;
    auto& s = Get();
    std::scoped_lock lock{s.mutex};
    queue = std::min(queue, MaxQueues - 1);
    const u32 side = queue == 0 ? 0 : 1;
    switch (opcode) {
    case Op::DrawIndex2: case Op::DrawIndexAuto: case Op::DrawIndexOffset2: case Op::DrawIndirect:
    case Op::DrawIndexIndirect: case Op::DrawIndirectMulti: case Op::DrawIndexIndirectMulti:
    case Op::DrawIndexMultiAuto: case Op::DrawIndexIndirectCountMulti:
        ++s.draws;
        ++s.work_since_effect[queue];
        break;
    case Op::DispatchDirect: case Op::DispatchIndirect:
        ++s.dispatches;
        ++s.work_since_effect[queue];
        break;
    case Op::EventWriteEop: case Op::EventWriteEos: case Op::ReleaseMem: case Op::WriteData:
    case Op::WaitRegMem: case Op::DmaData: {
        const u32 type = opcode == Op::EventWriteEop ? 0 : opcode == Op::EventWriteEos ? 1
                       : opcode == Op::ReleaseMem   ? 2 : opcode == Op::WriteData     ? 3
                       : opcode == Op::WaitRegMem   ? 4 : 5;
        ++s.effects_by_type[type];
        if (opcode == Op::WaitRegMem) {
            const auto* wait = reinterpret_cast<const AmdGpu::PM4CmdWaitRegMem*>(header);
            if (wait->mem_space.Value() == AmdGpu::PM4CmdWaitRegMem::MemSpace::Memory) {
                s.gpu_waited_labels.insert(wait->Address<u64>());
            }
        } else if (opcode == Op::EventWriteEop || opcode == Op::ReleaseMem) {
            bool irq;
            u64 label;
            bool data;
            if (opcode == Op::EventWriteEop) {
                const auto* eop = reinterpret_cast<const AmdGpu::PM4CmdEventWriteEop*>(header);
                irq = eop->int_sel.Value() != AmdGpu::InterruptSelect::None;
                data = eop->data_sel.Value() != AmdGpu::DataSelect::None;
                label = reinterpret_cast<u64>(eop->Address<u32>());
            } else {
                const auto* rel = reinterpret_cast<const AmdGpu::PM4CmdReleaseMem*>(header);
                irq = rel->int_sel.Value() != AmdGpu::InterruptSelect::None;
                data = rel->data_sel.Value() != AmdGpu::DataSelect::None;
                label = rel->Address<u64>();
            }
            if (irq) {
                ++s.fences_irq;
            } else if (!data) {
                ++s.fences_no_data;
            } else if (s.gpu_waited_labels.contains(label)) {
                ++s.fences_gpu_label;
            } else {
                ++s.fences_other;
                ++s.other_labels[label];
            }
        }
        ++s.effects[side];
        const u64 work = s.work_since_effect[queue];
        ++s.blocks[side][Bucket(work)];
        s.block_work[side] += work;
        ++s.block_count[side];
        s.work_since_effect[queue] = 0;
        break;
    }
    default:
        break;
    }
    Report(s);
}

inline void Report(State& s) {
    const u64 now = u64(std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count());
    if (s.last_report_ms == 0) {
        s.last_report_ms = now;
        s.last_flips = AmdGpu::g_gow3_flips.load(std::memory_order_relaxed);
        return;
    }
    if (now - s.last_report_ms < 5000) {
        return;
    }
    const u64 flips_now = AmdGpu::g_gow3_flips.load(std::memory_order_relaxed);
    const double f = double(std::max<u64>(1, flips_now - s.last_flips));
    std::printf("P0 frame (%.0f flips/5 s): submits gfx %.1f, compute %.1f; draws %.0f, dispatches %.0f; "
                "effects gfx %.1f, compute %.1f (EOP %.1f, EOS %.1f, RELEASE_MEM %.1f, WRITE_DATA %.1f, "
                "WAIT_REG_MEM %.1f, DMA %.1f)\n",
                f, s.gfx_submits / f, s.asc_submits / f, s.draws / f, s.dispatches / f, s.effects[0] / f,
                s.effects[1] / f, s.effects_by_type[0] / f, s.effects_by_type[1] / f, s.effects_by_type[2] / f,
                s.effects_by_type[3] / f, s.effects_by_type[4] / f, s.effects_by_type[5] / f);
    std::printf("P0 fences per frame: with interrupt %.1f, label polled by a GPU queue %.1f, label not polled by "
                "the GPU (CPU or nobody) %.1f, no data %.1f; labels of the last kind:",
                s.fences_irq / f, s.fences_gpu_label / f, s.fences_other / f, s.fences_no_data / f);
    {
        std::vector<std::pair<u64, u64>> top(s.other_labels.begin(), s.other_labels.end());
        std::sort(top.begin(), top.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        for (size_t i = 0; i < std::min<size_t>(top.size(), 6); ++i) {
            std::printf(" %#llx x%.1f", static_cast<unsigned long long>(top[i].first), top[i].second / f);
        }
        std::printf(" (%zu labels)\n", top.size());
    }
    {
        // O1: CPU -> GPU bytes per frame; O4: interrupt delivery.
        static u64 last_buf = 0, last_img = 0, last_const = 0, last_irq = 0, last_irq_ns = 0;
        const u64 buf = Gow3Stats::buffer_upload_bytes.load(), img = Gow3Stats::image_upload_bytes.load();
        const u64 cst = Gow3Stats::constant_copy_bytes.load(), irq = Gow3Stats::irq_signals.load();
        const u64 irq_ns = Gow3Stats::irq_signal_ns.load();
        const double irqs = double(irq - last_irq);
        std::printf("P0 uploads per frame: buffers %.2f MiB, images %.2f MiB, constant ring copies %.2f MiB; "
                    "interrupts %.0f per frame, %.2f us each, %.1f%% of one thread\n",
                    (buf - last_buf) / f / 1048576.0, (img - last_img) / f / 1048576.0,
                    (cst - last_const) / f / 1048576.0, irqs / f, irqs ? (irq_ns - last_irq_ns) / irqs / 1000.0 : 0.0,
                    (irq_ns - last_irq_ns) / 5e9 * 100.0);
        last_buf = buf, last_img = img, last_const = cst, last_irq = irq, last_irq_ns = irq_ns;
    }
    s.fences_irq = s.fences_gpu_label = s.fences_other = s.fences_no_data = 0;
    s.other_labels.clear();
    static constexpr const char* buckets[NumBuckets] = {"0", "1", "2-3", "4-7", "8-15", "16-63", "64-255",
                                                        "256-1023", "1024+"};
    for (u32 side = 0; side < 2; ++side) {
        std::printf("P0 blocks %s (work between effects; mean %.1f):", side ? "compute " : "graphics",
                    s.block_count[side] ? double(s.block_work[side]) / s.block_count[side] : 0.0);
        for (u32 b = 0; b < NumBuckets; ++b) {
            std::printf(" %s:%.1f", buckets[b], s.blocks[side][b] / f);
        }
        std::printf(" per frame\n");
    }
    if (s.frames) {
        static constexpr const char* kinds[NumKinds] = {"buffer reads", "buffer writes", "constant copies",
                                                        "textures"};
        std::printf("P0 memory per frame (MiB, mean/max) over %llu frames:", static_cast<unsigned long long>(s.frames));
        for (u32 k = 0; k < NumKinds; ++k) {
            std::printf(" %s %.1f/%.1f;", kinds[k], s.sum_pages[k] * 4.0 / 1024 / s.frames,
                        s.max_pages[k] * 4.0 / 1024);
        }
        std::printf(" all %.1f/%.1f; ever (MiB):", s.sum_all * 4.0 / 1024 / s.frames, s.max_all * 4.0 / 1024);
        for (u32 k = 0; k < NumKinds; ++k) {
            std::printf(" %s %.1f;", kinds[k], s.ever_pages[k].size() * 4.0 / 1024);
        }
        std::printf("\n");
    }
    std::fflush(stdout);
    s.blocks = {};
    s.block_work = {};
    s.block_count = {};
    s.draws = s.dispatches = s.gfx_submits = s.asc_submits = 0;
    s.effects = {};
    s.effects_by_type = {};
    s.sum_pages = {};
    s.max_pages = {};
    s.sum_all = s.max_all = s.frames = 0;
    s.last_flips = flips_now;
    s.last_report_ms = now;
}

} // namespace Gow3Phase0
