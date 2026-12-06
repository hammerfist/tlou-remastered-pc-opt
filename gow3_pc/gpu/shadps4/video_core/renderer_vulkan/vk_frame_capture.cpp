// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/vk_frame_capture.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <format>
#include <mutex>
#include <string_view>

#include "core/memory.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/texture_cache/image_info.h"
#include "video_core/texture_cache/image_view.h"

namespace Vulkan {

namespace {

struct Target {
    VAddr address{};
    vk::Format format{};
    u32 width{}, height{};
    // gow3 28 Nov 2026 (a puddle's cube map): layers and mip levels of the image, and for sampled
    // images the view the shader reads (type, first level and level count, first layer and
    // layer count); 0 view_levels = not known (targets).
    u32 layers{1}, levels{1};
    u32 view_type{}, view_level{}, view_levels{}, view_layer{}, view_layers{};
    bool operator==(const Target&) const = default;
};

struct Entry {
    bool compute{};
    std::vector<Target> colors;
    Target depth;
    u32 draws{};
    u64 indices{};
    std::vector<u64> shaders; ///< vs/ps pairs (graphics) or cs (compute), first few
    std::vector<std::pair<Target, bool>> sampled; ///< textures (false) and storage images (true)
    std::string note;
    std::vector<std::string> buffers; ///< dumped constants, per draw
};

// GPU thread only.
std::vector<Entry> entries;
std::atomic<long> capture_passes_override{0};
std::vector<std::pair<Target, bool>> pending_sampled;
std::vector<std::string> pending_buffers;

void AddBuffers(Entry& entry) {
    // Constants of full-screen passes (post-processing: camera matrices) and of the first draw
    // of each geometry pass.
    if (entry.draws <= 4) {
        for (auto& b : pending_buffers) {
            entry.buffers.push_back(std::move(b));
        }
    } else if (static const bool all = [] {
                   const char* env = std::getenv("GOW3_CAPTURE_ALL_BUFFERS");
                   return env && env[0] == '1';
               }();
               all) {
        // gow3: GOW3_CAPTURE_ALL_BUFFERS=1 also lists the address/size of every later draw's or
        // dispatch's buffers (header line only), to follow data between passes.
        for (auto& b : pending_buffers) {
            entry.buffers.push_back(std::format("{} (draw {})", b.substr(0, b.find('\n')),
                                                entry.draws));
        }
    }
    pending_buffers.clear();
}
bool pass_open = false;
std::mutex display_mutex;
std::vector<VAddr> display_buffers;
// gow3: read on every draw; the game registers a handful of display buffers once.
std::array<std::atomic<VAddr>, 16> display_list{};
std::atomic<u32> display_count{0};

Target ToTarget(const VideoCore::ImageInfo& info) {
    return {.address = info.guest_address,
            .format = info.pixel_format,
            .width = info.size.width,
            .height = info.size.height,
            .layers = info.resources.layers,
            .levels = info.resources.levels};
}

std::string Describe(const Target& t) {
    if (!t.address) {
        return "-";
    }
    std::string out =
        std::format("{:#x} {} {}x{}", t.address, vk::to_string(t.format), t.width, t.height);
    if (t.layers != 1 || t.levels != 1) {
        out += std::format(" layers {} mips {}", t.layers, t.levels);
    }
    if (t.view_levels) {
        out += std::format(" (view {} mips {}+{} layers {}+{})",
                           AmdGpu::NameOf(static_cast<AmdGpu::ImageType>(t.view_type)),
                           t.view_level, t.view_levels, t.view_layer, t.view_layers);
    }
    return out;
}

// GOW3_CAPTURE_DRAW_PS=<hex>,... or the file GOW3_CAPTURE_DRAW_PS_FILE (read when a capture
// is armed, so it can change while the game runs): each draw of these pixel shaders gets its
// textures listed in order of binding in the pass note ("all" for every draw).
std::vector<u64> draw_ps; // GPU thread while recording; set when armed (flip thread, idle)

void ParseDrawPs(std::string_view text) {
    draw_ps.clear();
    if (text.find("all") != std::string_view::npos) {
        draw_ps.push_back(~u64{0});
        return;
    }
    const std::string copy{text};
    for (const char* p = copy.c_str(); *p;) {
        char* end = nullptr;
        const u64 value = std::strtoull(p, &end, 16);
        if (end == p) {
            ++p;
            continue;
        }
        draw_ps.push_back(value);
        p = end;
    }
}

void LoadDrawPs() {
    if (const char* env = std::getenv("GOW3_CAPTURE_DRAW_PS"); env && env[0]) {
        ParseDrawPs(env);
        return;
    }
    draw_ps.clear();
    const char* path = std::getenv("GOW3_CAPTURE_DRAW_PS_FILE");
    if (!path || !path[0]) {
        return;
    }
    if (FILE* f = std::fopen(path, "r")) {
        char buffer[1024]{};
        const size_t n = std::fread(buffer, 1, sizeof(buffer) - 1, f);
        std::fclose(f);
        ParseDrawPs(std::string_view{buffer, n});
    }
}

bool ListDrawTextures(u64 ps_hash) {
    return std::ranges::any_of(draw_ps, [&](u64 h) { return h == ps_hash || h == ~u64{0}; });
}

void AddSampled(Entry& entry) {
    for (const auto& s : pending_sampled) {
        if (std::ranges::find(entry.sampled, s) == entry.sampled.end()) {
            entry.sampled.push_back(s);
        }
    }
    pending_sampled.clear();
}

void AddShader(Entry& entry, u64 hash) {
    if (std::ranges::find(entry.shaders, hash) == entry.shaders.end()) {
        entry.shaders.push_back(hash);
    }
}

std::mutex result_mutex;
std::string result; ///< for the menu (FrameCapture::LastResult)

void SetResult(std::string text) {
    std::printf("Frame capture: %s\n", text.c_str());
    std::scoped_lock lk{result_mutex};
    result = std::move(text);
}

// GOW3_CAPTURE_DIR, else <user>/captures (GOW3_GPU_USER_DIR, the saves folder).
std::filesystem::path CaptureDir() {
    if (const char* dir = std::getenv("GOW3_CAPTURE_DIR"); dir && dir[0]) {
        return dir;
    }
    const char* user = std::getenv("GOW3_GPU_USER_DIR");
    return std::filesystem::path(user && user[0] ? user : "user") / "captures";
}

void Write(VAddr presented) {
    const auto dir = CaptureDir();
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const std::time_t now = std::time(nullptr);
    char stamp[32];
    std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", std::localtime(&now));
    static u32 sequence = 0;
    const std::string path = (dir / std::format("frame_{}_{}.txt", stamp, ++sequence)).string();
    FILE* f = std::fopen(path.c_str(), "w");
    if (!f) {
        std::printf("Frame capture: cannot write %s\n", path.c_str());
        SetResult("Capture failed: cannot write " + path);
        return;
    }
    std::fprintf(f, "presented buffer %#llx\n", static_cast<unsigned long long>(presented));
    u32 index = 0;
    for (const auto& e : entries) {
        if (e.compute) {
            std::fprintf(f, "\n#%u COMPUTE dispatches %u, cs", index++, e.draws);
        } else {
            std::fprintf(f, "\n#%u PASS draws %u (indices %llu), vs/ps", index++, e.draws,
                         static_cast<unsigned long long>(e.indices));
        }
        for (const u64 h : e.shaders) {
            std::fprintf(f, " %016llx", static_cast<unsigned long long>(h));
        }
        std::fprintf(f, "\n");
        for (size_t i = 0; i < e.colors.size(); ++i) {
            std::fprintf(f, "  color%zu %s\n", i, Describe(e.colors[i]).c_str());
        }
        if (!e.compute) {
            std::fprintf(f, "  depth  %s\n", Describe(e.depth).c_str());
        }
        for (const auto& [t, storage] : e.sampled) {
            std::fprintf(f, "  %s %s\n", storage ? "writes " : "samples", Describe(t).c_str());
        }
        if (!e.note.empty()) {
            std::fprintf(f, "  note: %s\n", e.note.c_str());
        }
        for (const auto& b : e.buffers) {
            std::fprintf(f, "%s\n", b.c_str());
        }
    }
    std::fclose(f);
    std::printf("Frame capture: %zu passes written to %s\n", entries.size(), path.c_str());
    SetResult(std::format("Frame captured ({} passes): {}", entries.size(), path));
}

} // namespace

void FrameCapture::OnFlip(VAddr presented_address) {
    last_presented.store(presented_address, std::memory_order_relaxed);
    flips.fetch_add(1, std::memory_order_release);
    static const char* trigger = std::getenv("GOW3_CAPTURE_TRIGGER");
    if (state.load(std::memory_order_relaxed) != Idle) {
        return;
    }
    bool arm = requested.exchange(false, std::memory_order_acq_rel);
    // gow3: the trigger is set for every player (diagnostics); a file-system lookup per flip
    // costs a kernel call, so it is looked for at most every 250 ms (flip thread only).
    static auto last_poll = std::chrono::steady_clock::time_point{};
    const auto poll_due = [] {
        const auto now = std::chrono::steady_clock::now();
        if (now - last_poll < std::chrono::milliseconds(250)) {
            return false;
        }
        last_poll = now;
        return true;
    };
    if (!arm && trigger && poll_due() && std::filesystem::exists(trigger)) {
        std::error_code ec;
        // A number in the trigger file overrides GOW3_CAPTURE_PASSES for this capture.
        if (FILE* f = std::fopen(trigger, "r")) {
            long passes = 0;
            if (std::fscanf(f, "%ld", &passes) == 1 && passes > 0) {
                capture_passes_override.store(passes, std::memory_order_relaxed);
            }
            std::fclose(f);
        }
        std::filesystem::remove(trigger, ec);
        arm = true;
    }
    if (arm) {
        LoadDrawPs();
        state.store(Armed, std::memory_order_release);
        std::printf("Frame capture: armed\n");
    }
}

void FrameCapture::Request() {
    SetResult("Capturing the next frame...");
    requested.store(true, std::memory_order_release);
}

std::string FrameCapture::LastResult() {
    std::scoped_lock lk{result_mutex};
    return result;
}

void FrameCapture::Poll() {}

bool FrameCapture::IsDisplayBuffer(VAddr address) {
    const u32 count = display_count.load(std::memory_order_acquire);
    for (u32 i = 0; i < count; ++i) {
        if (display_list[i].load(std::memory_order_relaxed) == address) {
            return true;
        }
    }
    if (count < display_list.size()) {
        return false;
    }
    std::scoped_lock lk{display_mutex};
    return std::ranges::find(display_buffers, address) != display_buffers.end();
}

void FrameCapture::AddDisplayBuffer(VAddr address) {
    std::scoped_lock lk{display_mutex};
    if (std::ranges::find(display_buffers, address) == display_buffers.end()) {
        display_buffers.push_back(address);
        const u32 count = display_count.load(std::memory_order_relaxed);
        if (count < display_list.size()) {
            display_list[count].store(address, std::memory_order_relaxed);
            display_count.store(count + 1, std::memory_order_release);
        }
    }
}

void FrameCapture::BeginPass(const VideoCore::ImageInfo* const* colors, u32 num_colors,
                             const VideoCore::ImageInfo* depth) {
    std::vector<Target> targets;
    bool display = false;
    {
        std::scoped_lock lk{display_mutex};
        for (u32 i = 0; i < num_colors; ++i) {
            targets.push_back(colors[i] ? ToTarget(*colors[i]) : Target{});
            display |= colors[i] && std::ranges::find(display_buffers, colors[i]->guest_address) !=
                                        display_buffers.end();
        }
    }
    // Frame boundaries in the command stream: the pass that writes a display buffer as its only
    // target. gow3: God of War III also draws scene passes (two targets) into display buffers.
    // GOW3_CAPTURE_PASSES=<n>: record the next n passes, without frame boundaries (the
    // game pipelines its frames; neither flips nor display buffer passes delimit them).
    static const long pass_limit = [] {
        const char* v = std::getenv("GOW3_CAPTURE_PASSES");
        return v ? std::strtol(v, nullptr, 10) : 0L;
    }();
    const long override_limit = capture_passes_override.load(std::memory_order_relaxed);
    const long limit = override_limit > 0 ? override_limit : pass_limit;
    if (limit > 0) {
        display = false;
        const auto current = state.load(std::memory_order_relaxed);
        if (current == Armed) {
            entries.clear();
            pending_sampled.clear();
            pending_buffers.clear();
            pass_open = false;
            state.store(Recording, std::memory_order_release);
        } else if (current == Recording && entries.size() >= size_t(limit)) {
            Write(last_presented.load(std::memory_order_relaxed));
            entries.clear();
            pending_sampled.clear();
            pending_buffers.clear();
            state.store(Idle, std::memory_order_release);
            return;
        }
    } else {
        display = display && targets.size() == 1;
    }
    const bool new_pass = !(pass_open && !entries.empty() && !entries.back().compute &&
                            entries.back().colors == targets);
    if (display && new_pass) {
        if (state.load(std::memory_order_relaxed) == Recording) {
            Write(last_presented.load(std::memory_order_relaxed));
            entries.clear();
            pending_sampled.clear();
            pending_buffers.clear();
            state.store(Idle, std::memory_order_release);
            return;
        }
        entries.clear();
        pending_sampled.clear();
        pending_buffers.clear();
        pass_open = false;
        state.store(Recording, std::memory_order_release);
    }
    if (state.load(std::memory_order_relaxed) != Recording) {
        pending_sampled.clear();
        pending_buffers.clear();
        return;
    }
    const Target d = depth ? ToTarget(*depth) : Target{};
    if (pass_open && !entries.empty() && !entries.back().compute &&
        entries.back().colors == targets && entries.back().depth == d) {
        return;
    }
    entries.push_back({.compute = false, .colors = std::move(targets), .depth = d});
    pass_open = true;
}

void FrameCapture::Draw(u64 vs_hash, u64 ps_hash, u32 num_indices, u32 num_instances) {
    if (state.load(std::memory_order_relaxed) != Recording || entries.empty() ||
        entries.back().compute) {
        return;
    }
    auto& e = entries.back();
    ++e.draws;
    e.indices += u64(num_indices) * std::max(num_instances, 1u);
    if (ListDrawTextures(ps_hash)) {
        e.note += std::format("\n  draw {} ps {:08x} textures:", e.draws, ps_hash);
        for (size_t i = 0; i < pending_sampled.size(); ++i) {
            e.note += std::format("\n    [{}] {}{}", i, pending_sampled[i].second ? "writes " : "",
                                  Describe(pending_sampled[i].first));
        }
    }
    AddShader(e, vs_hash);
    AddShader(e, ps_hash);
    AddSampled(e);
    AddBuffers(e);
}

void FrameCapture::Dispatch(u64 cs_hash, u32 x, u32 y, u32 z) {
    if (state.load(std::memory_order_relaxed) != Recording) {
        pending_sampled.clear();
        pending_buffers.clear();
        return;
    }
    if (!entries.empty() && entries.back().compute && !entries.back().shaders.empty() &&
        entries.back().shaders[0] == cs_hash) {
        ++entries.back().draws;
        static const bool all = [] {
            const char* env = std::getenv("GOW3_CAPTURE_ALL_BUFFERS");
            return env && env[0] == '1';
        }();
        if (all) {
            entries.back().note += std::format(" | {}x{}x{}", x, y, z);
        }
    } else {
        entries.push_back({.compute = true, .draws = 1, .shaders = {cs_hash}});
        entries.back().note = std::format("groups {}x{}x{}", x, y, z);
    }
    AddSampled(entries.back());
    AddBuffers(entries.back());
    pass_open = false;
}

void FrameCapture::Buffer(u64 stage_hash, u32 slot, VAddr address, const void* data, u64 size) {
    u64 bytes = std::min<u64>(size, 1024) & ~u64(3);
    std::string out = std::format("  buffer stage {:016x} slot {} at {:#x} size {}:", stage_hash,
                                  slot, address, size);
    // gow3 18 Oct 2026: guest buffers are read through the backing view, which reports unmapped
    // memory instead of faulting. A compute dispatch bound a buffer at guest address 0 and the
    // capture read it directly: a capture requested in play ended the game with a null read.
    std::array<float, 256> copy{};
    if (address != 0) {
        if (!Core::Memory::Instance()->TryReadBacking(address, copy.data(), bytes)) {
            pending_buffers.push_back(out + " (not readable)");
            return;
        }
        data = copy.data();
    } else if (data == nullptr) {
        bytes = 0;
    }
    const auto* words = static_cast<const float*>(data);
    for (u64 i = 0; i < bytes / 4; ++i) {
        if (i % 8 == 0) {
            out += std::format("\n    [{:3}]", i);
        }
        out += std::format(" {:12.6g}", words[i]);
    }
    pending_buffers.push_back(std::move(out));
}

void FrameCapture::Sampled(const VideoCore::ImageInfo& info, bool storage,
                           const VideoCore::ImageViewInfo* view) {
    if (pending_sampled.size() < 64) {
        Target t = ToTarget(info);
        if (view) {
            t.view_type = static_cast<u32>(view->type);
            t.view_level = view->range.base.level;
            t.view_levels = view->range.extent.levels;
            t.view_layer = view->range.base.layer;
            t.view_layers = view->range.extent.layers;
        }
        pending_sampled.emplace_back(t, storage);
    }
}

void FrameCapture::Note(const char* text) {
    if (!entries.empty()) {
        entries.back().note += text;
    }
}

} // namespace Vulkan
