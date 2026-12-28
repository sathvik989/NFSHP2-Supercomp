// The webgpu.h subset the GS backend (runtime/src/gs/gpu) and a game port's native renderer use, implemented directly
// on Vulkan (PS2_GPU_API=vulkan, docs: VULKAN.md in the port). The callers stay as they are; what goes is wgpu's cost per
// call (validation, resource state tracking, locks and reference counting on every command), which was most of the
// window thread's time in busy scenes.
//
// What it keeps from WebGPU, so the pictures are the same:
//   - shaders: the same WGSL through naga (the compiler inside wgpu) with wgpu's Vulkan options (vk/shaderc, Rust),
//     override constants resolved per pipeline as wgpu does
//   - the y flip: a negative viewport height, as wgpu-hal
//   - ordering: a full memory barrier before each dispatch, render pass and copy that follows other work in the same
//     command buffer, and at the start of each command buffer (WebGPU orders everything submitted to its queue)
//   - queue writes (writeBuffer / writeTexture) land before the next submit's work, through a staging ring
//   - new buffers and textures read as zero
// Images stay in VK_IMAGE_LAYOUT_GENERAL their whole life (VK_KHR_unified_image_layouts makes that free); only
// swapchain images move to PRESENT_SRC for presenting.
//
// Lifetimes: objects are reference counted; a command encoder holds a reference to everything it records, kept until
// the GPU has finished that submit, so a Release never frees what the GPU still uses. Callbacks (buffer maps, work
// done) run from wgpuDevicePoll / wgpuInstanceProcessEvents, as with wgpu's AllowProcessEvents.
//
// Threads: object creation, queue calls and polling are safe from any thread; an encoder belongs to the thread that
// made it (each thread has its own command pool).
//
// PS2_GPU_TIMING=1: GPU time per kind of work, printed once a second (gpu_timing below).
//
// Not implemented (the callers do not use them): timestamp queries (wgpuAdapterHasFeature says no), storage textures
// in render passes, MSAA, mipmapped copies, stencil.

#include "ps2/flight.hpp"
#include "ps2/os.hpp"
#include "ps2/system.hpp"
#include "ps2/rt_stats.hpp"
#include <webgpu/webgpu.h>
#include <webgpu/wgpu.h>

#include <vulkan/vulkan.h>
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <vulkan/vulkan_win32.h>
#undef small  // (windows.h makes these words macros)
#undef near
#undef far
#define PS2_VK_SURFACE_EXTENSIONS VK_KHR_WIN32_SURFACE_EXTENSION_NAME
#elif defined(__APPLE__)
#include <vulkan/vulkan_metal.h>
#define PS2_VK_SURFACE_EXTENSIONS VK_EXT_METAL_SURFACE_EXTENSION_NAME
#elif !defined(PS2_PLATFORM_PS5)  // (the console has no window system: its surface is the display's own, VK_KHR_display - H145)
typedef struct _XDisplay Display;
typedef unsigned long Window;
typedef unsigned long VisualID;
#include <vulkan/vulkan_wayland.h>
#include <vulkan/vulkan_xlib.h>
#define PS2_VK_SURFACE_EXTENSIONS VK_KHR_XLIB_SURFACE_EXTENSION_NAME, VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME
#else
#define PS2_VK_SURFACE_EXTENSIONS VK_KHR_DISPLAY_EXTENSION_NAME, VK_KHR_GET_DISPLAY_PROPERTIES_2_EXTENSION_NAME
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <thread>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <pthread.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif
#include <sys/stat.h>
#include <unistd.h>

extern "C" std::uint32_t *ps2_shaderc_compile(const char *source, const char *const *keys, const double *values, std::size_t count,
                                              const char *entry, std::uint32_t stage, std::uint32_t robust, std::size_t *words,
                                              char *error, std::size_t error_len);
extern "C" void ps2_shaderc_free(std::uint32_t *words);

namespace ps2 {
std::uint64_t frame_count();
}

extern "C" __attribute__((weak)) void ps2_note_visible_hitch(double gap_ms, unsigned repeats, unsigned skipped);  // runtime/src/quick_keys.inc

// The Rust presenter (H42, RUST_RENDERER_DESIGN.md section 11; the game port's crate, native/rust_assets/src/present.rs):
// NFS_PRESENTER=rust hands the swapchain and everything from "a finished picture" to "on the screen" to it. Weak: a
// build without the crate keeps this file's presenter. The device side it uses: ps2vk_handles / ps2vk_submit / ... below.
extern "C" __attribute__((weak)) void nfs_present_configure(VkSurfaceKHR surface, std::uint32_t width, std::uint32_t height, VkFormat format,
                                                            VkColorSpaceKHR color_space, VkPresentModeKHR mode, std::uint32_t images);
extern "C" __attribute__((weak)) void nfs_present_picture(void *texture, std::uint64_t tick, std::int64_t tick_ns, std::int64_t previous_tick_ns);
extern "C" __attribute__((weak)) void nfs_present_blend_picture(void *texture, std::uint64_t tick, float alpha);
extern "C" __attribute__((weak)) void nfs_present_every_refresh();
extern "C" __attribute__((weak)) bool nfs_present_display_timing(double *period_ms, double *phase_error_ms);
extern "C" __attribute__((weak)) int nfs_present_blend_alphas(std::int64_t tick_ns, std::int64_t previous_tick_ns, float *alphas, int max);
extern "C" __attribute__((weak)) bool nfs_present_blend_target(std::uint64_t *tick, float *alpha);

namespace {
const bool g_rust_presenter = [] {
    const char *v = std::getenv("NFS_PRESENTER");
    const bool asked = v && std::strcmp(v, "rust") == 0;
    const bool linked = nfs_present_configure && nfs_present_picture && nfs_present_blend_picture && nfs_present_every_refresh && nfs_present_display_timing &&
                        nfs_present_blend_alphas && nfs_present_blend_target;
    const char *inline_present = std::getenv("PS2_PRESENTER");  // =0: the GS backend presents itself (needs this file's swapchain)
    // (not with blending yet, NFS_BLEND=1: in-between pictures through it lose presents, H42; blending is rebuilt in the Rust
    // renderer, C1 / D1)
    const char *blend = std::getenv("NFS_BLEND");
    const bool blending = blend && *blend == '1';
    const bool usable = linked && !(inline_present && std::strcmp(inline_present, "0") == 0) && !blending;
    if (asked)
        std::fprintf(stderr, "[presenter] NFS_PRESENTER=rust: %s\n",
                     usable ? "the Rust presenter" : !linked ? "not in this build, the C++ presenter" : blending ? "not with NFS_BLEND=1 yet, the C++ presenter" : "not with PS2_PRESENTER=0, the C++ path");
    return asked && usable;
}();
}  // namespace

namespace {

// ---------------------------------------------------------------------------------------------------------------------
// objects

struct Object {
    std::atomic<std::uint32_t> refs{1};
    std::atomic<std::uint64_t> tag{0};  // the last encoder / write batch that took a reference (skips repeats)
    virtual ~Object() = default;
};

void add_ref(Object *o) {
    if (o) o->refs.fetch_add(1, std::memory_order_relaxed);
}
void release(Object *o) {
    if (o && o->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete o;
}

std::string str(WGPUStringView v) {
    if (!v.data) return {};
    return v.length == WGPU_STRLEN ? std::string(v.data) : std::string(v.data, v.length);
}

void check(VkResult r, const char *what) {
    if (r != VK_SUCCESS) std::fprintf(stderr, "[vk] %s failed: %d\n", what, static_cast<int>(r));
    if (r == VK_ERROR_DEVICE_LOST) {
        std::fprintf(stderr, "[vk] the device was lost\n");
        // (H171; before: abort, the window gone without a word) the player is told, the run's report is finished, the run ends
        ps2::fatal("The graphics card stopped responding, and the game has to close.\n\n"
                   "This happens when the graphics driver crashes or restarts, or when the card runs out of memory.\n\n"
                   "Starting the game again usually works. If it keeps happening, install the newest driver for your graphics card, "
                   "and try a lower resolution or ray tracing off.");
    }
}

struct CmdPool;

struct Global {
    VkInstance instance = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties props{};
    VkPhysicalDeviceMemoryProperties mem{};
    VkDevice dev = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    std::uint32_t family = 0;
    std::uint32_t robust = 0;  // ps2_shaderc_compile's robust bits
    bool unified_layouts = false;
    bool present_timing = false;  // VK_KHR_present_id2 + present_wait2 enabled (the presenter times each refresh)
    PFN_vkWaitForPresent2KHR wait_for_present = nullptr;
#ifdef __APPLE__
    PFN_vkExportMetalObjectsEXT export_metal = nullptr;  // (the presenter: the screen's image taken before the queue's lock)
#endif
    // VK_EXT_present_timing (H41, only with PS2_REPEAT_LOG=2: on mutter it makes Mesa show every present a refresh late,
    // so not for measuring repeats): the compositor's own times for each present (GPU done,
    // taken by the compositor, first pixel out), read back after the present wait
    bool stage_timing = false;
    PFN_vkSetSwapchainPresentTimingQueueSizeEXT set_timing_queue_size = nullptr;
    PFN_vkGetPastPresentationTimingEXT get_past_timing = nullptr;
    PFN_vkGetSwapchainTimeDomainPropertiesEXT get_time_domains = nullptr;
    VkSemaphore timeline = VK_NULL_HANDLE;
    std::atomic<std::uint64_t> submitted{0}, completed{0};
    VkPipelineCache cache = VK_NULL_HANDLE;
    std::string cache_path;
    WGPUUncapturedErrorCallbackInfo errors{};
    std::atomic<std::uint64_t> next_tag{1};
    // (RAY_TRACING_PLAN.md R0, NFS_RT=1) ray tracing: VK_KHR_acceleration_structure + ray_query enabled; vertex / index buffers
    // made with device addresses as acceleration structure build inputs
    bool rt = false;
    bool rt_possible = false;  // the device has what it needs, wanted or not
    std::uint32_t rt_scratch_align = 256;
    PFN_vkCreateAccelerationStructureKHR create_as = nullptr;
    PFN_vkDestroyAccelerationStructureKHR destroy_as = nullptr;
    PFN_vkGetAccelerationStructureBuildSizesKHR as_sizes = nullptr;
    PFN_vkCmdBuildAccelerationStructuresKHR build_as = nullptr;
    PFN_vkGetAccelerationStructureDeviceAddressKHR as_address = nullptr;
    bool memory_budget = false;  // VK_EXT_memory_budget: the graphics memory in use, for the problem report (ps2vk_memory_use)
} g;

// ---------------------------------------------------------------------------------------------------------------------
// memory

std::uint32_t memory_type(std::uint32_t bits, VkMemoryPropertyFlags want, VkMemoryPropertyFlags fallback) {
    for (VkMemoryPropertyFlags flags : {want, fallback})
        for (std::uint32_t i = 0; i < g.mem.memoryTypeCount; ++i)
            if ((bits & (1u << i)) && (g.mem.memoryTypes[i].propertyFlags & flags) == flags) return i;
    return 0;
}

struct Allocation {
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void *mapped = nullptr;
    bool coherent = true;
};

// PS2_VK_UPLOAD_LOG=1 (H23): per thread, once a second: queue writes (count, bytes), the time spent waiting for the queue
// lock, in the staging ring (a full ring waits for the GPU, under the lock), copying into staging, and in memory allocation
// (buffers / textures made); to see what slows uploads made by two threads at once.
namespace upload_log {
const bool on = [] { const char *v = std::getenv("PS2_VK_UPLOAD_LOG"); return v && *v && *v != '0'; }();
struct Acc {
    long tid = 0;
    std::atomic<std::uint64_t> writes{0}, bytes{0}, lock_ns{0}, staging_ns{0}, copy_ns{0}, alloc_ns{0}, allocs{0};
};
std::mutex g_list_mutex;
std::vector<Acc *> g_list;
Acc &mine() {
    thread_local Acc *a = [] {
        auto *n = new Acc;
#ifdef __linux__
        n->tid = static_cast<long>(syscall(SYS_gettid));
#else
        n->tid = static_cast<long>(reinterpret_cast<std::uintptr_t>(pthread_self()));
#endif
        std::lock_guard lock(g_list_mutex);
        g_list.push_back(n);
        return n;
    }();
    return *a;
}
std::int64_t now() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
void maybe_print() {
    static std::atomic<std::int64_t> last{0};
    const std::int64_t t = now();
    std::int64_t l = last.load();
    if (t - l < 1'000'000'000 || !last.compare_exchange_strong(l, t)) return;
    std::lock_guard lock(g_list_mutex);
    for (Acc *a : g_list) {
        const std::uint64_t w = a->writes.exchange(0), al = a->allocs.exchange(0);
        const double lk = a->lock_ns.exchange(0) / 1e6, st = a->staging_ns.exchange(0) / 1e6, cp = a->copy_ns.exchange(0) / 1e6, an = a->alloc_ns.exchange(0) / 1e6;
        const std::uint64_t by = a->bytes.exchange(0);
        if (!w && !al) continue;
        std::fprintf(stderr, "[vk upload] thread %ld: %llu writes (%.1f MB): waiting for the queue lock %.1f ms, staging %.1f ms, copying %.1f ms; %llu allocations %.1f ms\n", a->tid,
                     static_cast<unsigned long long>(w), by / 1048576.0, lk, st, cp, static_cast<unsigned long long>(al), an);
    }
}
}

// (H153) the GPU memory alive, by kind: what a run holds on to (PS2_MEMORY_LOG on the PC, always in the console's log)
namespace live {
enum Kind { kTargets, kTextures, kBuffers, kStructures, kKinds };
const char *const kNames[kKinds] = {"render targets", "textures", "buffers", "ray structures"};
std::atomic<std::int64_t> bytes[kKinds], count[kKinds];
struct Held {  // one object's part, taken back when it goes
    std::int64_t size = 0;
    Kind kind = kBuffers;
    void set(Kind k, std::uint64_t n) {
        kind = k, size = static_cast<std::int64_t>(n);
        bytes[k].fetch_add(size, std::memory_order_relaxed), count[k].fetch_add(1, std::memory_order_relaxed);
    }
    ~Held() {
        if (size) bytes[kind].fetch_sub(size, std::memory_order_relaxed), count[kind].fetch_sub(1, std::memory_order_relaxed);
    }
};
// (2026-12-25, the car select's 2 GB of render targets) each live render target's name, size and bytes: PS2_MEMORY_LOG=2 lists them
struct Target { std::string what; std::uint64_t bytes; };
std::mutex targets_m;
std::unordered_map<const void *, Target> targets;
bool targets_on() { static const bool on = [] { const char *v = std::getenv("PS2_MEMORY_LOG"); return v && *v == '2'; }(); return on; }
void target_born(const void *t, std::uint64_t n);
void target_gone(const void *t) {
    if (!targets_on()) return;
    std::lock_guard lock(targets_m);
    targets.erase(t);
}
}

// (H170, GPU_SUPPORT_PLAN.md phase 1) out of graphics memory is not the end of the run: the renderer is asked to free what it can
// do without (ps2vk_set_memory_relief: called on the thread that failed; texture copies not drawn lately go), the allocation is tried
// again - also in the other memory types the object allows (the PC's own memory on a card with its own) - for up to a second.
// Before: the failure was logged, the object bound to nothing and the device was lost (GitHub issue 2, a 2 GB card).
// PS2_GPU_MEMORY_HARD=<MB>: the test - an allocation that would take what we hold past that is refused as the card would.
std::atomic<void (*)()> g_memory_relief{nullptr};
extern "C" void ps2vk_set_memory_relief(void (*fn)()) { g_memory_relief.store(fn); }
VkResult allocate_once(const VkMemoryAllocateInfo &ai, VkDeviceMemory *memory) {
    static const double hard = [] { const char *v = std::getenv("PS2_GPU_MEMORY_HARD"); return v && *v ? std::atof(v) * 1048576.0 : 0.0; }();
    if (hard > 0.0) {
        std::int64_t held = 0;
        for (int k = 0; k < live::kKinds; ++k) held += live::bytes[k].load(std::memory_order_relaxed);
        if (static_cast<double>(held) + static_cast<double>(ai.allocationSize) > hard) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    return vkAllocateMemory(g.dev, &ai, nullptr, memory);
}

Allocation allocate(const VkMemoryRequirements &req, VkMemoryPropertyFlags want, VkMemoryPropertyFlags fallback, bool map, bool address = false) {
    const std::int64_t alloc_from = upload_log::on ? upload_log::now() : 0;
    struct Timed {
        std::int64_t from;
        ~Timed() {
            if (!upload_log::on) return;
            upload_log::Acc &a = upload_log::mine();
            a.alloc_ns += upload_log::now() - from, ++a.allocs;
        }
    } timed{alloc_from};
    Allocation a;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = memory_type(req.memoryTypeBits, want, fallback);
    VkMemoryAllocateFlagsInfo flags{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
    flags.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    if (address) ai.pNext = &flags;
    VkResult made = allocate_once(ai, &a.memory);
    if (made == VK_ERROR_OUT_OF_DEVICE_MEMORY || made == VK_ERROR_OUT_OF_HOST_MEMORY) {
        static std::atomic<int> events{0};
        const int event = ++events;
        const std::uint32_t first = ai.memoryTypeIndex;
        const VkMemoryPropertyFlags must = want & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;  // (a mapped one stays mappable)
        int tries = 0;
        for (; tries < 40 && made != VK_SUCCESS; ++tries) {
            if (auto relief = g_memory_relief.load()) relief();
            if (tries) std::this_thread::sleep_for(std::chrono::milliseconds(25));  // (the render thread's turn to free, when this is another)
            ai.memoryTypeIndex = first;
            made = allocate_once(ai, &a.memory);
            for (std::uint32_t i = 0; made != VK_SUCCESS && i < g.mem.memoryTypeCount; ++i) {
                if (i == first || !(req.memoryTypeBits & (1u << i)) || (g.mem.memoryTypes[i].propertyFlags & must) != must) continue;
                ai.memoryTypeIndex = i;
                made = allocate_once(ai, &a.memory);
            }
        }
        if (event <= 20 || event % 200 == 0)
            std::fprintf(stderr, "[vk] out of graphics memory (%.1f MB asked; time %d): %s after %d %s%s\n", static_cast<double>(req.size) / 1048576.0, event,
                         made == VK_SUCCESS ? "got it" : "STILL NONE", tries, tries == 1 ? "try" : "tries",
                         made == VK_SUCCESS && ai.memoryTypeIndex != first ? " (in another kind of memory)" : "");
        if (made != VK_SUCCESS) ai.memoryTypeIndex = first;
    }
    check(made, "vkAllocateMemory");
    a.coherent = (g.mem.memoryTypes[ai.memoryTypeIndex].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
    if (map) check(vkMapMemory(g.dev, a.memory, 0, VK_WHOLE_SIZE, 0, &a.mapped), "vkMapMemory");
    return a;
}

// ---------------------------------------------------------------------------------------------------------------------
// formats

VkFormat vk_format(WGPUTextureFormat f) {
    switch (f) {
    case WGPUTextureFormat_R8Unorm: return VK_FORMAT_R8_UNORM;
    case WGPUTextureFormat_R32Float: return VK_FORMAT_R32_SFLOAT;
    case WGPUTextureFormat_R32Uint: return VK_FORMAT_R32_UINT;
    case WGPUTextureFormat_RGBA8Unorm: return VK_FORMAT_R8G8B8A8_UNORM;
    case WGPUTextureFormat_RGBA8UnormSrgb: return VK_FORMAT_R8G8B8A8_SRGB;
    case WGPUTextureFormat_BGRA8Unorm: return VK_FORMAT_B8G8R8A8_UNORM;
    case WGPUTextureFormat_BGRA8UnormSrgb: return VK_FORMAT_B8G8R8A8_SRGB;
    case WGPUTextureFormat_RGB10A2Unorm: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;  // (PS2_HDR: the HDR10 swapchain and its pictures)
    case WGPUTextureFormat_RG16Float: return VK_FORMAT_R16G16_SFLOAT;  // (H131 R6: the upscalers' motion vectors)
    case WGPUTextureFormat_RGBA16Float: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case WGPUTextureFormat_RGBA32Float: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case WGPUTextureFormat_Depth16Unorm: return VK_FORMAT_D16_UNORM;
    case WGPUTextureFormat_Depth24Plus:
    case WGPUTextureFormat_Depth32Float: return VK_FORMAT_D32_SFLOAT;
    default: return VK_FORMAT_UNDEFINED;
    }
}

WGPUTextureFormat wgpu_format(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8G8B8A8_UNORM: return WGPUTextureFormat_RGBA8Unorm;
    case VK_FORMAT_R8G8B8A8_SRGB: return WGPUTextureFormat_RGBA8UnormSrgb;
    case VK_FORMAT_B8G8R8A8_UNORM: return WGPUTextureFormat_BGRA8Unorm;
    case VK_FORMAT_B8G8R8A8_SRGB: return WGPUTextureFormat_BGRA8UnormSrgb;
    case VK_FORMAT_R16G16B16A16_SFLOAT: return WGPUTextureFormat_RGBA16Float;
    default: return WGPUTextureFormat_Undefined;
    }
}

bool is_depth(VkFormat f) { return f == VK_FORMAT_D32_SFLOAT || f == VK_FORMAT_D16_UNORM; }

std::uint32_t texel_bytes(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8_UNORM: return 1;
    case VK_FORMAT_D16_UNORM: return 2;
    case VK_FORMAT_R16G16B16A16_SFLOAT: return 8;
    case VK_FORMAT_R32G32B32A32_SFLOAT: return 16;
    default: return 4;
    }
}

VkCompareOp vk_compare(WGPUCompareFunction c) {
    switch (c) {
    case WGPUCompareFunction_Never: return VK_COMPARE_OP_NEVER;
    case WGPUCompareFunction_Less: return VK_COMPARE_OP_LESS;
    case WGPUCompareFunction_Equal: return VK_COMPARE_OP_EQUAL;
    case WGPUCompareFunction_LessEqual: return VK_COMPARE_OP_LESS_OR_EQUAL;
    case WGPUCompareFunction_Greater: return VK_COMPARE_OP_GREATER;
    case WGPUCompareFunction_NotEqual: return VK_COMPARE_OP_NOT_EQUAL;
    case WGPUCompareFunction_GreaterEqual: return VK_COMPARE_OP_GREATER_OR_EQUAL;
    default: return VK_COMPARE_OP_ALWAYS;
    }
}

VkBlendFactor vk_blend(WGPUBlendFactor f) {
    switch (f) {
    case WGPUBlendFactor_Zero: return VK_BLEND_FACTOR_ZERO;
    case WGPUBlendFactor_One: return VK_BLEND_FACTOR_ONE;
    case WGPUBlendFactor_Src: return VK_BLEND_FACTOR_SRC_COLOR;
    case WGPUBlendFactor_OneMinusSrc: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case WGPUBlendFactor_SrcAlpha: return VK_BLEND_FACTOR_SRC_ALPHA;
    case WGPUBlendFactor_OneMinusSrcAlpha: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case WGPUBlendFactor_Dst: return VK_BLEND_FACTOR_DST_COLOR;
    case WGPUBlendFactor_OneMinusDst: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case WGPUBlendFactor_DstAlpha: return VK_BLEND_FACTOR_DST_ALPHA;
    case WGPUBlendFactor_OneMinusDstAlpha: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case WGPUBlendFactor_SrcAlphaSaturated: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case WGPUBlendFactor_Constant: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case WGPUBlendFactor_OneMinusConstant: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    default: return VK_BLEND_FACTOR_ONE;
    }
}

VkBlendOp vk_blend_op(WGPUBlendOperation o) {
    switch (o) {
    case WGPUBlendOperation_Subtract: return VK_BLEND_OP_SUBTRACT;
    case WGPUBlendOperation_ReverseSubtract: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case WGPUBlendOperation_Min: return VK_BLEND_OP_MIN;
    case WGPUBlendOperation_Max: return VK_BLEND_OP_MAX;
    default: return VK_BLEND_OP_ADD;
    }
}

VkFormat vk_vertex_format(WGPUVertexFormat f) {
    switch (f) {
    case WGPUVertexFormat_Float32: return VK_FORMAT_R32_SFLOAT;
    case WGPUVertexFormat_Float32x2: return VK_FORMAT_R32G32_SFLOAT;
    case WGPUVertexFormat_Float32x3: return VK_FORMAT_R32G32B32_SFLOAT;
    case WGPUVertexFormat_Float32x4: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case WGPUVertexFormat_Uint32: return VK_FORMAT_R32_UINT;
    case WGPUVertexFormat_Uint32x2: return VK_FORMAT_R32G32_UINT;
    case WGPUVertexFormat_Uint32x4: return VK_FORMAT_R32G32B32A32_UINT;
    case WGPUVertexFormat_Unorm8x4: return VK_FORMAT_R8G8B8A8_UNORM;
    case WGPUVertexFormat_Snorm8x4: return VK_FORMAT_R8G8B8A8_SNORM;
    case WGPUVertexFormat_Uint8x4: return VK_FORMAT_R8G8B8A8_UINT;
    case WGPUVertexFormat_Unorm16x2: return VK_FORMAT_R16G16_UNORM;
    case WGPUVertexFormat_Sint16x2: return VK_FORMAT_R16G16_SINT;
    default: return VK_FORMAT_UNDEFINED;
    }
}

VkShaderStageFlags vk_stages(WGPUShaderStage s) {
    VkShaderStageFlags f = 0;
    if (s & WGPUShaderStage_Vertex) f |= VK_SHADER_STAGE_VERTEX_BIT;
    if (s & WGPUShaderStage_Fragment) f |= VK_SHADER_STAGE_FRAGMENT_BIT;
    if (s & WGPUShaderStage_Compute) f |= VK_SHADER_STAGE_COMPUTE_BIT;
    return f;
}

// ---------------------------------------------------------------------------------------------------------------------
// command pools: one per thread that records (the pool is only touched by its thread; finished command buffers come
// back through `free`, under its lock)

struct CmdPool {
    VkCommandPool pool = VK_NULL_HANDLE;
    std::mutex m;
    std::vector<VkCommandBuffer> free;
};

CmdPool *thread_pool() {
    thread_local CmdPool *pool = nullptr;
    if (!pool) {
        pool = new CmdPool;  // lives as long as the process (command buffers in flight may still come back to it)
        VkCommandPoolCreateInfo ci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        ci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        ci.queueFamilyIndex = g.family;
        check(vkCreateCommandPool(g.dev, &ci, nullptr, &pool->pool), "vkCreateCommandPool");
    }
    return pool;
}

VkCommandBuffer begin_commands(CmdPool *pool) {
    VkCommandBuffer cb = VK_NULL_HANDLE;
    {
        std::lock_guard<std::mutex> lock(pool->m);
        if (!pool->free.empty()) cb = pool->free.back(), pool->free.pop_back();
    }
    if (cb) {
        vkResetCommandBuffer(cb, 0);
    } else {
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = pool->pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        check(vkAllocateCommandBuffers(g.dev, &ai, &cb), "vkAllocateCommandBuffers");
    }
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cb, &bi);
    return cb;
}

// H26 #2: secondary command buffers (a render pass recorded on several threads, ps2vk_parallel_pass_*), from a pool of
// their own per thread so that give_back's free lists stay one level each
CmdPool *thread_secondary_pool() {
    thread_local CmdPool *pool = nullptr;
    if (!pool) {
        pool = new CmdPool;  // (as thread_pool's: lives as long as the process)
        VkCommandPoolCreateInfo ci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        ci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        ci.queueFamilyIndex = g.family;
        check(vkCreateCommandPool(g.dev, &ci, nullptr, &pool->pool), "vkCreateCommandPool");
    }
    return pool;
}

VkCommandBuffer begin_secondary(CmdPool *pool, const VkCommandBufferInheritanceInfo *inheritance) {
    VkCommandBuffer cb = VK_NULL_HANDLE;
    {
        std::lock_guard<std::mutex> lock(pool->m);
        if (!pool->free.empty()) cb = pool->free.back(), pool->free.pop_back();
    }
    if (cb) {
        vkResetCommandBuffer(cb, 0);
    } else {
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = pool->pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_SECONDARY;
        ai.commandBufferCount = 1;
        check(vkAllocateCommandBuffers(g.dev, &ai, &cb), "vkAllocateCommandBuffers");
    }
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT | VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT;
    bi.pInheritanceInfo = inheritance;
    vkBeginCommandBuffer(cb, &bi);
    return cb;
}

void give_back(CmdPool *pool, VkCommandBuffer cb) {
    std::lock_guard<std::mutex> lock(pool->m);
    pool->free.push_back(cb);
}

// Everything before it (in this command buffer and in earlier submits) is finished and visible to everything after.
void full_barrier(VkCommandBuffer cb) {
    VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    mb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    mb.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    mb.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    mb.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.memoryBarrierCount = 1;
    di.pMemoryBarriers = &mb;
    vkCmdPipelineBarrier2(cb, &di);
}

// The command buffer's writes are visible to the host once its submit is complete (mapped read-back buffers).
void host_barrier(VkCommandBuffer cb) {
    VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    mb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    mb.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    mb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
    mb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.memoryBarrierCount = 1;
    di.pMemoryBarriers = &mb;
    vkCmdPipelineBarrier2(cb, &di);
}

void image_barrier(VkCommandBuffer cb, VkImage image, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 src_stage,
                   VkAccessFlags2 src_access, VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access) {
    VkImageMemoryBarrier2 ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    ib.srcStageMask = src_stage, ib.srcAccessMask = src_access, ib.dstStageMask = dst_stage, ib.dstAccessMask = dst_access;
    ib.oldLayout = from, ib.newLayout = to;
    ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ib.image = image;
    ib.subresourceRange = {aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.imageMemoryBarrierCount = 1;
    di.pImageMemoryBarriers = &ib;
    vkCmdPipelineBarrier2(cb, &di);
}

// ---------------------------------------------------------------------------------------------------------------------
// GPU timing (PS2_GPU_TIMING=1): a timestamp before and after each dispatch, render pass, copy and batch of queue
// writes, labelled by the kind of work (shader module : entry point; a render pass by its first pipeline). Each
// command buffer writes into query pools of its own, read once its submit has completed (the GPU never waits for
// the read). Once a second it prints the GPU ms per picture of each kind and their sum. Off: nothing is recorded.

namespace gpu_timing {

bool on = false;
bool dispatches = true;  // each compute dispatch timed too (macOS: only with PS2_GPU_TIMING, below)
// PS2_GPU_TIMING=pipelines (H28): a render pass's time split at every pipeline change (a timestamp pair per stretch, kind
// = its pipeline) instead of all of it under the pass's first pipeline. The timestamps between draws make the GPU finish
// one stretch before the next starts, so the sum grows a little; for finding where a pass's time goes.
const bool split_passes = [] { const char *v = std::getenv("PS2_GPU_TIMING"); return v && std::strcmp(v, "pipelines") == 0; }();
constexpr std::uint32_t kPassReserve = 128;  // queries a split pass may use (no pool reset inside a pass)
double ns_per_tick = 1.0;
std::uint64_t valid_mask = ~0ull;
constexpr std::uint32_t kPoolQueries = 256;  // even: a pair never straddles two pools

// kinds that are not a pipeline's
enum : std::uint32_t { kClearOnly, kCopyBuffer, kCopyTexture, kQueueWrites };

// the timestamps one command buffer writes
struct Timer {
    std::vector<VkQueryPool> pools;    // all full but the last
    std::vector<std::uint32_t> filled; // queries written into each but the last (fewer than a full pool after a reserve)
    std::uint32_t used = 0;            // queries written into the last
    std::vector<std::uint32_t> kinds;  // one per pair
    std::uint64_t picture = 0;         // PS2_GPU_PICTURE_LOG: the picture it was recorded for
};

struct Totals {
    std::uint64_t ticks = 0, count = 0;
};

std::mutex m;  // everything below
std::vector<std::string> names;
std::unordered_map<std::string, std::uint32_t> ids;
std::vector<VkQueryPool> free_pools;
std::vector<Totals> totals;
std::uint64_t pictures = 0;
std::chrono::steady_clock::time_point last_print;
std::vector<std::uint64_t> results;
std::uint64_t serial = 0;  // pictures so far (picture())
// H39: pictures handed over by the render thread (ps2vk_present_picture): PS2_GPU_PICTURE_LOG's pictures. Counting at
// the presents (as before) put two pictures' work in one line whenever a handed-over picture was never presented (a
// newer one replaced it before its refresh): the "slow" pictures at exactly twice the usual work.
std::atomic<std::uint64_t> produced{0};

// PS2_GPU_PICTURE_LOG=<file> (H29, the benchmark; turns the timing on): one line per picture the render thread hands
// over (H39; it was per present): the game frame when its GPU work was collected and its timed GPU ms (every command
// buffer begun since the previous hand-over, the presenter's blits included), largest kind. A picture is written once work of a picture 3 later has come back.
std::FILE *const picture_log = [] {
    const char *path = std::getenv("PS2_GPU_PICTURE_LOG");
    std::FILE *f = path && *path ? std::fopen(path, "w") : nullptr;
    if (f) setvbuf(f, nullptr, _IOLBF, 0), std::fprintf(f, "picture frame gpu_ms top_kind top_ms\n");
    return f;
}();
struct PictureTicks {
    std::uint64_t ticks = 0;
    std::vector<std::pair<std::uint32_t, std::uint64_t>> kinds;
    std::vector<std::uint32_t> counts;  // per kinds entry: timed pieces (passes, or stretches with =pipelines)
};
// PS2_GPU_PICTURE_KINDS=<first>-<last>[,<first>-<last>...] (H38, H39: a list): pictures collected at game frames in
// those ranges list every kind of their work in the picture log too: `  <ms> <count> "<kind>"` lines after the
// picture's own line, largest first
const std::vector<std::pair<std::uint64_t, std::uint64_t>> picture_kinds = [] {
    std::vector<std::pair<std::uint64_t, std::uint64_t>> out;
    const char *v = std::getenv("PS2_GPU_PICTURE_KINDS");
    for (const char *p = v; p && *p;) {
        unsigned long long a = 0, b = 0;
        int used = 0;
        if (std::sscanf(p, "%llu-%llu%n", &a, &b, &used) != 2) break;
        out.emplace_back(a, b);
        p += used;
        if (*p != ',') break;
        ++p;
    }
    return out;
}();
bool picture_kinds_at(std::uint64_t frame) {
    for (const auto &[a, b] : picture_kinds)
        if (frame >= a && frame <= b) return true;
    return false;
}
std::map<std::uint64_t, PictureTicks> per_picture;
// (RAY_TRACING_PLAN.md 14) the ray tracing governor's input: each picture's GPU ms (ps2vk_gpu_picture_ms), kept without the
// log; `quiet`: timing on for that alone (no per-second lines)
bool track_pictures = false, quiet = false;
std::atomic<float> last_picture_ms{0.0f};

std::uint32_t kind(const std::string &name) {
    std::lock_guard<std::mutex> lock(m);
    auto [it, added] = ids.emplace(name, static_cast<std::uint32_t>(names.size()));
    if (added) names.push_back(name), totals.emplace_back();
    return it->second;
}

void enable(std::uint32_t valid_bits) {
    on = true;
    ns_per_tick = g.props.limits.timestampPeriod;
    valid_mask = valid_bits >= 64 ? ~0ull : (1ull << valid_bits) - 1;
    last_print = std::chrono::steady_clock::now();
    kind("draw (clear only)"), kind("copy buffer to buffer"), kind("copy texture to buffer (downloads)"), kind("queue writes (uploads)");
    std::fprintf(stderr, "[vk] GPU timing on (%.2f ns per tick, %u valid bits)\n", ns_per_tick, valid_bits);
}

// The timestamp before a piece of work (outside render passes: a fresh pool is reset here).
void begin(Timer *&t, VkCommandBuffer cb, std::uint32_t kind, std::uint32_t reserve = 2) {
    if (!t) {
        t = new Timer;
        t->picture = produced.load(std::memory_order_relaxed);
    }
    if (t->pools.empty() || t->used + reserve > kPoolQueries) {
        VkQueryPool pool = VK_NULL_HANDLE;
        {
            std::lock_guard<std::mutex> lock(m);
            if (!free_pools.empty()) pool = free_pools.back(), free_pools.pop_back();
        }
        if (!pool) {
            VkQueryPoolCreateInfo ci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
            ci.queryType = VK_QUERY_TYPE_TIMESTAMP;
            ci.queryCount = kPoolQueries;
            check(vkCreateQueryPool(g.dev, &ci, nullptr, &pool), "vkCreateQueryPool");
        }
        vkCmdResetQueryPool(cb, pool, 0, kPoolQueries);
        if (!t->pools.empty()) t->filled.push_back(t->used);
        t->pools.push_back(pool);
        t->used = 0;
    }
    vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, t->pools.back(), t->used++);
    t->kinds.push_back(kind);
}

// The timestamp after it (written once everything before it has finished).
void end(Timer *t, VkCommandBuffer cb) {
    if (t) vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, t->pools.back(), t->used++);
}

// A command buffer that was never submitted: its pools go back unread (the next user resets them).
void discard(Timer *t) {
    if (!t) return;
    std::lock_guard<std::mutex> lock(m);
    free_pools.insert(free_pools.end(), t->pools.begin(), t->pools.end());
    delete t;
}

void print_locked(const std::chrono::steady_clock::time_point now) {
    const double seconds = std::chrono::duration<double>(now - last_print).count();
    const double per = pictures ? static_cast<double>(pictures) : seconds;
    std::vector<std::uint32_t> order;
    std::uint64_t sum = 0;
    for (std::uint32_t i = 0; i < totals.size(); ++i)
        if (totals[i].count) order.push_back(i), sum += totals[i].ticks;
    std::sort(order.begin(), order.end(), [](std::uint32_t a, std::uint32_t b) { return totals[a].ticks > totals[b].ticks; });
    const double to_ms = ns_per_tick * 1e-6 / per;
    std::string line;
    char part[160];
    std::snprintf(part, sizeof part, "[gpu-time] frame %llu, %llu pictures in %.2f s: %.2f ms/%s", static_cast<unsigned long long>(ps2::frame_count()),
                  static_cast<unsigned long long>(pictures), seconds, sum * to_ms, pictures ? "picture" : "s");
    line += part;
    for (std::uint32_t i : order) {
        std::snprintf(part, sizeof part, " | %s %.2f (%.1f)", names[i].c_str(), totals[i].ticks * to_ms, totals[i].count / per);
        line += part;
    }
    std::fprintf(stderr, "%s\n", line.c_str());
    for (Totals &t : totals) t = Totals{};
    pictures = 0;
    last_print = now;
}

// PS2_GPU_SPIKE=<ms> (H25b): every command buffer whose own timed work took longer on the GPU, with its kinds (largest
// first), the game frame and the time between its submit and its completion being seen.
const double g_spike_ms = [] { const char *v = std::getenv("PS2_GPU_SPIKE"); return v && *v ? std::atof(v) : 0.0; }();

// A completed command buffer's timestamps into the totals; its pools go back.
void collect(Timer *t) {
    if (!t) return;
    std::lock_guard<std::mutex> lock(m);
    std::vector<std::pair<std::uint64_t, std::uint32_t>> mine;  // PS2_GPU_SPIKE: this command buffer's ticks per kind
    std::uint64_t first = 0, last = 0;
    std::size_t pair = 0;
    for (std::size_t p = 0; p < t->pools.size(); ++p) {
        const std::uint32_t n = p + 1 == t->pools.size() ? t->used : t->filled[p];
        results.resize(n);
        if (n && vkGetQueryPoolResults(g.dev, t->pools[p], 0, n, n * sizeof(std::uint64_t), results.data(), sizeof(std::uint64_t),
                                       VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
            for (std::uint32_t i = 0; i + 1 < n; i += 2) {
                const std::uint32_t kind = t->kinds[pair + i / 2];
                Totals &k = totals[kind];
                const std::uint64_t ticks = (results[i + 1] - results[i]) & valid_mask;
                k.ticks += ticks;
                ++k.count;
                if (picture_log || track_pictures) {
                    PictureTicks &pt = per_picture[t->picture];
                    pt.ticks += ticks;
                    auto it = std::find_if(pt.kinds.begin(), pt.kinds.end(), [&](const auto &e) { return e.first == kind; });
                    if (it == pt.kinds.end()) pt.kinds.push_back({kind, ticks}), pt.counts.push_back(1);
                    else it->second += ticks, ++pt.counts[static_cast<std::size_t>(it - pt.kinds.begin())];
                }
                if (g_spike_ms > 0.0) {
                    if (!first || results[i] < first) first = results[i];
                    last = std::max(last, results[i + 1]);
                    auto it = std::find_if(mine.begin(), mine.end(), [&](const auto &e) { return e.second == kind; });
                    if (it == mine.end()) mine.push_back({ticks, kind});
                    else it->first += ticks;
                }
            }
        pair += n / 2;
        free_pools.push_back(t->pools[p]);
    }
    if (picture_log || track_pictures)
        while (!per_picture.empty() && per_picture.begin()->first + 3 < t->picture) {
            const auto &[number, pt] = *per_picture.begin();
            last_picture_ms.store(static_cast<float>(static_cast<double>(pt.ticks) * ns_per_tick * 1e-6), std::memory_order_relaxed);
            if (ps2::flight::on()) {  // the flight recorder's GPU channel: the picture's GPU ms and its largest kind of work
                std::uint32_t big = 0;
                std::uint64_t big_ticks = 0;
                for (const auto &[kind, ticks] : pt.kinds)
                    if (ticks > big_ticks) big = kind, big_ticks = ticks;
                ps2::flight::note(ps2::flight::kGpuPicture, static_cast<double>(pt.ticks) * ns_per_tick * 1e-6, static_cast<double>(number),
                                  pt.kinds.empty() ? nullptr : names[big].c_str());
            }
            if (!picture_log) {
                per_picture.erase(per_picture.begin());
                continue;
            }
            std::uint32_t top = 0;
            std::uint64_t top_ticks = 0;
            for (const auto &[kind, ticks] : pt.kinds)
                if (ticks > top_ticks) top = kind, top_ticks = ticks;
            std::fprintf(picture_log, "%llu %llu %.3f %s %.3f\n", static_cast<unsigned long long>(number), static_cast<unsigned long long>(ps2::frame_count()),
                         static_cast<double>(pt.ticks) * ns_per_tick * 1e-6, pt.kinds.empty() ? "-" : ('"' + names[top] + '"').c_str(),
                         static_cast<double>(top_ticks) * ns_per_tick * 1e-6);
            const std::uint64_t frame = ps2::frame_count();
            if (picture_kinds_at(frame)) {
                std::vector<std::size_t> order(pt.kinds.size());
                for (std::size_t k = 0; k < order.size(); ++k) order[k] = k;
                std::sort(order.begin(), order.end(), [&](std::size_t x, std::size_t y) { return pt.kinds[x].second > pt.kinds[y].second; });
                for (std::size_t k : order)
                    std::fprintf(picture_log, "  %.3f %u \"%s\"\n", static_cast<double>(pt.kinds[k].second) * ns_per_tick * 1e-6, pt.counts[k], names[pt.kinds[k].first].c_str());
            }
            per_picture.erase(per_picture.begin());
        }
    delete t;
    if (g_spike_ms > 0.0 && !mine.empty()) {
        std::uint64_t sum = 0;
        for (const auto &e : mine) sum += e.first;
        const double total_ms = static_cast<double>(sum) * ns_per_tick * 1e-6;
        if (total_ms > g_spike_ms) {
            std::sort(mine.begin(), mine.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
            std::string line;
            char part[160];
            std::snprintf(part, sizeof part, "[gpu-spike] frame %llu: one command buffer %.2f ms of timed work (first to last timestamp %.2f ms):",
                          static_cast<unsigned long long>(ps2::frame_count()), total_ms, static_cast<double>((last - first) & valid_mask) * ns_per_tick * 1e-6);
            line += part;
            for (std::size_t i = 0; i < mine.size() && i < 8; ++i) {
                std::snprintf(part, sizeof part, " %s %.2f;", names[mine[i].second].c_str(), static_cast<double>(mine[i].first) * ns_per_tick * 1e-6);
                line += part;
            }
            std::fprintf(stderr, "%s\n", line.c_str());
        }
    }
    const auto now = std::chrono::steady_clock::now();
    if (!quiet && now - last_print >= std::chrono::seconds(1)) print_locked(now);
}

void picture() {
    std::lock_guard<std::mutex> lock(m);
    ++pictures;
    ++serial;
}

}  // namespace gpu_timing

}  // namespace

// ---------------------------------------------------------------------------------------------------------------------
// the webgpu.h objects

struct WGPUInstanceImpl : Object {};
struct WGPUAdapterImpl : Object {};
struct WGPUDeviceImpl : Object {};
struct WGPUQueueImpl : Object {};
struct WGPUQuerySetImpl : Object {};

struct RtStructure;
void release_rt(RtStructure *s);
void rt_free_slot(bool texture, std::uint32_t slot);
struct WGPUBufferImpl : Object {
    VkBuffer buffer = VK_NULL_HANDLE;
    Allocation memory;
    live::Held held;
    std::uint64_t size = 0;
    RtStructure *blas = nullptr;  // (RAY_TRACING_PLAN.md R0) a mesh's vertex buffer: its bottom-level structure, made on first use
    std::uint32_t rt_slot = 0;    // (R0) its slot in the bindless set's buffers (0: none)
    ~WGPUBufferImpl() override {
        live::target_gone(this);  // (H170: the buffers are listed with the render targets, PS2_MEMORY_LOG=2)
        release_rt(blas);
        rt_free_slot(false, rt_slot);
        if (buffer) vkDestroyBuffer(g.dev, buffer, nullptr);
        if (memory.memory) vkFreeMemory(g.dev, memory.memory, nullptr);
    }
};

struct WGPUSurfaceImpl;

struct WGPUTextureImpl : Object {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    live::Held held;
    VkFormat format = VK_FORMAT_UNDEFINED;
    WGPUTextureFormat wgpu_format = WGPUTextureFormat_Undefined;
    std::uint32_t width = 0, height = 0, mips = 1;
    WGPUSurfaceImpl *surface = nullptr;  // a swapchain image (not owned)
    std::uint32_t image_index = 0;
    std::string label;                   // (GPU timing: a pass with no draw named by its first target's)
    std::uint32_t rt_slot = 0;           // (RAY_TRACING_PLAN.md R0) its slot in the bindless set's textures (0: none) and its view there
    VkImageView rt_view = VK_NULL_HANDLE;
    ~WGPUTextureImpl() override {
        live::target_gone(this);
        rt_free_slot(true, rt_slot);
        if (rt_view) vkDestroyImageView(g.dev, rt_view, nullptr);
        if (!surface && image) vkDestroyImage(g.dev, image, nullptr);
        if (memory) vkFreeMemory(g.dev, memory, nullptr);
    }
};

struct WGPUTextureViewImpl : Object {
    VkImageView view = VK_NULL_HANDLE;
    WGPUTextureImpl *texture = nullptr;  // referenced
    std::uint32_t width = 0, height = 0;
    ~WGPUTextureViewImpl() override {
        if (view) vkDestroyImageView(g.dev, view, nullptr);
        release(texture);
    }
};

struct WGPUSamplerImpl : Object {
    VkSampler sampler = VK_NULL_HANDLE;
    ~WGPUSamplerImpl() override {
        if (sampler) vkDestroySampler(g.dev, sampler, nullptr);
    }
};

struct WGPUBindGroupLayoutImpl : Object {
    VkDescriptorSetLayout layout = VK_NULL_HANDLE;
    std::unordered_map<std::uint32_t, VkDescriptorType> types;
    ~WGPUBindGroupLayoutImpl() override {
        if (layout) vkDestroyDescriptorSetLayout(g.dev, layout, nullptr);
    }
};

struct WGPUPipelineLayoutImpl : Object {
    VkPipelineLayout layout = VK_NULL_HANDLE;
    std::vector<WGPUBindGroupLayoutImpl *> sets;  // referenced
    ~WGPUPipelineLayoutImpl() override {
        if (layout) vkDestroyPipelineLayout(g.dev, layout, nullptr);
        for (WGPUBindGroupLayoutImpl *s : sets) release(s);
    }
};

namespace {

// descriptor pools: sets are allocated from the newest pool, a full pool starts another; freed sets go back to theirs
std::mutex g_pool_mutex;
std::vector<VkDescriptorPool> g_pools;

VkDescriptorPool new_pool() {
    const VkDescriptorPoolSize sizes[] = {
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 4096},  {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 4096},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 8192},  {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 512},
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 8192},   {VK_DESCRIPTOR_TYPE_SAMPLER, 4096},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 512},
    };
    std::vector<VkDescriptorPoolSize> all(std::begin(sizes), std::end(sizes));
    if (g.rt) all.push_back({VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 64});  // (RAY_TRACING_PLAN.md R0: the TLAS)
    VkDescriptorPoolCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    ci.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    ci.maxSets = 4096;
    ci.poolSizeCount = static_cast<std::uint32_t>(all.size());
    ci.pPoolSizes = all.data();
    VkDescriptorPool pool = VK_NULL_HANDLE;
    check(vkCreateDescriptorPool(g.dev, &ci, nullptr, &pool), "vkCreateDescriptorPool");
    g_pools.push_back(pool);
    return pool;
}

}  // namespace

struct WGPUBindGroupImpl : Object {
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    std::vector<Object *> resources;  // referenced: the layout, buffers, views, samplers
    ~WGPUBindGroupImpl() override {
        if (set) {
            std::lock_guard<std::mutex> lock(g_pool_mutex);
            vkFreeDescriptorSets(g.dev, pool, 1, &set);
        }
        for (Object *o : resources) release(o);
    }
};

struct WGPUShaderModuleImpl : Object {
    std::string wgsl;
    std::string name;  // the descriptor's label (GPU timing)
};

struct WGPUComputePipelineImpl : Object {
    VkPipeline pipeline = VK_NULL_HANDLE;
    WGPUPipelineLayoutImpl *layout = nullptr;  // referenced
    std::uint32_t kind = 0;                    // GPU timing
    ~WGPUComputePipelineImpl() override {
        if (pipeline) vkDestroyPipeline(g.dev, pipeline, nullptr);
        release(layout);
    }
};

struct WGPURenderPipelineImpl : Object {
    VkPipeline pipeline = VK_NULL_HANDLE;
    WGPUPipelineLayoutImpl *layout = nullptr;  // referenced
    std::uint32_t kind = 0;                    // GPU timing: the kind of a render pass that sets it first
    ~WGPURenderPipelineImpl() override {
        if (pipeline) vkDestroyPipeline(g.dev, pipeline, nullptr);
        release(layout);
    }
};

struct WGPUCommandBufferImpl : Object {
    CmdPool *pool = nullptr;
    VkCommandBuffer cb = VK_NULL_HANDLE;  // null once submitted
    std::vector<std::pair<CmdPool *, VkCommandBuffer>> secondaries;  // executed in it (ps2vk_parallel_pass_*), back with it
    std::vector<Object *> refs;
    WGPUSurfaceImpl *surface = nullptr;  // renders into this surface's acquired image
    gpu_timing::Timer *timer = nullptr;
    ~WGPUCommandBufferImpl() override {
        if (cb) give_back(pool, cb);  // never submitted
        if (cb) for (auto &c : secondaries) give_back(c.first, c.second);
        gpu_timing::discard(timer);
        for (Object *o : refs) release(o);
    }
};

struct WGPUCommandEncoderImpl : Object {
    CmdPool *pool = nullptr;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    std::uint64_t id = 0;
    std::vector<Object *> refs;
    std::vector<std::pair<CmdPool *, VkCommandBuffer>> secondaries;  // ps2vk_parallel_pass_execute's (go with the command buffer)
    bool dirty = true;  // work recorded since the last barrier (true at the start: earlier submits)
    WGPUSurfaceImpl *surface = nullptr;
    gpu_timing::Timer *timer = nullptr;
    void use(Object *o) {
        if (!o || o->tag.load(std::memory_order_relaxed) == id) return;
        o->tag.store(id, std::memory_order_relaxed);
        add_ref(o);
        refs.push_back(o);
    }
    void barrier() {
        if (dirty) full_barrier(cb), dirty = false;
    }
    ~WGPUCommandEncoderImpl() override {
        if (cb) give_back(pool, cb);  // not finished
        for (auto &c : secondaries) give_back(c.first, c.second);
        gpu_timing::discard(timer);
        for (Object *o : refs) release(o);
    }
};

namespace {

// bind groups set on a pass, bound with the pipeline's layout when a draw or dispatch needs them
struct Bindings {
    static constexpr std::uint32_t kSets = 6;  // (RAY_TRACING_PLAN.md R1: the surface sets + the TLAS and the bindless set)
    WGPUBindGroupImpl *groups[kSets] = {};
    std::uint32_t offsets[kSets][8] = {};
    std::uint32_t counts[kSets] = {};
    std::uint32_t dirty = 0;
    VkPipelineLayout bound_layout = VK_NULL_HANDLE;

    void set(std::uint32_t index, WGPUBindGroupImpl *group, std::size_t count, const std::uint32_t *offs) {
        if (index >= kSets) return;
        groups[index] = group;
        counts[index] = static_cast<std::uint32_t>(std::min<std::size_t>(count, 8));
        for (std::uint32_t i = 0; i < counts[index]; ++i) offsets[index][i] = offs[i];
        dirty |= 1u << index;
    }
    void flush(VkCommandBuffer cb, VkPipelineBindPoint point, const WGPUPipelineLayoutImpl *layout) {
        if (!layout) return;
        if (layout->layout != bound_layout) bound_layout = layout->layout, dirty = (1u << kSets) - 1;
        const std::uint32_t sets = static_cast<std::uint32_t>(layout->sets.size());
        for (std::uint32_t i = 0; i < sets && i < kSets; ++i)
            if ((dirty & (1u << i)) && groups[i])
                vkCmdBindDescriptorSets(cb, point, layout->layout, i, 1, &groups[i]->set, counts[i], offsets[i]);
        dirty = 0;
    }
};

}  // namespace

struct WGPUComputePassEncoderImpl : Object {
    WGPUCommandEncoderImpl *encoder = nullptr;
    WGPUComputePipelineImpl *pipeline = nullptr;
    Bindings bindings;
};

struct WGPURenderPassEncoderImpl : Object {
    WGPUCommandEncoderImpl *encoder = nullptr;
    // H26 #2, ps2vk_parallel_pass_*: a pass whose contents are secondary command buffers (the attachments' formats and size
    // for the chunks' inheritance), or a chunk (owner: its own encoder over a secondary command buffer)
    bool secondary_contents = false;
    std::vector<VkFormat> color_formats;
    VkFormat depth_format = VK_FORMAT_UNDEFINED;
    std::uint32_t pass_width = 0, pass_height = 0;
    WGPUCommandEncoderImpl *chunk_encoder = nullptr;
    WGPURenderPipelineImpl *pipeline = nullptr;
    Bindings bindings;
    std::vector<WGPUTextureImpl *> swapchain_images;  // colour attachments that are swapchain images
    bool timed = false;                               // GPU timing: the pass's kind is set (its first pipeline)
};

struct WGPUSurfaceImpl : Object {
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkColorSpaceKHR color_space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    std::uint32_t width = 0, height = 0;
    std::vector<VkImage> images;
    std::vector<VkSemaphore> present_ready;  // per image: signalled by the submit that renders it
    struct Acquire {
        VkSemaphore semaphore = VK_NULL_HANDLE;
        std::uint64_t serial = 0;  // the submit that waited for it
    };
    std::vector<Acquire> acquires;
    // the last acquire (PS2_PRESENT_LOG's timeline, H25): waiting for the GPU to finish with the slot, in
    // vkAcquireNextImageKHR, and its result
    double last_gpu_wait_ms = 0, last_acquire_ms = 0;
    VkResult last_acquire_status = VK_SUCCESS;
    // the configuration last given (wgpuSurfaceConfigure), for the presenter's own recreation on SUBOPTIMAL /
    // OUT_OF_DATE (H25: the GS backend's acquire path, which reconfigured, is not used when the presenter presents)
    WGPUTextureFormat config_format = WGPUTextureFormat_Undefined;
    std::uint32_t config_width = 0, config_height = 0, config_latency = 2;
    WGPUPresentMode config_mode = WGPUPresentMode_Fifo;
    bool configured = false;
    std::uint32_t next_acquire = 0;
    // the image handed out by wgpuSurfaceGetCurrentTexture
    bool acquired = false, rendered = false;
    std::uint32_t image = 0, acquire_slot = 0;
    // the presenter thread acquires and presents while the window thread may reconfigure (resizes)
    std::recursive_mutex lock;
    bool timing = false;           // this swapchain has present ids and present waits
    std::uint64_t present_id = 0;  // the id of the last present
    // VK_EXT_present_timing on this swapchain (H41, PS2_REPEAT_LOG=1): the stages asked for each present, the time
    // domain the results come in
    bool stage_timing = false;
    VkPresentStageFlagsEXT stages = 0;
    std::uint64_t time_domain_id = 0;
    VkTimeDomainKHR time_domain = VK_TIME_DOMAIN_DEVICE_KHR;
    ~WGPUSurfaceImpl() override;
};

namespace {

WGPUInstanceImpl g_instance_obj;
WGPUAdapterImpl g_adapter_obj;
WGPUDeviceImpl g_device_obj;
WGPUQueueImpl g_queue_obj;

// ---------------------------------------------------------------------------------------------------------------------
// the queue: submits, the staging ring for queue writes and the work in flight

struct InFlight {
    std::uint64_t serial = 0;
    std::vector<std::pair<CmdPool *, VkCommandBuffer>> cbs;
    std::vector<Object *> refs;
    std::uint64_t staging_end = 0;
    std::vector<std::pair<VkBuffer, VkDeviceMemory>> temps;  // one-off staging buffers
    std::vector<gpu_timing::Timer *> timers;
};

struct MapRequest {
    std::uint64_t serial;
    WGPUBufferImpl *buffer;  // referenced
    WGPUBufferMapCallbackInfo info;
};

struct DoneRequest {
    std::uint64_t serial;
    WGPUQueueWorkDoneCallbackInfo info;
};

struct Queue {
    std::mutex m;
    std::deque<InFlight> in_flight;
    std::vector<MapRequest> maps;
    std::vector<DoneRequest> done;
    // queue writes recorded since the last submit: their own command buffer, submitted first
    CmdPool writes_pool;
    VkCommandBuffer writes = VK_NULL_HANDLE;
    std::uint64_t writes_tag = 0;
    std::vector<Object *> writes_refs;
    std::vector<std::pair<VkBuffer, VkDeviceMemory>> writes_temps;
    gpu_timing::Timer *writes_timer = nullptr;
    struct Range {
        const Object *target;
        std::uint64_t lo, hi;
    };
    std::vector<Range> written;  // since the last barrier in `writes` (a second write over the same bytes needs one)
    // staging ring: positions grow forever, the ring index is position % size
    VkBuffer staging = VK_NULL_HANDLE;
    Allocation staging_memory;
    std::uint64_t staging_size = 0, head = 0, tail = 0;
} q;

constexpr std::uint64_t kStagingSize = 64ull << 20;

// The queue's own command pool (queue writes, presents of undrawn images), used under the queue lock.
CmdPool *queue_pool() {
    if (!q.writes_pool.pool) {
        VkCommandPoolCreateInfo ci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        ci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        ci.queueFamilyIndex = g.family;
        check(vkCreateCommandPool(g.dev, &ci, nullptr, &q.writes_pool.pool), "vkCreateCommandPool");
    }
    return &q.writes_pool;
}

void writes_begin() {
    if (q.writes) return;
    q.writes = begin_commands(queue_pool());
    q.writes_tag = g.next_tag.fetch_add(1);
    full_barrier(q.writes);  // after everything submitted earlier
    q.written.clear();
    if (gpu_timing::on) gpu_timing::begin(q.writes_timer, q.writes, gpu_timing::kQueueWrites);
}

void writes_use(Object *o) {
    if (!o || o->tag.load(std::memory_order_relaxed) == q.writes_tag) return;
    o->tag.store(q.writes_tag, std::memory_order_relaxed);
    add_ref(o);
    q.writes_refs.push_back(o);
}

// A write of [lo, hi) of target: a barrier first when an earlier write in this batch overlaps it.
void writes_order(const Object *target, std::uint64_t lo, std::uint64_t hi) {
    for (const Queue::Range &r : q.written)
        if (r.target == target && r.lo < hi && lo < r.hi) {
            full_barrier(q.writes);
            q.written.clear();
            break;
        }
    q.written.push_back({target, lo, hi});
}

void process_completed();
void maybe_save_pipeline_cache();

// PS2_VK_WAIT_LOG=<ms>: every wait of the CPU for the GPU longer than that, with where it came from and the game frame
// (the hitch hunt: which waits make the window thread late); once a second, the total of all waits.
struct WaitLog {
    double threshold = -1.0;
    std::mutex m;
    std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
    double total_ms = 0.0;
    unsigned count = 0;
    WaitLog() {
        if (const char *v = std::getenv("PS2_VK_WAIT_LOG")) threshold = std::atof(v);
    }
    void note(const char *why, double ms) {
        if (threshold < 0.0) return;
        std::lock_guard<std::mutex> lock(m);
        total_ms += ms, ++count;
        if (ms > threshold)
            std::fprintf(stderr, "[vk-wait] frame %llu: %s %.2f ms\n", static_cast<unsigned long long>(ps2::frame_count()), why, ms);
        const auto now = std::chrono::steady_clock::now();
        if (now - since >= std::chrono::seconds(1)) {
            std::fprintf(stderr, "[vk-wait] per second: %u waits, %.1f ms in all\n", count, total_ms);
            since = now, total_ms = 0.0, count = 0;
        }
    }
} g_wait_log;

// H71: what this backend did that can hold up the thread drawing or presenting, counted always (two clock reads per event;
// the events are rare next to the draws) and read by the stutter log (runtime/src/stutter.inc, ps2vk_stutter_text) when it
// writes a block: the CPU's waits for the GPU (and the longest, with its reason), the staging ring running full, pipelines
// made (a compile, maybe seconds without the cache) and the pipeline cache written out (vkGetPipelineCacheData + a file
// write, on the thread that polls: 2 s after the last new pipeline, maybe_save_pipeline_cache).
struct StutterCounts {
    std::atomic<std::uint64_t> waits{0}, wait_ns{0}, wait_max_ns{0}, staging{0}, staging_ns{0}, pipelines{0}, pipeline_ns{0}, pipeline_max_ns{0},
        saves{0}, save_ns{0}, save_bytes{0};
    std::atomic<const char *> wait_max_why{nullptr};
    void max(std::atomic<std::uint64_t> &at, std::uint64_t v) {
        for (std::uint64_t now = at.load(std::memory_order_relaxed); v > now && !at.compare_exchange_weak(now, v);) {}
    }
} g_stutter_counts;

std::uint64_t ns_since(std::chrono::steady_clock::time_point t0) {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
}

// A staging buffer of its own for one write (big ones, or when the ring is taken by this batch), freed with the batch.
void *staging_temp(std::uint64_t bytes, VkBuffer &buffer, std::uint64_t &offset) {
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = bytes;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    check(vkCreateBuffer(g.dev, &bi, nullptr, &buffer), "vkCreateBuffer");
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(g.dev, buffer, &req);
    const Allocation a = allocate(req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, true);
    vkBindBufferMemory(g.dev, buffer, a.memory, 0);
    q.writes_temps.push_back({buffer, a.memory});
    offset = 0;
    return a.mapped;
}

// Room for `bytes` of staging (under the queue lock): a pointer to fill and where it is in `buffer`.
void *staging_alloc(std::uint64_t bytes, VkBuffer &buffer, std::uint64_t &offset) {
    bytes = (bytes + 15) & ~15ull;
    if (bytes > kStagingSize / 4) return staging_temp(bytes, buffer, offset);
    if (!q.staging) {
        q.staging_size = kStagingSize;
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size = q.staging_size;
        bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        check(vkCreateBuffer(g.dev, &bi, nullptr, &q.staging), "vkCreateBuffer");
        VkMemoryRequirements req;
        vkGetBufferMemoryRequirements(g.dev, q.staging, &req);
        q.staging_memory = allocate(req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, true);
        vkBindBufferMemory(g.dev, q.staging, q.staging_memory.memory, 0);
    }
    for (;;) {
        std::uint64_t at = q.head;
        if (at % q.staging_size + bytes > q.staging_size) at = (at / q.staging_size + 1) * q.staging_size;  // wraps
        if (at + bytes - q.tail <= q.staging_size) {
            q.head = at + bytes;
            buffer = q.staging;
            offset = at % q.staging_size;
            return static_cast<std::uint8_t *>(q.staging_memory.mapped) + offset;
        }
        // full: what is in flight frees up as the GPU finishes; with nothing in flight the ring holds only this
        // batch's own writes (not submitted yet), so this one gets a buffer of its own
        if (q.in_flight.empty()) return staging_temp(bytes, buffer, offset);
        const std::uint64_t wait = q.in_flight.front().serial;
        VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
        wi.semaphoreCount = 1, wi.pSemaphores = &g.timeline, wi.pValues = &wait;
        const auto waited_from = std::chrono::steady_clock::now();
        check(vkWaitSemaphores(g.dev, &wi, UINT64_MAX), "vkWaitSemaphores");
        g_wait_log.note("staging ring full (queue writes)", std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - waited_from).count());
        g_stutter_counts.staging.fetch_add(1, std::memory_order_relaxed), g_stutter_counts.staging_ns.fetch_add(ns_since(waited_from), std::memory_order_relaxed);
        // retired here, under the queue lock (the destructors the references may run take no queue lock)
        InFlight done = std::move(q.in_flight.front());
        q.in_flight.pop_front();
        q.tail = std::max(q.tail, done.staging_end);
        for (auto &c : done.cbs) give_back(c.first, c.second);
        for (auto &t : done.temps) vkDestroyBuffer(g.dev, t.first, nullptr), vkFreeMemory(g.dev, t.second, nullptr);
        for (gpu_timing::Timer *t : done.timers) gpu_timing::collect(t);
        for (Object *o : done.refs) release(o);
    }
}

std::uint64_t submit_locked(std::uint32_t count, WGPUCommandBufferImpl *const *buffers) {
    InFlight f;
    std::vector<VkCommandBufferSubmitInfo> cbs;
    if (q.writes) {
        gpu_timing::end(q.writes_timer, q.writes);
        if (q.writes_timer) f.timers.push_back(q.writes_timer), q.writes_timer = nullptr;
        vkEndCommandBuffer(q.writes);
        cbs.push_back({VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, q.writes, 0});
        f.cbs.push_back({&q.writes_pool, q.writes});
        f.refs = std::move(q.writes_refs);
        f.temps = std::move(q.writes_temps);
        q.writes = VK_NULL_HANDLE;
        q.writes_refs.clear();
        q.writes_temps.clear();
    }
    WGPUSurfaceImpl *surface = nullptr;
    for (std::uint32_t i = 0; i < count; ++i) {
        WGPUCommandBufferImpl *b = buffers[i];
        if (!b || !b->cb) continue;
        cbs.push_back({VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, b->cb, 0});
        f.cbs.push_back({b->pool, b->cb});
        f.cbs.insert(f.cbs.end(), b->secondaries.begin(), b->secondaries.end());  // back to their pools when it is done
        b->secondaries.clear();
        f.refs.insert(f.refs.end(), b->refs.begin(), b->refs.end());
        b->refs.clear();
        b->cb = VK_NULL_HANDLE;
        if (b->timer) f.timers.push_back(b->timer), b->timer = nullptr;
        if (b->surface) surface = b->surface;
    }
    const std::uint64_t serial = g.submitted.load() + 1;
    VkSemaphoreSubmitInfo signals[2] = {{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO}, {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO}};
    signals[0].semaphore = g.timeline, signals[0].value = serial, signals[0].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    VkSemaphoreSubmitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.commandBufferInfoCount = static_cast<std::uint32_t>(cbs.size());
    si.pCommandBufferInfos = cbs.data();
    si.signalSemaphoreInfoCount = 1;
    si.pSignalSemaphoreInfos = signals;
    if (surface && surface->acquired && !surface->rendered) {
        WGPUSurfaceImpl::Acquire &a = surface->acquires[surface->acquire_slot];
        wait.semaphore = a.semaphore, wait.stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        signals[1].semaphore = surface->present_ready[surface->image], signals[1].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        si.waitSemaphoreInfoCount = 1, si.pWaitSemaphoreInfos = &wait;
        si.signalSemaphoreInfoCount = 2;
        a.serial = serial;
        surface->rendered = true;
    }
    {
        const ps2::rt_stats::SubmitScope cost;
        check(vkQueueSubmit2(g.queue, 1, &si, VK_NULL_HANDLE), "vkQueueSubmit2");
    }
    g.submitted.store(serial);
    f.serial = serial;
    f.staging_end = q.head;
    q.in_flight.push_back(std::move(f));
    return serial;
}

// Retires the submits the GPU has finished and runs the callbacks they release (not under the queue lock).
void process_completed() {
    std::vector<Object *> drop;
    std::vector<gpu_timing::Timer *> timers;
    std::vector<MapRequest> maps;
    std::vector<DoneRequest> done;
    {
        std::lock_guard<std::mutex> lock(q.m);
        std::uint64_t completed = 0;
        vkGetSemaphoreCounterValue(g.dev, g.timeline, &completed);
        g.completed.store(completed);
        while (!q.in_flight.empty() && q.in_flight.front().serial <= completed) {
            InFlight &f = q.in_flight.front();
            q.tail = std::max(q.tail, f.staging_end);
            for (auto &c : f.cbs) give_back(c.first, c.second);
            for (auto &t : f.temps) vkDestroyBuffer(g.dev, t.first, nullptr), vkFreeMemory(g.dev, t.second, nullptr);
            drop.insert(drop.end(), f.refs.begin(), f.refs.end());
            timers.insert(timers.end(), f.timers.begin(), f.timers.end());
            q.in_flight.pop_front();
        }
        for (std::size_t i = 0; i < q.maps.size();)
            if (q.maps[i].serial <= completed) maps.push_back(q.maps[i]), q.maps[i] = q.maps.back(), q.maps.pop_back();
            else ++i;
        for (std::size_t i = 0; i < q.done.size();)
            if (q.done[i].serial <= completed) done.push_back(q.done[i]), q.done[i] = q.done.back(), q.done.pop_back();
            else ++i;
    }
    for (gpu_timing::Timer *t : timers) gpu_timing::collect(t);
    for (Object *o : drop) release(o);
    for (MapRequest &m : maps) {
        if (!m.buffer->memory.coherent) {
            VkMappedMemoryRange r{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
            r.memory = m.buffer->memory.memory, r.size = VK_WHOLE_SIZE;
            vkInvalidateMappedMemoryRanges(g.dev, 1, &r);
        }
        if (m.info.callback) m.info.callback(WGPUMapAsyncStatus_Success, WGPUStringView{nullptr, 0}, m.info.userdata1, m.info.userdata2);
        release(m.buffer);
    }
    for (DoneRequest &d : done)
        if (d.info.callback) d.info.callback(WGPUQueueWorkDoneStatus_Success, WGPUStringView{nullptr, 0}, d.info.userdata1, d.info.userdata2);
    maybe_save_pipeline_cache();
}


void wait_serial(std::uint64_t serial, const char *why) {
    if (!serial) return;
    const auto t0 = std::chrono::steady_clock::now();
    VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    wi.semaphoreCount = 1, wi.pSemaphores = &g.timeline, wi.pValues = &serial;
    check(vkWaitSemaphores(g.dev, &wi, UINT64_MAX), "vkWaitSemaphores");
    if (g_wait_log.threshold >= 0.0) g_wait_log.note(why, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    const std::uint64_t ns = ns_since(t0);  // H71: the stutter log's count
    StutterCounts &c = g_stutter_counts;
    c.waits.fetch_add(1, std::memory_order_relaxed), c.wait_ns.fetch_add(ns, std::memory_order_relaxed);
    if (ns > c.wait_max_ns.load(std::memory_order_relaxed)) c.max(c.wait_max_ns, ns), c.wait_max_why.store(why, std::memory_order_relaxed);
}

// ---------------------------------------------------------------------------------------------------------------------
// shaders: WGSL -> SPIR-V once per (source, entry point, stage, constants)

std::mutex g_shader_mutex;
std::unordered_map<std::string, VkShaderModule> g_shaders;

constexpr unsigned kSpirvCacheVersion = 1;
extern "C" std::uint64_t ps2_shaderc_fingerprint();  // (the translator's own: its source + Cargo.lock, runtime/src/vk/shaderc/build.rs)
// the SPIR-V file of a translation (shader(): `key` names the entry, the stage and the constants); empty: no cache
std::string spirv_cache_file(const std::string &wgsl, const std::string &key) {
    static const std::string dir = [] {
        const char *off = std::getenv("PS2_SPIRV_CACHE");
        if (off && *off == '0') return std::string();
        std::filesystem::path d = ps2::os::cache_dir();
        if (d.empty()) return std::string();
        d /= "spirv";
        std::error_code error;
        std::filesystem::create_directories(d, error);
        return d.string();
    }();
    if (dir.empty()) return dir;
    std::uint64_t a = 0xcbf29ce484222325ull, b = 0x9e3779b97f4a7c15ull;  // two 64-bit FNV-1a runs (the second from another start, over the key too)
    for (const unsigned char c : wgsl) a = (a ^ c) * 0x100000001b3ull, b = (b ^ c) * 0x100000001b3ull + 0x632be59bd9b4e019ull;
    const std::string tail = key + ":r" + std::to_string(g.robust) + ":v" + std::to_string(kSpirvCacheVersion) + ":f" + std::to_string(ps2_shaderc_fingerprint());
    for (const unsigned char c : tail) a = (a ^ c) * 0x100000001b3ull, b = (b ^ c) * 0x100000001b3ull + 0x632be59bd9b4e019ull;
    char name[40];
    std::snprintf(name, sizeof name, "/%016llx%016llx.spv", static_cast<unsigned long long>(a), static_cast<unsigned long long>(b));
    return dir + name;
}

VkShaderModule shader(const WGPUShaderModuleImpl *module, const std::string &entry, std::uint32_t stage, std::size_t constant_count,
                      const WGPUConstantEntry *constants) {
    std::string key = std::to_string(std::hash<std::string>{}(module->wgsl)) + ":" + std::to_string(module->wgsl.size()) + ":" + entry + ":" +
                      std::to_string(stage);
    std::vector<std::string> names;
    std::vector<const char *> keys;
    std::vector<double> values;
    for (std::size_t i = 0; i < constant_count; ++i) {
        names.push_back(str(constants[i].key));
        values.push_back(constants[i].value);
        key += ":" + names.back() + "=" + std::to_string(constants[i].value);
    }
    for (const std::string &n : names) keys.push_back(n.c_str());
    std::lock_guard<std::mutex> lock(g_shader_mutex);
    if (auto it = g_shaders.find(key); it != g_shaders.end()) return it->second;
    // (H131 R0) the translated SPIR-V kept on disk: a traced pipeline's WGSL module takes naga 25-30 ms to translate, once
    // per pipeline (the race's first traced picture: 14 of them, 268 ms on the render thread). The file's name: a hash of
    // the whole source, the entry, the stage, the constants, the robust bits and kSpirvCacheVersion (raise it when the
    // translator or its options change: runtime/src/vk/shaderc). PS2_SPIRV_CACHE=0: translate every time, as before.
    const std::string file = spirv_cache_file(module->wgsl, key);
    std::vector<std::uint32_t> kept;
    if (!file.empty())
        if (std::FILE *f = std::fopen(file.c_str(), "rb")) {
            std::fseek(f, 0, SEEK_END);
            const long bytes = std::ftell(f);
            std::fseek(f, 0, SEEK_SET);
            if (bytes >= 20 && bytes % 4 == 0) {
                kept.resize(static_cast<std::size_t>(bytes) / 4);
                if (std::fread(kept.data(), 4, kept.size(), f) != kept.size() || kept[0] != 0x07230203u) kept.clear();  // (SPIR-V's magic)
            }
            std::fclose(f);
        }
    char error[8192] = {};
    std::size_t words = kept.size();
    std::uint32_t *spv = nullptr;
    if (kept.empty()) {
        spv = ps2_shaderc_compile(module->wgsl.c_str(), keys.data(), values.data(), keys.size(), entry.c_str(), stage, g.robust, &words, error,
                                  sizeof error);
        if (!spv) {
            std::fprintf(stderr, "[vk] shader %s: %s\n", entry.c_str(), error);
            return VK_NULL_HANDLE;
        }
        if (!file.empty()) {  // (written whole under another name, then renamed: a reader never sees half a file)
            const std::string tmp = file + ".tmp" + std::to_string(::getpid());
            if (std::FILE *f = std::fopen(tmp.c_str(), "wb")) {
                const bool ok = std::fwrite(spv, 4, words, f) == words;
                std::fclose(f);
                if (ok) ps2::os::replace_file(tmp, file);
                else std::remove(tmp.c_str());
            }
        }
    }
    VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = words * 4;
    ci.pCode = spv ? spv : kept.data();
    VkShaderModule m = VK_NULL_HANDLE;
    check(vkCreateShaderModule(g.dev, &ci, nullptr, &m), "vkCreateShaderModule");
    if (spv) ps2_shaderc_free(spv);
    g_shaders[key] = m;
    return m;
}

void save_pipeline_cache() {
    if (!g.cache || g.cache_path.empty()) return;
    const auto t0 = std::chrono::steady_clock::now();
    struct Count {  // H71: the stutter log's count (whatever way this returns)
        std::chrono::steady_clock::time_point t0;
        std::size_t *size;
        ~Count() {
            g_stutter_counts.saves.fetch_add(1, std::memory_order_relaxed), g_stutter_counts.save_ns.fetch_add(ns_since(t0), std::memory_order_relaxed);
            g_stutter_counts.save_bytes.store(*size, std::memory_order_relaxed);
            // PS2_VK_CACHE_SAVE_LOG=1 (H131: the rare ~105 ms wait inside a submit): each save, when and how long
            static const bool log = [] { const char *e = std::getenv("PS2_VK_CACHE_SAVE_LOG"); return e && *e == '1'; }();
            if (log)
                std::fprintf(stderr, "[vk-cache] frame %llu: the pipeline cache saved, %.1f MB in %.1f ms\n", static_cast<unsigned long long>(ps2::frame_count()),
                             static_cast<double>(*size) / 1048576.0, static_cast<double>(ns_since(t0)) / 1e6);
        }
    };
    std::size_t size = 0;
    const Count count{t0, &size};
    if (vkGetPipelineCacheData(g.dev, g.cache, &size, nullptr) != VK_SUCCESS || !size) return;
    std::vector<char> data(size);
    if (vkGetPipelineCacheData(g.dev, g.cache, &size, data.data()) != VK_SUCCESS) return;
    // (each writer its own file: the background save and the one at exit may overlap; the rename is atomic)
    const std::string tmp = g.cache_path + ".tmp" + std::to_string(std::hash<std::thread::id>{}(std::this_thread::get_id()) & 0xFFFFFF);
    if (std::FILE *f = std::fopen(tmp.c_str(), "wb")) {
        std::fwrite(data.data(), 1, size, f);
        std::fclose(f);
        ps2::os::replace_file(tmp, g.cache_path);
    }
}

// New pipelines mark the cache; it is written once none have come for 2 s (from the poll, on the thread that polls:
// a few hundred KB into the page cache), so a run that ends any way keeps what it compiled.
std::atomic<bool> g_cache_dirty{false};
std::atomic<std::int64_t> g_cache_touched{0};

std::int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void pipeline_made() {
    g_cache_touched.store(now_ms());
    g_cache_dirty.store(true);
}

void maybe_save_pipeline_cache() {
    if (!g_cache_dirty.load(std::memory_order_relaxed) || now_ms() - g_cache_touched.load() < 2000) return;
    // (a thread of its own: the cache's serialisation and the file - a few MB - stalled the polling thread, the render thread,
    // ~7 ms in a race; the cache is internally synchronised, so pipelines can be made meanwhile)
    static const bool background = [] { const char *e = std::getenv("PS2_VK_CACHE_SAVE_BG"); return !(e && *e == '0'); }();
    if (!background) {
        if (g_cache_dirty.exchange(false)) save_pipeline_cache();
        return;
    }
    static std::atomic<bool> saving{false};
    if (saving.exchange(true)) return;
    if (!g_cache_dirty.exchange(false)) {
        saving.store(false);
        return;
    }
    std::thread([] {
        save_pipeline_cache();
        saving.store(false);
    }).detach();
}

void load_pipeline_cache() {
    const std::filesystem::path dir = ps2::os::cache_dir();
    std::vector<char> data;
    if (!dir.empty()) {
        g.cache_path = (dir / "vulkan_pipelines.bin").string();
        if (std::FILE *f = g.cache_path.empty() ? nullptr : std::fopen(g.cache_path.c_str(), "rb")) {
            char buf[65536];
            for (std::size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) data.insert(data.end(), buf, buf + n);
            std::fclose(f);
        }
    }
    VkPipelineCacheCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    ci.initialDataSize = data.size();
    ci.pInitialData = data.empty() ? nullptr : data.data();
    if (vkCreatePipelineCache(g.dev, &ci, nullptr, &g.cache) != VK_SUCCESS) {
        ci.initialDataSize = 0, ci.pInitialData = nullptr;
        vkCreatePipelineCache(g.dev, &ci, nullptr, &g.cache);
    }
    std::atexit(save_pipeline_cache);
}

VKAPI_ATTR VkBool32 VKAPI_CALL on_validation(VkDebugUtilsMessageSeverityFlagBitsEXT severity, VkDebugUtilsMessageTypeFlagsEXT,
                                             const VkDebugUtilsMessengerCallbackDataEXT *data, void *) {
    static std::atomic<int> count{0};
    if (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT && count.fetch_add(1) < 200)
        std::fprintf(stderr, "[vk validation] %s\n", data->pMessage);
    return VK_FALSE;
}

bool has_extension(const std::vector<VkExtensionProperties> &list, const char *name) {
    for (const VkExtensionProperties &e : list)
        if (std::strcmp(e.extensionName, name) == 0) return true;
    return false;
}

// (the problem report, Diagnostics on: the lead 2026-12-26, issue 2's patchy car reflections on a GeForce GT 1030 that no card here
// shows) the graphics card in detail, as [vk-info] lines in the log: the driver and its version, every card the system lists, the
// memory heaps, the ray tracing parts, a few limits and the whole extension list
void graphics_card_lines(const std::vector<VkExtensionProperties> &available) {
    VkPhysicalDeviceDriverProperties driver{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    p2.pNext = &driver;
    vkGetPhysicalDeviceProperties2(g.phys, &p2);
    const VkPhysicalDeviceProperties &p = g.props;
    const std::uint32_t v = p.driverVersion;
    static const char *const kTypes[] = {"other", "integrated", "discrete", "virtual", "cpu"};
    std::fprintf(stderr, "[vk-info] card: %s (vendor 0x%04X, device 0x%04X, %s), Vulkan %u.%u.%u\n", p.deviceName, p.vendorID, p.deviceID,
                 p.deviceType <= 4 ? kTypes[p.deviceType] : "?", VK_API_VERSION_MAJOR(p.apiVersion), VK_API_VERSION_MINOR(p.apiVersion),
                 VK_API_VERSION_PATCH(p.apiVersion));
    // the driver's number (never four numbers with dots: the report's cleaning takes those for a network address): NVIDIA packs it in 10, 8, 8 and 6 bits, Intel on Windows 18.14, the rest as a Vulkan version
    char version[64];
    if (p.vendorID == 0x10DE) std::snprintf(version, sizeof version, "%u.%02u.%02u, build %u", v >> 22, (v >> 14) & 0xFF, (v >> 6) & 0xFF, v & 0x3F);
#ifdef _WIN32
    else if (p.vendorID == 0x8086) std::snprintf(version, sizeof version, "%u.%u", v >> 14, v & 0x3FFF);
#endif
    else std::snprintf(version, sizeof version, "%u.%u.%u", VK_API_VERSION_MAJOR(v), VK_API_VERSION_MINOR(v), VK_API_VERSION_PATCH(v));
    std::fprintf(stderr, "[vk-info] driver: %s, %s (version %s, 0x%08X; conformance %u.%u.%u, %u)\n", driver.driverName, driver.driverInfo,
                 version, v, driver.conformanceVersion.major, driver.conformanceVersion.minor, driver.conformanceVersion.subminor,
                 driver.conformanceVersion.patch);
    std::uint32_t count = 0;
    vkEnumeratePhysicalDevices(g.instance, &count, nullptr);
    std::vector<VkPhysicalDevice> devices(count);
    vkEnumeratePhysicalDevices(g.instance, &count, devices.data());
    for (VkPhysicalDevice d : devices) {
        VkPhysicalDeviceProperties o;
        vkGetPhysicalDeviceProperties(d, &o);
        std::fprintf(stderr, "[vk-info] listed: %s (%s, Vulkan %u.%u)%s\n", o.deviceName, o.deviceType <= 4 ? kTypes[o.deviceType] : "?",
                     VK_API_VERSION_MAJOR(o.apiVersion), VK_API_VERSION_MINOR(o.apiVersion), d == g.phys ? ": used" : "");
    }
    for (std::uint32_t i = 0; i < g.mem.memoryHeapCount; ++i)
        std::fprintf(stderr, "[vk-info] memory heap %u: %.0f MB%s\n", i, g.mem.memoryHeaps[i].size / 1048576.0,
                     g.mem.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT ? " (on the card)" : "");
    std::string types;
    for (std::uint32_t i = 0; i < g.mem.memoryTypeCount; ++i) {
        const VkMemoryPropertyFlags f = g.mem.memoryTypes[i].propertyFlags;
        char one[48];
        std::snprintf(one, sizeof one, " %u:h%u%s%s%s%s", i, g.mem.memoryTypes[i].heapIndex, f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT ? "D" : "",
                      f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT ? "V" : "", f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT ? "C" : "",
                      f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT ? "$" : "");
        types += one;
    }
    std::fprintf(stderr, "[vk-info] memory types (D card, V visible, C coherent, $ cached):%s\n", types.c_str());
    std::fprintf(stderr, "[vk-info] ray tracing: %s (%s); robustness2 %s, unified layouts %s, memory budget %s\n",
                 g.rt_possible ? "possible" : "not possible", g.rt ? "on" : "off", g.robust & 1 ? "on" : "off", g.unified_layouts ? "on" : "off",
                 g.memory_budget ? "yes" : "no");
    const VkPhysicalDeviceLimits &l = p.limits;
    std::fprintf(stderr, "[vk-info] limits: image 2D %u, storage buffer %u MB, uniform buffer %u KB, samplers %u, bound sets %u, "
                 "push constants %u, anisotropy %.0f, timestamp period %.2f ns\n", l.maxImageDimension2D, l.maxStorageBufferRange >> 20,
                 l.maxUniformBufferRange >> 10, l.maxPerStageDescriptorSamplers, l.maxBoundDescriptorSets, l.maxPushConstantsSize,
                 l.maxSamplerAnisotropy, l.timestampPeriod);
    std::string names;
    for (const VkExtensionProperties &e : available) names += std::string(" ") + e.extensionName;
    std::fprintf(stderr, "[vk-info] extensions (%zu):%s\n", available.size(), names.c_str());
}

}  // namespace

WGPUSurfaceImpl::~WGPUSurfaceImpl() {
    if (g.dev) vkDeviceWaitIdle(g.dev);
    for (VkSemaphore s : present_ready) vkDestroySemaphore(g.dev, s, nullptr);
    for (Acquire &a : acquires) vkDestroySemaphore(g.dev, a.semaphore, nullptr);
    if (swapchain) vkDestroySwapchainKHR(g.dev, swapchain, nullptr);
    if (surface) vkDestroySurfaceKHR(g.instance, surface, nullptr);
}

// =====================================================================================================================
// the API

extern "C" {

// --- instance, adapter, device ---------------------------------------------------------------------------------------

WGPUInstance wgpuCreateInstance(WGPUInstanceDescriptor const *) {
    if (g.instance) return add_ref(&g_instance_obj), &g_instance_obj;
    std::uint32_t count = 0;
    vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr);
    std::vector<VkExtensionProperties> available(count);
    vkEnumerateInstanceExtensionProperties(nullptr, &count, available.data());
    std::vector<const char *> extensions;
    for (const char *e : {VK_KHR_SURFACE_EXTENSION_NAME, PS2_VK_SURFACE_EXTENSIONS,
                          VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME, VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME,
                          VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME})  // (PS2_HDR: the HDR10 colour space)
        if (has_extension(available, e)) extensions.push_back(e);
    const char *validate = std::getenv("PS2_VK_VALIDATE");
    const bool validation = validate && *validate && std::strcmp(validate, "0") != 0;
    const char *layers[] = {"VK_LAYER_KHRONOS_validation"};
    if (validation) extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "ps2-native-recomp";
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ci.pApplicationInfo = &app;
    ci.enabledExtensionCount = static_cast<std::uint32_t>(extensions.size());
    ci.ppEnabledExtensionNames = extensions.data();
    if (validation) ci.enabledLayerCount = 1, ci.ppEnabledLayerNames = layers;
#ifdef __APPLE__  // (through a Vulkan loader MoltenVK is listed only when asked for; linked directly the extension is absent)
    if (has_extension(available, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
        extensions.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME), ci.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
        ci.enabledExtensionCount = static_cast<std::uint32_t>(extensions.size()), ci.ppEnabledExtensionNames = extensions.data();
    }
#endif
    if (vkCreateInstance(&ci, nullptr, &g.instance) != VK_SUCCESS) {
        std::fprintf(stderr, "[vk] no Vulkan instance\n");
        return nullptr;
    }
#ifdef PS2_PLATFORM_PS5
    volkLoadInstance(g.instance);  // (no loader on the console: volk fills the instance's commands from the driver linked in)
#endif
    if (validation) {
        VkDebugUtilsMessengerCreateInfoEXT mi{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
        mi.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
        mi.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                         VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
        mi.pfnUserCallback = on_validation;
        if (auto create = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(vkGetInstanceProcAddr(g.instance, "vkCreateDebugUtilsMessengerEXT")))
            create(g.instance, &mi, nullptr, &g.messenger);
        std::fprintf(stderr, "[vk] validation layer on (PS2_VK_VALIDATE)\n");
    }
    return &g_instance_obj;
}

void wgpuInstanceRelease(WGPUInstance) {}
void wgpuInstanceProcessEvents(WGPUInstance) {
    if (g.dev) process_completed();
}

WGPUFuture wgpuInstanceRequestAdapter(WGPUInstance, WGPURequestAdapterOptions const *options, WGPURequestAdapterCallbackInfo info) {
    std::uint32_t count = 0;
    vkEnumeratePhysicalDevices(g.instance, &count, nullptr);
    std::vector<VkPhysicalDevice> devices(count);
    vkEnumeratePhysicalDevices(g.instance, &count, devices.data());
    // a real graphics chip: discrete first (integrated when low power is asked for), then the other, then anything
    const bool low_power = options && options->powerPreference == WGPUPowerPreference_LowPower;
    int best = -1, best_rank = 1 << 30;
    for (std::uint32_t i = 0; i < count; ++i) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(devices[i], &p);
        if (p.apiVersion < VK_API_VERSION_1_3) continue;
        int rank = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? (low_power ? 1 : 0)
                   : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? (low_power ? 0 : 1)
                   : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU ? 3
                                                                   : 2;
        if (rank < best_rank) best = static_cast<int>(i), best_rank = rank;
    }
    if (best < 0) {
        if (info.callback) info.callback(WGPURequestAdapterStatus_Unavailable, nullptr, WGPUStringView{"no Vulkan 1.3 device", WGPU_STRLEN}, info.userdata1, info.userdata2);
        return WGPUFuture{0};
    }
    g.phys = devices[static_cast<std::size_t>(best)];
    vkGetPhysicalDeviceProperties(g.phys, &g.props);
    vkGetPhysicalDeviceMemoryProperties(g.phys, &g.mem);
    if (info.callback) info.callback(WGPURequestAdapterStatus_Success, &g_adapter_obj, WGPUStringView{nullptr, 0}, info.userdata1, info.userdata2);
    return WGPUFuture{1};
}

WGPUStatus wgpuAdapterGetInfo(WGPUAdapter, WGPUAdapterInfo *info) {
    VkPhysicalDeviceDriverProperties driver{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    p2.pNext = &driver;
    vkGetPhysicalDeviceProperties2(g.phys, &p2);
    const auto dup = [](const std::string &s) {
        char *c = static_cast<char *>(std::malloc(s.size() + 1));
        std::memcpy(c, s.c_str(), s.size() + 1);
        return WGPUStringView{c, s.size()};
    };
    info->vendor = dup(std::to_string(g.props.vendorID));
    info->architecture = dup("");
    info->device = dup(g.props.deviceName);
    info->description = dup(std::string(driver.driverName) + " " + driver.driverInfo + ", ps2 Vulkan backend");
    info->backendType = WGPUBackendType_Vulkan;
    info->adapterType = g.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU     ? WGPUAdapterType_DiscreteGPU
                        : g.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? WGPUAdapterType_IntegratedGPU
                        : g.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU            ? WGPUAdapterType_CPU
                                                                                       : WGPUAdapterType_Unknown;
    info->vendorID = g.props.vendorID;
    info->deviceID = g.props.deviceID;
    return WGPUStatus_Success;
}

void wgpuAdapterInfoFreeMembers(WGPUAdapterInfo info) {
    std::free(const_cast<char *>(info.vendor.data));
    std::free(const_cast<char *>(info.architecture.data));
    std::free(const_cast<char *>(info.device.data));
    std::free(const_cast<char *>(info.description.data));
}

WGPUStatus wgpuAdapterGetLimits(WGPUAdapter, WGPULimits *limits) {
    const VkPhysicalDeviceLimits &l = g.props.limits;
    limits->maxTextureDimension1D = l.maxImageDimension1D;
    limits->maxTextureDimension2D = l.maxImageDimension2D;
    limits->maxTextureDimension3D = l.maxImageDimension3D;
    limits->maxTextureArrayLayers = l.maxImageArrayLayers;
    limits->maxBindGroups = std::min(l.maxBoundDescriptorSets, 8u);
    limits->maxBindingsPerBindGroup = 1000;
    limits->maxUniformBufferBindingSize = l.maxUniformBufferRange;
    limits->maxStorageBufferBindingSize = l.maxStorageBufferRange;
    limits->minUniformBufferOffsetAlignment = static_cast<std::uint32_t>(l.minUniformBufferOffsetAlignment);
    limits->minStorageBufferOffsetAlignment = static_cast<std::uint32_t>(l.minStorageBufferOffsetAlignment);
    limits->maxVertexBuffers = l.maxVertexInputBindings;
    limits->maxBufferSize = 1ull << 32;
    limits->maxVertexAttributes = l.maxVertexInputAttributes;
    limits->maxColorAttachments = l.maxColorAttachments;
    limits->maxComputeWorkgroupStorageSize = l.maxComputeSharedMemorySize;
    limits->maxComputeInvocationsPerWorkgroup = l.maxComputeWorkGroupInvocations;
    limits->maxComputeWorkgroupsPerDimension = l.maxComputeWorkGroupCount[0];
    return WGPUStatus_Success;
}

WGPUBool wgpuAdapterHasFeature(WGPUAdapter, WGPUFeatureName) { return 0; }
void wgpuAdapterRelease(WGPUAdapter) {}

WGPUFuture wgpuAdapterRequestDevice(WGPUAdapter, WGPUDeviceDescriptor const *descriptor, WGPURequestDeviceCallbackInfo info) {
    const auto fail = [&](const char *why) {
        if (info.callback) info.callback(WGPURequestDeviceStatus_Error, nullptr, WGPUStringView{why, WGPU_STRLEN}, info.userdata1, info.userdata2);
        return WGPUFuture{0};
    };
    if (g.dev) {
        if (info.callback) info.callback(WGPURequestDeviceStatus_Success, &g_device_obj, WGPUStringView{nullptr, 0}, info.userdata1, info.userdata2);
        return WGPUFuture{1};
    }
    std::uint32_t count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(g.phys, &count, nullptr);
    std::vector<VkQueueFamilyProperties> families(count);
    vkGetPhysicalDeviceQueueFamilyProperties(g.phys, &count, families.data());
    bool found = false;
    for (std::uint32_t i = 0; i < count && !found; ++i)
        if ((families[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) == (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT))
            g.family = i, found = true;
    if (!found) return fail("no graphics + compute queue");
    vkEnumerateDeviceExtensionProperties(g.phys, nullptr, &count, nullptr);
    std::vector<VkExtensionProperties> available(count);
    vkEnumerateDeviceExtensionProperties(g.phys, nullptr, &count, available.data());
    std::vector<const char *> extensions = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
#ifdef __APPLE__
    const bool has_metal_objects = has_extension(available, VK_EXT_METAL_OBJECTS_EXTENSION_NAME);
    if (has_metal_objects) extensions.push_back(VK_EXT_METAL_OBJECTS_EXTENSION_NAME);
#endif
    if (has_extension(available, "VK_KHR_portability_subset")) extensions.push_back("VK_KHR_portability_subset");  // (MoltenVK: to be enabled where listed)
    if (has_extension(available, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME)) extensions.push_back(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME), g.memory_budget = true;
    // features: everything the device has (the shaders were checked against it), with the ones WebGPU's robustness
    // relies on; robustness2 lets bounds checks go to the driver as wgpu does
    VkPhysicalDeviceUnifiedImageLayoutsFeaturesKHR unified{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_UNIFIED_IMAGE_LAYOUTS_FEATURES_KHR};
    VkPhysicalDeviceRobustness2FeaturesEXT robust2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT};
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceVulkan11Features f11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    f2.pNext = &f11, f11.pNext = &f12, f12.pNext = &f13;
    void **tail = &f13.pNext;
    const bool has_robust2 = has_extension(available, VK_EXT_ROBUSTNESS_2_EXTENSION_NAME);
    if (has_robust2) extensions.push_back(VK_EXT_ROBUSTNESS_2_EXTENSION_NAME), *tail = &robust2, tail = &robust2.pNext;
    VkPhysicalDevicePresentId2FeaturesKHR present_id2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_2_FEATURES_KHR};
    VkPhysicalDevicePresentWait2FeaturesKHR present_wait2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_2_FEATURES_KHR};
    const bool has_timing = has_extension(available, VK_KHR_PRESENT_ID_2_EXTENSION_NAME) && has_extension(available, VK_KHR_PRESENT_WAIT_2_EXTENSION_NAME);
    if (has_timing) {
        extensions.push_back(VK_KHR_PRESENT_ID_2_EXTENSION_NAME), extensions.push_back(VK_KHR_PRESENT_WAIT_2_EXTENSION_NAME);
        *tail = &present_id2, tail = &present_id2.pNext;
        *tail = &present_wait2, tail = &present_wait2.pNext;
    }
    VkPhysicalDevicePresentTimingFeaturesEXT stage_timing{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_TIMING_FEATURES_EXT};
    const char *repeat_log = std::getenv("PS2_REPEAT_LOG");
    const bool want_stages = repeat_log && *repeat_log == '2' && has_timing && has_extension(available, VK_EXT_PRESENT_TIMING_EXTENSION_NAME);
    if (want_stages) {
        extensions.push_back(VK_EXT_PRESENT_TIMING_EXTENSION_NAME), *tail = &stage_timing, tail = &stage_timing.pNext;
        if (has_extension(available, VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME)) extensions.push_back(VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
    }
    // (RAY_TRACING_PLAN.md R0) NFS_RT=1: acceleration structures and ray queries, when the device has them (else off, said once)
    VkPhysicalDeviceAccelerationStructureFeaturesKHR as_features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
    VkPhysicalDeviceRayQueryFeaturesKHR rq_features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
    const char *rt_env = std::getenv("NFS_RT");
    // (ALPHA_PORTS_PLAN.md A1) what the device can do, asked whether or not it is wanted: the Graphics menu offers ray tracing by it.
    // Never on macOS (the lead, 2026-12-19). PS2_VK_NO_RT=1: as on a card without it, for tests
#ifndef __APPLE__
    if (const char *none = std::getenv("PS2_VK_NO_RT"); !(none && *none == '1') && has_extension(available, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) &&
        has_extension(available, VK_KHR_RAY_QUERY_EXTENSION_NAME) && has_extension(available, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME)) {
        VkPhysicalDeviceAccelerationStructureFeaturesKHR as{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
        VkPhysicalDeviceRayQueryFeaturesKHR rq{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
        VkPhysicalDeviceFeatures2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        q.pNext = &as, as.pNext = &rq;
        vkGetPhysicalDeviceFeatures2(g.phys, &q);
        g.rt_possible = as.accelerationStructure && rq.rayQuery;
    }
#endif
    const bool want_rt = rt_env && *rt_env && *rt_env != '0' && g.rt_possible;
    if (want_rt) {
        extensions.push_back(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME), extensions.push_back(VK_KHR_RAY_QUERY_EXTENSION_NAME);
        extensions.push_back(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
        *tail = &as_features, tail = &as_features.pNext;
        *tail = &rq_features, tail = &rq_features.pNext;
    }
    g.unified_layouts = has_extension(available, VK_KHR_UNIFIED_IMAGE_LAYOUTS_EXTENSION_NAME);
    if (g.unified_layouts) extensions.push_back(VK_KHR_UNIFIED_IMAGE_LAYOUTS_EXTENSION_NAME), *tail = &unified, tail = &unified.pNext;
    vkGetPhysicalDeviceFeatures2(g.phys, &f2);
    if (!f13.synchronization2 || !f13.dynamicRendering || !f12.timelineSemaphore) return fail("Vulkan 1.3 synchronization2 / dynamic rendering / timeline semaphores missing");
    g.unified_layouts = g.unified_layouts && unified.unifiedImageLayouts;
    g.present_timing = has_timing && present_id2.presentId2 && present_wait2.presentWait2;
    g.stage_timing = want_stages && stage_timing.presentTiming;
    unified.unifiedImageLayoutsVideo = VK_FALSE;
    g.rt = want_rt && as_features.accelerationStructure && rq_features.rayQuery && f12.bufferDeviceAddress && f12.runtimeDescriptorArray;
    if (want_rt) {  // only what ray queries need (no capture / replay, host commands or indirect builds)
        as_features.accelerationStructureCaptureReplay = VK_FALSE, as_features.accelerationStructureHostCommands = VK_FALSE;
        as_features.accelerationStructureIndirectBuild = VK_FALSE;
        f12.bufferDeviceAddressCaptureReplay = VK_FALSE, f12.bufferDeviceAddressMultiDevice = VK_FALSE;
    }
    g.robust = (has_robust2 && robust2.robustBufferAccess2 ? 1u : 0u) | (f13.robustImageAccess ? 2u : 0u);
    float priority = 1.0f;
    VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qi.queueFamilyIndex = g.family, qi.queueCount = 1, qi.pQueuePriorities = &priority;
    VkDeviceCreateInfo ci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    ci.pNext = &f2;
    ci.queueCreateInfoCount = 1, ci.pQueueCreateInfos = &qi;
    ci.enabledExtensionCount = static_cast<std::uint32_t>(extensions.size());
    ci.ppEnabledExtensionNames = extensions.data();
    if (vkCreateDevice(g.phys, &ci, nullptr, &g.dev) != VK_SUCCESS) return fail("vkCreateDevice failed");
#ifdef PS2_PLATFORM_PS5
    volkLoadDevice(g.dev);  // (the commands are volk's pointers: the device's own from here on)
#endif
    vkGetDeviceQueue(g.dev, g.family, 0, &g.queue);
    if (g.rt) {
        g.create_as = reinterpret_cast<PFN_vkCreateAccelerationStructureKHR>(vkGetDeviceProcAddr(g.dev, "vkCreateAccelerationStructureKHR"));
        g.destroy_as = reinterpret_cast<PFN_vkDestroyAccelerationStructureKHR>(vkGetDeviceProcAddr(g.dev, "vkDestroyAccelerationStructureKHR"));
        g.as_sizes = reinterpret_cast<PFN_vkGetAccelerationStructureBuildSizesKHR>(vkGetDeviceProcAddr(g.dev, "vkGetAccelerationStructureBuildSizesKHR"));
        g.build_as = reinterpret_cast<PFN_vkCmdBuildAccelerationStructuresKHR>(vkGetDeviceProcAddr(g.dev, "vkCmdBuildAccelerationStructuresKHR"));
        g.as_address = reinterpret_cast<PFN_vkGetAccelerationStructureDeviceAddressKHR>(vkGetDeviceProcAddr(g.dev, "vkGetAccelerationStructureDeviceAddressKHR"));
        g.rt = g.create_as && g.destroy_as && g.as_sizes && g.build_as && g.as_address;
        VkPhysicalDeviceAccelerationStructurePropertiesKHR ap{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        p2.pNext = &ap;
        vkGetPhysicalDeviceProperties2(g.phys, &p2);
        g.rt_scratch_align = std::max<std::uint32_t>(ap.minAccelerationStructureScratchOffsetAlignment, 1);
    }
    if (rt_env && *rt_env && *rt_env != '0')
        std::fprintf(stderr, "[rt] ray tracing (NFS_RT): %s\n", g.rt ? "acceleration structures and ray queries on" : "not available on this device: off");
#ifdef __APPLE__
    if (has_metal_objects) g.export_metal = reinterpret_cast<PFN_vkExportMetalObjectsEXT>(vkGetDeviceProcAddr(g.dev, "vkExportMetalObjectsEXT"));
#endif
    if (g.present_timing) g.wait_for_present = reinterpret_cast<PFN_vkWaitForPresent2KHR>(vkGetDeviceProcAddr(g.dev, "vkWaitForPresent2KHR"));
    g.present_timing = g.present_timing && g.wait_for_present;
    if (g.stage_timing) {
        g.set_timing_queue_size = reinterpret_cast<PFN_vkSetSwapchainPresentTimingQueueSizeEXT>(vkGetDeviceProcAddr(g.dev, "vkSetSwapchainPresentTimingQueueSizeEXT"));
        g.get_past_timing = reinterpret_cast<PFN_vkGetPastPresentationTimingEXT>(vkGetDeviceProcAddr(g.dev, "vkGetPastPresentationTimingEXT"));
        g.get_time_domains = reinterpret_cast<PFN_vkGetSwapchainTimeDomainPropertiesEXT>(vkGetDeviceProcAddr(g.dev, "vkGetSwapchainTimeDomainPropertiesEXT"));
    }
    g.stage_timing = g.stage_timing && g.present_timing && g.set_timing_queue_size && g.get_past_timing && g.get_time_domains;
    if (want_stages && !g.stage_timing) std::fprintf(stderr, "[repeat] VK_EXT_present_timing not usable: the repeat log has our own times only\n");
    const char *spike = std::getenv("PS2_GPU_SPIKE");  // (H25b: needs the timestamps too)
    if (const char *timing = std::getenv("PS2_GPU_TIMING"), *pictures = std::getenv("PS2_GPU_PICTURE_LOG");
        (timing && *timing && std::strcmp(timing, "0") != 0) || (spike && *spike) || (pictures && *pictures) ||
        [] {  // (the flight recorder's GPU channel: on with either recorder - the PC's PS2_FLIGHT, on unless =0, and the
              // console's PS5_FLIGHT, on unless =0; boot 6's verdicts said "GPU 0.0" because only PS2_FLIGHT was asked)
#ifdef PS2_PLATFORM_PS5
            const char *f = std::getenv("PS5_FLIGHT");
#else
            const char *f = std::getenv("PS2_FLIGHT");
#endif
#ifdef __APPLE__  // Apple's chips take a timestamp only between two encoders: MoltenVK ends the encoder for each, and the ~113 texture uploads of
                  // a race picture cost 4.7 ms (0.28 on Linux; the lead's M1 Pro, 2026-12-19). Off in normal play, the passes alone with the recorder
            gpu_timing::dispatches = false;
            return f && *f && *f != '0';
#else
            return !(f && *f == '0');
#endif
        }()) {
        if (families[g.family].timestampValidBits) gpu_timing::enable(families[g.family].timestampValidBits);
        else std::fprintf(stderr, "[vk] PS2_GPU_TIMING: the queue has no timestamps\n");
        gpu_timing::track_pictures = true;
    } else if (const char *rt = std::getenv("NFS_RT"), *gov = std::getenv("NFS_RT_GOVERNOR");
               rt && *rt && *rt != '0' && gov && *gov == '1' && families[g.family].timestampValidBits) {
        // (RAY_TRACING_PLAN.md 14) the ray tracing governor reads each picture's GPU time: the timestamps on, quietly
        gpu_timing::enable(families[g.family].timestampValidBits);
        gpu_timing::track_pictures = true, gpu_timing::quiet = true;
    }
    VkSemaphoreTypeCreateInfo ti{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    ti.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    si.pNext = &ti;
    vkCreateSemaphore(g.dev, &si, nullptr, &g.timeline);
    if (descriptor) g.errors = descriptor->uncapturedErrorCallbackInfo;
    load_pipeline_cache();
    std::fprintf(stderr, "[vk] %s, Vulkan %u.%u.%u: own backend (unified image layouts %s, robustness2 %s)\n", g.props.deviceName,
                 VK_API_VERSION_MAJOR(g.props.apiVersion), VK_API_VERSION_MINOR(g.props.apiVersion), VK_API_VERSION_PATCH(g.props.apiVersion),
                 g.unified_layouts ? "on" : "off", g.robust & 1 ? "on" : "off");
    if (const char *d = std::getenv("NFS_DIAGNOSTICS"); d && *d == '1') graphics_card_lines(available);
    if (info.callback) info.callback(WGPURequestDeviceStatus_Success, &g_device_obj, WGPUStringView{nullptr, 0}, info.userdata1, info.userdata2);
    return WGPUFuture{1};
}

void wgpuDeviceRelease(WGPUDevice) {}
WGPUQueue wgpuDeviceGetQueue(WGPUDevice) { return &g_queue_obj; }

WGPUBool wgpuDevicePoll(WGPUDevice, WGPUBool wait, WGPUSubmissionIndex const *) {
    if (wait) wait_serial(g.submitted.load(), "device poll (everything submitted: read-backs, idle waits)");
    process_completed();
    std::lock_guard<std::mutex> lock(q.m);
    return q.in_flight.empty();
}

// The flight recorder's alloc channel (ps2/flight.hpp): a texture / buffer the driver took over half a millisecond to make
// (the jump camera's 4K surfaces made mid-race took 12 - 225 ms in amdgpu_bo_alloc, 2026-12-14)
struct FlightAlloc {
    const char *what;
    double mb;
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    ~FlightAlloc() {
        if (!ps2::flight::on()) return;
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        if (ms > 0.5) ps2::flight::note(ps2::flight::kAlloc, ms, mb, what);
    }
};

// --- buffers ---------------------------------------------------------------------------------------------------------

WGPUBuffer wgpuDeviceCreateBuffer(WGPUDevice, WGPUBufferDescriptor const *d) {
    const FlightAlloc flight_alloc{"buffer", static_cast<double>(d->size) / 1048576.0};
    auto *b = new WGPUBufferImpl;
    b->size = d->size;
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = std::max<std::uint64_t>((d->size + 3) & ~3ull, 4);
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (d->usage & WGPUBufferUsage_Vertex) bi.usage |= VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
    if (d->usage & WGPUBufferUsage_Index) bi.usage |= VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
    if (d->usage & WGPUBufferUsage_Uniform) bi.usage |= VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
    if (d->usage & WGPUBufferUsage_Storage) bi.usage |= VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    if (d->usage & WGPUBufferUsage_Indirect) bi.usage |= VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
    // (RAY_TRACING_PLAN.md R0) with ray tracing, meshes are acceleration structure build inputs as they are
    const bool address = g.rt && (d->usage & (WGPUBufferUsage_Vertex | WGPUBufferUsage_Index));
    if (address)  // (and read by ray shaders through the bindless set: storage)
        bi.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    check(vkCreateBuffer(g.dev, &bi, nullptr, &b->buffer), "vkCreateBuffer");
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(g.dev, b->buffer, &req);
    const bool map_read = d->usage & WGPUBufferUsage_MapRead, map_write = d->usage & WGPUBufferUsage_MapWrite;
    if (map_read)
        b->memory = allocate(req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, true);
    else if (map_write || d->mappedAtCreation)
        b->memory = allocate(req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                             VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, true);
    else
        b->memory = allocate(req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, false, address);
    b->held.set(live::kBuffers, req.size);
    if (live::targets_on()) {  // (H170, GPU_SUPPORT_PLAN.md phase 0: the buffers by name and size class - what the 293 MB at the main menu are)
        char what[160];
        const std::string_view name = d->label.data && d->label.length ? std::string_view(d->label.data, d->label.length == WGPU_STRLEN ? std::strlen(d->label.data) : d->label.length) : std::string_view("(no name)");
        const double mb = static_cast<double>(req.size) / 1048576.0;
        std::snprintf(what, sizeof what, "buffer %.*s %s%s", static_cast<int>(name.size()), name.data(), mb >= 16 ? ">= 16 MB" : mb >= 1 ? "1 - 16 MB" : "< 1 MB",
                      b->memory.mapped ? ", mapped" : "");
        std::lock_guard lock(live::targets_m);
        live::targets[b] = {what, req.size};
    }
    check(vkBindBufferMemory(g.dev, b->buffer, b->memory.memory, 0), "vkBindBufferMemory");
    if (b->memory.mapped) {
        std::memset(b->memory.mapped, 0, static_cast<std::size_t>(bi.size));
    } else {  // WebGPU buffers start as zeros
        std::lock_guard<std::mutex> lock(q.m);
        writes_begin();
        writes_order(b, 0, bi.size);
        vkCmdFillBuffer(q.writes, b->buffer, 0, VK_WHOLE_SIZE, 0);
        writes_use(b);
    }
    return b;
}

void wgpuBufferRelease(WGPUBuffer b) { release(b); }
void wgpuBufferAddRef(WGPUBuffer b) { add_ref(b); }  // (H131 R5: a resident texture's objects shared by its repeats)

WGPUFuture wgpuBufferMapAsync(WGPUBuffer b, WGPUMapMode, size_t, size_t, WGPUBufferMapCallbackInfo info) {
    add_ref(b);
    {
        std::lock_guard<std::mutex> lock(q.m);
        q.maps.push_back({g.submitted.load(), b, info});
    }
    if (info.mode == WGPUCallbackMode_AllowSpontaneous) process_completed();
    return WGPUFuture{1};
}

void const *wgpuBufferGetConstMappedRange(WGPUBuffer b, size_t offset, size_t) {
    return b->memory.mapped ? static_cast<const std::uint8_t *>(b->memory.mapped) + offset : nullptr;
}

void wgpuBufferUnmap(WGPUBuffer) {}

// --- textures, views, samplers ---------------------------------------------------------------------------------------

void live::target_born(const void *p, std::uint64_t n) {
    if (!targets_on()) return;
    const auto *t = static_cast<const WGPUTextureImpl *>(p);
    char what[160];
    std::snprintf(what, sizeof what, "%s %ux%u fmt %d mips %u", t->label.empty() ? "(no name)" : t->label.c_str(), t->width, t->height, static_cast<int>(t->wgpu_format), t->mips);
    std::lock_guard lock(targets_m);
    targets[p] = {what, n};
}
WGPUTexture wgpuDeviceCreateTexture(WGPUDevice, WGPUTextureDescriptor const *d) {
    const FlightAlloc flight_alloc{"texture", static_cast<double>(d->size.width) * d->size.height * 8.0 / 1048576.0};
    auto *t = new WGPUTextureImpl;
    t->format = vk_format(d->format);
    t->wgpu_format = d->format;
    t->width = d->size.width, t->height = d->size.height;
    t->mips = std::max(d->mipLevelCount, 1u);
    if (d->label.data) t->label.assign(d->label.data, d->label.length == WGPU_STRLEN ? std::strlen(d->label.data) : d->label.length);
    const bool depth = is_depth(t->format);
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = t->format;
    ii.extent = {std::max(t->width, 1u), std::max(t->height, 1u), 1};
    ii.mipLevels = t->mips;
    ii.arrayLayers = std::max(d->size.depthOrArrayLayers, 1u);
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (d->usage & WGPUTextureUsage_TextureBinding) ii.usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
    if (d->usage & WGPUTextureUsage_StorageBinding) ii.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    if (d->usage & WGPUTextureUsage_RenderAttachment) ii.usage |= depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    check(vkCreateImage(g.dev, &ii, nullptr, &t->image), "vkCreateImage");
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(g.dev, t->image, &req);
    t->memory = allocate(req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, false).memory;
    t->held.set(d->usage & WGPUTextureUsage_RenderAttachment ? live::kTargets : live::kTextures, req.size);
    if (d->usage & WGPUTextureUsage_RenderAttachment) live::target_born(t, req.size);
    check(vkBindImageMemory(g.dev, t->image, t->memory, 0), "vkBindImageMemory");
    // into GENERAL for good, cleared to zero (WebGPU textures start as zeros)
    std::lock_guard<std::mutex> lock(q.m);
    writes_begin();
    const VkImageAspectFlags aspect = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    image_barrier(q.writes, t->image, aspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_NONE, 0,
                  VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    const VkImageSubresourceRange range{aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    if (depth) {
        const VkClearDepthStencilValue zero{0.0f, 0};
        vkCmdClearDepthStencilImage(q.writes, t->image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
    } else {
        const VkClearColorValue zero{};
        vkCmdClearColorImage(q.writes, t->image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
    }
    writes_order(t, 0, UINT64_MAX);
    writes_use(t);
    return t;
}

void wgpuTextureRelease(WGPUTexture t) { release(t); }
void wgpuTextureAddRef(WGPUTexture t) { add_ref(t); }

WGPUTextureView wgpuTextureCreateView(WGPUTexture t, WGPUTextureViewDescriptor const *d) {
    auto *v = new WGPUTextureViewImpl;
    v->texture = t;
    add_ref(t);
    const std::uint32_t base_mip = d ? d->baseMipLevel : 0;
    v->width = std::max(t->width >> base_mip, 1u), v->height = std::max(t->height >> base_mip, 1u);
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = t->image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = d && d->format != WGPUTextureFormat_Undefined ? vk_format(d->format) : t->format;
    const bool depth = is_depth(vi.format);
    vi.subresourceRange.aspectMask = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange.baseMipLevel = base_mip;
    vi.subresourceRange.levelCount = d && d->mipLevelCount != WGPU_MIP_LEVEL_COUNT_UNDEFINED ? d->mipLevelCount : VK_REMAINING_MIP_LEVELS;
    vi.subresourceRange.baseArrayLayer = d ? d->baseArrayLayer : 0;
    vi.subresourceRange.layerCount = 1;
    check(vkCreateImageView(g.dev, &vi, nullptr, &v->view), "vkCreateImageView");
    return v;
}

void wgpuTextureViewRelease(WGPUTextureView v) { release(v); }

WGPUSampler wgpuDeviceCreateSampler(WGPUDevice, WGPUSamplerDescriptor const *d) {
    auto *s = new WGPUSamplerImpl;
    const auto address = [](WGPUAddressMode m) {
        return m == WGPUAddressMode_Repeat ? VK_SAMPLER_ADDRESS_MODE_REPEAT
               : m == WGPUAddressMode_MirrorRepeat ? VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT
                                                   : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    };
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = d && d->magFilter == WGPUFilterMode_Linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.minFilter = d && d->minFilter == WGPUFilterMode_Linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.mipmapMode = d && d->mipmapFilter == WGPUMipmapFilterMode_Linear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = address(d ? d->addressModeU : WGPUAddressMode_ClampToEdge);
    si.addressModeV = address(d ? d->addressModeV : WGPUAddressMode_ClampToEdge);
    si.addressModeW = address(d ? d->addressModeW : WGPUAddressMode_ClampToEdge);
    si.minLod = d ? d->lodMinClamp : 0.0f;
    si.maxLod = d ? d->lodMaxClamp : 32.0f;
    if (d && d->maxAnisotropy > 1) si.anisotropyEnable = VK_TRUE, si.maxAnisotropy = d->maxAnisotropy;
    if (d && d->compare != WGPUCompareFunction_Undefined) si.compareEnable = VK_TRUE, si.compareOp = vk_compare(d->compare);
    check(vkCreateSampler(g.dev, &si, nullptr, &s->sampler), "vkCreateSampler");
    return s;
}

void wgpuSamplerRelease(WGPUSampler s) { release(s); }

// --- bind groups and layouts -----------------------------------------------------------------------------------------

extern "C++" {  // (inside the wgpu functions' extern "C" block: these are C++)
// --- ray tracing (RAY_TRACING_PLAN.md R0, NFS_RT=1) ------------------------------------------------------------------
// A mesh's bottom-level acceleration structure (BLAS) is made the first time a TLAS takes the mesh, from its vertex / index
// buffers as they are (one geometry per part: float3 at offset 0 of the 36-byte vertex, u16 indices, the part's base
// vertex), and lives with its vertex buffer. The top-level structure (TLAS) is one, rebuilt every tick into the same
// object (grown when the tick has more instances), its instances written into a ring of mapped buffers. Builds are recorded
// into the caller's encoder between its passes, with full barriers around them (the encoder's own rule).

struct RtStructure : Object {
    VkAccelerationStructureKHR as = VK_NULL_HANDLE;
    VkBuffer buffer = VK_NULL_HANDLE;
    Allocation memory;
    live::Held held;
    VkDeviceAddress address = 0;
    std::uint64_t bytes = 0;
    ~RtStructure() override;
};

// a WGPUBindGroupLayoutEntry / WGPUBindGroupEntry chain link naming a TLAS binding (the TLAS: ps2vk_rt_tlas_build's)
constexpr WGPUSType kPs2vkTlasBinding = static_cast<WGPUSType>(0x50320001);
struct Ps2vkTlasBinding {
    WGPUChainedStruct chain;
    void *tlas;
};

namespace rt {
std::atomic<std::uint64_t> g_blas_count{0}, g_blas_bytes{0}, g_blas_built{0};

VkDeviceAddress buffer_address(VkBuffer b) {
    VkBufferDeviceAddressInfo i{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    i.buffer = b;
    return vkGetBufferDeviceAddress(g.dev, &i);
}

// a device buffer with a device address (scratch, instances: host-visible and mapped when `mapped`)
WGPUBufferImpl *device_buffer(std::uint64_t size, VkBufferUsageFlags usage, bool mapped) {
    auto *b = new WGPUBufferImpl;
    b->size = size;
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = std::max<std::uint64_t>(size, 256);
    bi.usage = usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    check(vkCreateBuffer(g.dev, &bi, nullptr, &b->buffer), "vkCreateBuffer (ray tracing)");
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(g.dev, b->buffer, &req);
    b->memory = mapped ? allocate(req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, true, true)
                       : allocate(req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, false, true);
    b->held.set(live::kBuffers, req.size);
    check(vkBindBufferMemory(g.dev, b->buffer, b->memory.memory, 0), "vkBindBufferMemory (ray tracing)");
    return b;
}

RtStructure *make_structure(VkAccelerationStructureTypeKHR type, std::uint64_t size) {
    auto *s = new RtStructure;
    s->bytes = size;
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = size;
    bi.usage = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    check(vkCreateBuffer(g.dev, &bi, nullptr, &s->buffer), "vkCreateBuffer (acceleration structure)");
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(g.dev, s->buffer, &req);
    s->memory = allocate(req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, false, true);
    s->held.set(live::kStructures, req.size);
    check(vkBindBufferMemory(g.dev, s->buffer, s->memory.memory, 0), "vkBindBufferMemory (acceleration structure)");
    VkAccelerationStructureCreateInfoKHR ci{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
    ci.buffer = s->buffer, ci.size = size, ci.type = type;
    check(g.create_as(g.dev, &ci, nullptr, &s->as), "vkCreateAccelerationStructureKHR");
    VkAccelerationStructureDeviceAddressInfoKHR ai{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR};
    ai.accelerationStructure = s->as;
    s->address = g.as_address(g.dev, &ai);
    return s;
}

std::uint64_t align_up(std::uint64_t v, std::uint64_t a) { return (v + a - 1) / a * a; }

// BLAS builds made since the last TLAS build (recorded with it)
struct PendingBuild {
    std::vector<VkAccelerationStructureGeometryKHR> geometries;
    std::vector<VkAccelerationStructureBuildRangeInfoKHR> ranges;
    VkAccelerationStructureBuildGeometryInfoKHR info{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
    WGPUBufferImpl *scratch = nullptr, *vertices = nullptr, *indices = nullptr;  // referenced until recorded
    std::vector<WGPUBufferImpl *> refs;  // (a cell's: its meshes' buffers and the transforms, ps2vk_rt_blas_cell)
    RtStructure *cell = nullptr;         // (a cell's structure: referenced until recorded)
};
std::mutex g_m;
std::vector<PendingBuild> g_pending;

struct Tlas {  // (the instances: a buffer per build, ps2vk_rt_tlas_build)
    RtStructure *as = nullptr;
    std::uint32_t capacity = 0;
    WGPUBufferImpl *scratch = nullptr;
    // (H131 R2) the builds' instance buffers, kept: one is used again once no encoder holds it any more (the GPU is done
    // with every build that read it) - a new Vulkan buffer + its memory per build was 5.8 % of the render thread
    std::vector<WGPUBufferImpl *> instance_buffers;
} g_tlas;
}  // namespace rt

// The bindless set (set 1 of the ray shaders): binding 0 the mesh buffers (storage, as u32 words), 1 the textures
// (sampled), 2 a linear repeat sampler. Slots are handed out on first use (ps2vk_rt_buffer_slot / _texture_slot) and given
// back when the buffer / texture goes (after the GPU is done with it: its last encoder let go); slot 0 is never used.
// Written with update-after-bind (a slot's descriptor is written while older work may use the set's other slots).
namespace rt {
constexpr std::uint32_t kSlots = 8192;
struct Bindless {
    std::mutex m;
    WGPUBindGroupLayoutImpl *layout = nullptr;
    WGPUBindGroupImpl *group = nullptr;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    std::vector<std::uint32_t> free[2];  // buffers, textures
    std::uint32_t next[2] = {1, 1};
} g_bindless;

bool make_bindless() {
    Bindless &b = g_bindless;
    if (b.group) return true;
    VkDescriptorSetLayoutBinding bind[3] = {};
    const VkShaderStageFlags stages = VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_VERTEX_BIT;
    bind[0] = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kSlots, stages, nullptr};
    bind[1] = {1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, kSlots, stages, nullptr};
    bind[2] = {2, VK_DESCRIPTOR_TYPE_SAMPLER, 1, stages, nullptr};
    const VkDescriptorBindingFlags flags[3] = {
        VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT,
        VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT, 0};
    VkDescriptorSetLayoutBindingFlagsCreateInfo fi{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO};
    fi.bindingCount = 3, fi.pBindingFlags = flags;
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    li.pNext = &fi;
    li.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
    li.bindingCount = 3, li.pBindings = bind;
    b.layout = new WGPUBindGroupLayoutImpl;
    if (vkCreateDescriptorSetLayout(g.dev, &li, nullptr, &b.layout->layout) != VK_SUCCESS) {
        std::fprintf(stderr, "[rt] the bindless set's layout failed\n");
        return false;
    }
    b.layout->types[0] = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, b.layout->types[1] = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, b.layout->types[2] = VK_DESCRIPTOR_TYPE_SAMPLER;
    const VkDescriptorPoolSize sizes[3] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kSlots}, {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, kSlots}, {VK_DESCRIPTOR_TYPE_SAMPLER, 1}};
    VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pi.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
    pi.maxSets = 1, pi.poolSizeCount = 3, pi.pPoolSizes = sizes;
    check(vkCreateDescriptorPool(g.dev, &pi, nullptr, &b.pool), "vkCreateDescriptorPool (bindless)");
    auto *group = new WGPUBindGroupImpl;
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = b.pool, ai.descriptorSetCount = 1, ai.pSetLayouts = &b.layout->layout;
    if (vkAllocateDescriptorSets(g.dev, &ai, &group->set) != VK_SUCCESS) {
        std::fprintf(stderr, "[rt] the bindless set failed\n");
        return false;
    }
    group->pool = VK_NULL_HANDLE;  // (lives as long as the program: never freed back)
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    si.maxLod = 32.0f;
    check(vkCreateSampler(g.dev, &si, nullptr, &b.sampler), "vkCreateSampler (bindless)");
    VkDescriptorImageInfo ii{b.sampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = group->set, w.dstBinding = 2, w.descriptorCount = 1, w.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, w.pImageInfo = &ii;
    vkUpdateDescriptorSets(g.dev, 1, &w, 0, nullptr);
    b.group = group;
    return true;
}

std::uint32_t take_slot(bool texture) {
    Bindless &b = g_bindless;
    std::vector<std::uint32_t> &f = b.free[texture ? 1 : 0];
    if (!f.empty()) {
        const std::uint32_t s = f.back();
        f.pop_back();
        return s;
    }
    return b.next[texture ? 1 : 0] < kSlots ? b.next[texture ? 1 : 0]++ : 0;
}
}  // namespace rt

void rt_free_slot(bool texture, std::uint32_t slot) {
    if (!slot) return;
    std::lock_guard<std::mutex> lock(rt::g_bindless.m);
    rt::g_bindless.free[texture ? 1 : 0].push_back(slot);
}

RtStructure::~RtStructure() {
    if (as) g.destroy_as(g.dev, as, nullptr);
    if (buffer) vkDestroyBuffer(g.dev, buffer, nullptr);
    if (memory.memory) vkFreeMemory(g.dev, memory.memory, nullptr);
}
void release_rt(RtStructure *s) {
    if (s) rt::g_blas_count.fetch_sub(1, std::memory_order_relaxed), rt::g_blas_bytes.fetch_sub(s->bytes, std::memory_order_relaxed);
    release(s);
}
Object *rt_object(void *tlas) { return static_cast<RtStructure *>(tlas); }
VkAccelerationStructureKHR rt_handle(Object *o) { return static_cast<RtStructure *>(o)->as; }
}  // extern "C++"

WGPUBindGroupLayout wgpuDeviceCreateBindGroupLayout(WGPUDevice, WGPUBindGroupLayoutDescriptor const *d) {
    auto *l = new WGPUBindGroupLayoutImpl;
    std::vector<VkDescriptorSetLayoutBinding> bindings;
    for (std::size_t i = 0; i < d->entryCount; ++i) {
        const WGPUBindGroupLayoutEntry &e = d->entries[i];
        VkDescriptorSetLayoutBinding b{};
        b.binding = e.binding;
        b.descriptorCount = 1;
        b.stageFlags = vk_stages(e.visibility);
        if (e.buffer.type != WGPUBufferBindingType_BindingNotUsed) {
            const bool uniform = e.buffer.type == WGPUBufferBindingType_Uniform || e.buffer.type == WGPUBufferBindingType_Undefined;
            b.descriptorType = uniform ? (e.buffer.hasDynamicOffset ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER)
                                       : (e.buffer.hasDynamicOffset ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
        } else if (e.sampler.type != WGPUSamplerBindingType_BindingNotUsed) {
            b.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
        } else if (e.texture.sampleType != WGPUTextureSampleType_BindingNotUsed) {
            b.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        } else if (e.storageTexture.access != WGPUStorageTextureAccess_BindingNotUsed) {
            b.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        } else if (g.rt && e.nextInChain && e.nextInChain->sType == kPs2vkTlasBinding) {  // (RAY_TRACING_PLAN.md R0) a TLAS
            b.descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
        } else {
            continue;
        }
        l->types[e.binding] = b.descriptorType;
        bindings.push_back(b);
    }
    VkDescriptorSetLayoutCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    ci.bindingCount = static_cast<std::uint32_t>(bindings.size());
    ci.pBindings = bindings.data();
    check(vkCreateDescriptorSetLayout(g.dev, &ci, nullptr, &l->layout), "vkCreateDescriptorSetLayout");
    return l;
}

void wgpuBindGroupLayoutRelease(WGPUBindGroupLayout l) { release(l); }

WGPUBindGroup wgpuDeviceCreateBindGroup(WGPUDevice, WGPUBindGroupDescriptor const *d) {
    auto *group = new WGPUBindGroupImpl;
    WGPUBindGroupLayoutImpl *layout = d->layout;
    add_ref(layout);
    group->resources.push_back(layout);
    {
        std::lock_guard<std::mutex> lock(g_pool_mutex);
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &layout->layout;
        VkResult r = VK_ERROR_OUT_OF_POOL_MEMORY;
        for (std::size_t i = g_pools.size(); i-- > 0 && r != VK_SUCCESS;) {  // newest first
            ai.descriptorPool = g_pools[i];
            r = vkAllocateDescriptorSets(g.dev, &ai, &group->set);
        }
        if (r != VK_SUCCESS) {
            ai.descriptorPool = new_pool();
            check(vkAllocateDescriptorSets(g.dev, &ai, &group->set), "vkAllocateDescriptorSets");
        }
        group->pool = ai.descriptorPool;
    }
    std::vector<VkWriteDescriptorSet> writes(d->entryCount);
    std::vector<VkDescriptorBufferInfo> buffers(d->entryCount);
    std::vector<VkDescriptorImageInfo> images(d->entryCount);
    std::vector<VkWriteDescriptorSetAccelerationStructureKHR> structures(d->entryCount);
    std::vector<VkAccelerationStructureKHR> handles(d->entryCount);
    std::size_t n = 0;
    for (std::size_t i = 0; i < d->entryCount; ++i) {
        const WGPUBindGroupEntry &e = d->entries[i];
        auto it = layout->types.find(e.binding);
        if (it == layout->types.end()) continue;
        VkWriteDescriptorSet &w = writes[n++];
        w = VkWriteDescriptorSet{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = group->set;
        w.dstBinding = e.binding;
        w.descriptorCount = 1;
        w.descriptorType = it->second;
        if (e.buffer) {
            const std::uint64_t size = e.size == WGPU_WHOLE_SIZE ? e.buffer->size - e.offset : e.size;
            buffers[i] = {e.buffer->buffer, e.offset, size};
            w.pBufferInfo = &buffers[i];
            add_ref(e.buffer);
            group->resources.push_back(e.buffer);
        } else if (e.textureView) {
            images[i] = {VK_NULL_HANDLE, e.textureView->view, VK_IMAGE_LAYOUT_GENERAL};
            w.pImageInfo = &images[i];
            add_ref(e.textureView);
            group->resources.push_back(e.textureView);
        } else if (e.sampler) {
            images[i] = {e.sampler->sampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
            w.pImageInfo = &images[i];
            add_ref(e.sampler);
            group->resources.push_back(e.sampler);
        } else if (it->second == VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR && e.nextInChain && e.nextInChain->sType == kPs2vkTlasBinding) {
            Object *tlas = rt_object(reinterpret_cast<const Ps2vkTlasBinding *>(e.nextInChain)->tlas);
            if (!tlas) { --n; continue; }
            handles[i] = rt_handle(tlas);
            structures[i] = VkWriteDescriptorSetAccelerationStructureKHR{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
            structures[i].accelerationStructureCount = 1, structures[i].pAccelerationStructures = &handles[i];
            w.pNext = &structures[i];
            add_ref(tlas);
            group->resources.push_back(tlas);
        } else {
            --n;
        }
    }
    vkUpdateDescriptorSets(g.dev, static_cast<std::uint32_t>(n), writes.data(), 0, nullptr);
    return group;
}

void wgpuBindGroupRelease(WGPUBindGroup b) { release(b); }
void wgpuBindGroupAddRef(WGPUBindGroup b) { add_ref(b); }

WGPUPipelineLayout wgpuDeviceCreatePipelineLayout(WGPUDevice, WGPUPipelineLayoutDescriptor const *d) {
    auto *l = new WGPUPipelineLayoutImpl;
    std::vector<VkDescriptorSetLayout> sets;
    for (std::size_t i = 0; i < d->bindGroupLayoutCount; ++i) {
        WGPUBindGroupLayoutImpl *s = d->bindGroupLayouts[i];
        add_ref(s);
        l->sets.push_back(s);
        sets.push_back(s->layout);
    }
    VkPipelineLayoutCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    ci.setLayoutCount = static_cast<std::uint32_t>(sets.size());
    ci.pSetLayouts = sets.data();
    check(vkCreatePipelineLayout(g.dev, &ci, nullptr, &l->layout), "vkCreatePipelineLayout");
    return l;
}

void wgpuPipelineLayoutRelease(WGPUPipelineLayout l) { release(l); }

// --- shaders and pipelines -------------------------------------------------------------------------------------------

// (H133) PS2_VK_PIPELINE_NAMES=1: each pipeline's module : entry on stderr right before the driver makes it, so the lines of
// RADV_DEBUG=shaderstats that follow (VGPRs, scratch, waves; an empty shader cache: MESA_SHADER_CACHE_DISABLE=true and a fresh
// XDG_CACHE_HOME) have a name
static bool pipeline_names() {
    static const bool on = [] { const char *e = std::getenv("PS2_VK_PIPELINE_NAMES"); return e && *e && *e != '0'; }();
    return on;
}

WGPUShaderModule wgpuDeviceCreateShaderModule(WGPUDevice, WGPUShaderModuleDescriptor const *d) {
    auto *m = new WGPUShaderModuleImpl;
    if (d) m->name = str(d->label);
    for (const WGPUChainedStruct *c = d ? d->nextInChain : nullptr; c; c = c->next)
        if (c->sType == WGPUSType_ShaderSourceWGSL) m->wgsl = str(reinterpret_cast<const WGPUShaderSourceWGSL *>(c)->code);
    return m;
}

void wgpuShaderModuleRelease(WGPUShaderModule m) { release(m); }

WGPUComputePipeline wgpuDeviceCreateComputePipeline(WGPUDevice, WGPUComputePipelineDescriptor const *d) {
    VkShaderModule module = shader(d->compute.module, str(d->compute.entryPoint), 2, d->compute.constantCount, d->compute.constants);
    if (!module || !d->layout) return nullptr;
    auto *p = new WGPUComputePipelineImpl;
    p->layout = d->layout;
    add_ref(p->layout);
    const std::string entry = str(d->compute.entryPoint);
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, module, entry.c_str(), nullptr};
    ci.layout = p->layout->layout;
    pipeline_made();
    if (pipeline_names()) std::fprintf(stderr, "[vk] pipeline %s:%s\n", d->compute.module->name.c_str(), entry.c_str());
    const auto pipeline_from = std::chrono::steady_clock::now();
    const VkResult pipeline_made = vkCreateComputePipelines(g.dev, g.cache, 1, &ci, nullptr, &p->pipeline);
    {  // H71: the stutter log's count
        const std::uint64_t ns = ns_since(pipeline_from);
        g_stutter_counts.pipelines.fetch_add(1, std::memory_order_relaxed), g_stutter_counts.pipeline_ns.fetch_add(ns, std::memory_order_relaxed);
        g_stutter_counts.max(g_stutter_counts.pipeline_max_ns, ns);
    }
    if (gpu_timing::g_spike_ms > 0.0)  // PS2_GPU_SPIKE (H25b): every pipeline made, and its cost on this thread
        std::fprintf(stderr, "[gpu-spike] frame %llu: compute pipeline made in %.2f ms (CPU, %s)\n", static_cast<unsigned long long>(ps2::frame_count()),
                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - pipeline_from).count(), g.cache ? "with the pipeline cache" : "no cache");
    if (pipeline_made != VK_SUCCESS) {
        std::fprintf(stderr, "[vk] compute pipeline %s failed\n", entry.c_str());
        release(p);
        return nullptr;
    }
    if (gpu_timing::on) p->kind = gpu_timing::kind(d->compute.module->name + ":" + entry);
    return p;
}

void wgpuComputePipelineRelease(WGPUComputePipeline p) { release(p); }

WGPURenderPipeline wgpuDeviceCreateRenderPipeline(WGPUDevice, WGPURenderPipelineDescriptor const *d) {
    if (!d->layout) return nullptr;
    const std::string vs_entry = str(d->vertex.entryPoint);
    const std::string fs_entry = d->fragment ? str(d->fragment->entryPoint) : std::string();
    VkShaderModule vs = shader(d->vertex.module, vs_entry, 0, d->vertex.constantCount, d->vertex.constants);
    VkShaderModule fs = d->fragment ? shader(d->fragment->module, fs_entry, 1, d->fragment->constantCount, d->fragment->constants) : VK_NULL_HANDLE;
    if (!vs || (d->fragment && !fs)) return nullptr;
    VkPipelineShaderStageCreateInfo stages[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, vs_entry.c_str(), nullptr},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, fs_entry.c_str(), nullptr}};
    std::vector<VkVertexInputBindingDescription> vbindings;
    std::vector<VkVertexInputAttributeDescription> vattrs;
    for (std::size_t i = 0; i < d->vertex.bufferCount; ++i) {
        const WGPUVertexBufferLayout &b = d->vertex.buffers[i];
        vbindings.push_back({static_cast<std::uint32_t>(i), static_cast<std::uint32_t>(b.arrayStride),
                             b.stepMode == WGPUVertexStepMode_Instance ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX});
        for (std::size_t a = 0; a < b.attributeCount; ++a)
            vattrs.push_back({b.attributes[a].shaderLocation, static_cast<std::uint32_t>(i), vk_vertex_format(b.attributes[a].format),
                              static_cast<std::uint32_t>(b.attributes[a].offset)});
    }
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vi.vertexBindingDescriptionCount = static_cast<std::uint32_t>(vbindings.size());
    vi.pVertexBindingDescriptions = vbindings.data();
    vi.vertexAttributeDescriptionCount = static_cast<std::uint32_t>(vattrs.size());
    vi.pVertexAttributeDescriptions = vattrs.data();
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    switch (d->primitive.topology) {
    case WGPUPrimitiveTopology_PointList: ia.topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; break;
    case WGPUPrimitiveTopology_LineList: ia.topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; break;
    case WGPUPrimitiveTopology_LineStrip: ia.topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; break;
    case WGPUPrimitiveTopology_TriangleStrip: ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; break;
    default: ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; break;
    }
    ia.primitiveRestartEnable = d->primitive.stripIndexFormat != WGPUIndexFormat_Undefined;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = d->primitive.cullMode == WGPUCullMode_Front ? VK_CULL_MODE_FRONT_BIT : d->primitive.cullMode == WGPUCullMode_Back ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
    rs.frontFace = d->primitive.frontFace == WGPUFrontFace_CW ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.depthClampEnable = d->primitive.unclippedDepth ? VK_TRUE : VK_FALSE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkFormat depth_format = VK_FORMAT_UNDEFINED;
    if (d->depthStencil) {
        depth_format = vk_format(d->depthStencil->format);
        ds.depthTestEnable = VK_TRUE;
        ds.depthWriteEnable = d->depthStencil->depthWriteEnabled == WGPUOptionalBool_True ? VK_TRUE : VK_FALSE;
        ds.depthCompareOp = vk_compare(d->depthStencil->depthCompare);
        if (d->depthStencil->depthBias || d->depthStencil->depthBiasSlopeScale != 0.0f) {
            rs.depthBiasEnable = VK_TRUE;
            rs.depthBiasConstantFactor = static_cast<float>(d->depthStencil->depthBias);
            rs.depthBiasSlopeFactor = d->depthStencil->depthBiasSlopeScale;
            rs.depthBiasClamp = d->depthStencil->depthBiasClamp;
        }
    }
    std::vector<VkPipelineColorBlendAttachmentState> blends;
    std::vector<VkFormat> color_formats;
    if (d->fragment)
        for (std::size_t i = 0; i < d->fragment->targetCount; ++i) {
            const WGPUColorTargetState &t = d->fragment->targets[i];
            color_formats.push_back(vk_format(t.format));
            VkPipelineColorBlendAttachmentState b{};
            b.colorWriteMask = t.writeMask & 0xF;
            if (t.blend) {
                b.blendEnable = VK_TRUE;
                b.srcColorBlendFactor = vk_blend(t.blend->color.srcFactor), b.dstColorBlendFactor = vk_blend(t.blend->color.dstFactor);
                b.colorBlendOp = vk_blend_op(t.blend->color.operation);
                b.srcAlphaBlendFactor = vk_blend(t.blend->alpha.srcFactor), b.dstAlphaBlendFactor = vk_blend(t.blend->alpha.dstFactor);
                b.alphaBlendOp = vk_blend_op(t.blend->alpha.operation);
                if (t.blend->color.srcFactor == WGPUBlendFactor_Undefined) b.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
                if (t.blend->color.dstFactor == WGPUBlendFactor_Undefined) b.dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
                if (t.blend->alpha.srcFactor == WGPUBlendFactor_Undefined) b.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
                if (t.blend->alpha.dstFactor == WGPUBlendFactor_Undefined) b.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
            }
            blends.push_back(b);
        }
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = static_cast<std::uint32_t>(blends.size());
    cb.pAttachments = blends.data();
    const VkDynamicState dynamic[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS};
    VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dy.dynamicStateCount = static_cast<std::uint32_t>(std::size(dynamic));
    dy.pDynamicStates = dynamic;
    VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    ri.colorAttachmentCount = static_cast<std::uint32_t>(color_formats.size());
    ri.pColorAttachmentFormats = color_formats.data();
    ri.depthAttachmentFormat = depth_format;
    VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    ci.pNext = &ri;
    ci.stageCount = d->fragment ? 2 : 1;
    ci.pStages = stages;
    ci.pVertexInputState = &vi;
    ci.pInputAssemblyState = &ia;
    ci.pViewportState = &vp;
    ci.pRasterizationState = &rs;
    ci.pMultisampleState = &ms;
    ci.pDepthStencilState = &ds;
    ci.pColorBlendState = &cb;
    ci.pDynamicState = &dy;
    ci.layout = d->layout->layout;
    auto *p = new WGPURenderPipelineImpl;
    p->layout = d->layout;
    add_ref(p->layout);
    pipeline_made();
    if (pipeline_names()) std::fprintf(stderr, "[vk] pipeline %s:%s + %s:%s\n", d->vertex.module->name.c_str(), vs_entry.c_str(), d->fragment ? d->fragment->module->name.c_str() : "", fs_entry.c_str());
    const auto pipeline_from = std::chrono::steady_clock::now();
    const VkResult pipeline_made = vkCreateGraphicsPipelines(g.dev, g.cache, 1, &ci, nullptr, &p->pipeline);
    {  // H71: the stutter log's count
        const std::uint64_t ns = ns_since(pipeline_from);
        g_stutter_counts.pipelines.fetch_add(1, std::memory_order_relaxed), g_stutter_counts.pipeline_ns.fetch_add(ns, std::memory_order_relaxed);
        g_stutter_counts.max(g_stutter_counts.pipeline_max_ns, ns);
    }
    if (gpu_timing::g_spike_ms > 0.0)  // PS2_GPU_SPIKE (H25b): every pipeline made, and its cost on this thread
        std::fprintf(stderr, "[gpu-spike] frame %llu: render pipeline made in %.2f ms (CPU, %s)\n", static_cast<unsigned long long>(ps2::frame_count()),
                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - pipeline_from).count(), g.cache ? "with the pipeline cache" : "no cache");
    if (pipeline_made != VK_SUCCESS) {
        std::fprintf(stderr, "[vk] render pipeline %s / %s failed\n", vs_entry.c_str(), fs_entry.c_str());
        release(p);
        return nullptr;
    }
    if (gpu_timing::on)
        p->kind = gpu_timing::kind("draw " + (d->fragment ? d->fragment->module->name + ":" + fs_entry : d->vertex.module->name + ":" + vs_entry));
    return p;
}

void wgpuRenderPipelineRelease(WGPURenderPipeline p) { release(p); }

WGPUQuerySet wgpuDeviceCreateQuerySet(WGPUDevice, WGPUQuerySetDescriptor const *) { return new WGPUQuerySetImpl; }
void wgpuQuerySetRelease(WGPUQuerySet s) { release(s); }

// --- command encoding ------------------------------------------------------------------------------------------------

WGPUCommandEncoder wgpuDeviceCreateCommandEncoder(WGPUDevice, WGPUCommandEncoderDescriptor const *) {
    auto *e = new WGPUCommandEncoderImpl;
    e->pool = thread_pool();
    e->cb = begin_commands(e->pool);
    e->id = g.next_tag.fetch_add(1);
    return e;
}

void wgpuCommandEncoderRelease(WGPUCommandEncoder e) { release(e); }

WGPUCommandBuffer wgpuCommandEncoderFinish(WGPUCommandEncoder e, WGPUCommandBufferDescriptor const *) {
    host_barrier(e->cb);
    vkEndCommandBuffer(e->cb);
    auto *b = new WGPUCommandBufferImpl;
    b->pool = e->pool;
    b->cb = e->cb;
    b->refs = std::move(e->refs);
    b->secondaries = std::move(e->secondaries);
    e->secondaries.clear();
    b->surface = e->surface;
    b->timer = e->timer;
    e->timer = nullptr;
    e->cb = VK_NULL_HANDLE;
    e->refs.clear();
    return b;
}

void wgpuCommandBufferRelease(WGPUCommandBuffer b) { release(b); }

void wgpuCommandEncoderCopyBufferToBuffer(WGPUCommandEncoder e, WGPUBuffer src, uint64_t src_offset, WGPUBuffer dst, uint64_t dst_offset, uint64_t size) {
    e->barrier();
    const VkBufferCopy region{src_offset, dst_offset, size};
    if (gpu_timing::on) gpu_timing::begin(e->timer, e->cb, gpu_timing::kCopyBuffer);
    vkCmdCopyBuffer(e->cb, src->buffer, dst->buffer, 1, &region);
    gpu_timing::end(e->timer, e->cb);
    e->use(src), e->use(dst);
    e->dirty = true;
}

void wgpuCommandEncoderCopyTextureToBuffer(WGPUCommandEncoder e, WGPUTexelCopyTextureInfo const *src, WGPUTexelCopyBufferInfo const *dst,
                                           WGPUExtent3D const *size) {
    e->barrier();
    WGPUTextureImpl *t = src->texture;
    VkBufferImageCopy region{};
    region.bufferOffset = dst->layout.offset;
    region.bufferRowLength = dst->layout.bytesPerRow != WGPU_COPY_STRIDE_UNDEFINED ? dst->layout.bytesPerRow / texel_bytes(t->format) : 0;
    region.bufferImageHeight = dst->layout.rowsPerImage != WGPU_COPY_STRIDE_UNDEFINED ? dst->layout.rowsPerImage : 0;
    region.imageSubresource = {is_depth(t->format) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, src->mipLevel, src->origin.z, 1};
    region.imageOffset = {static_cast<std::int32_t>(src->origin.x), static_cast<std::int32_t>(src->origin.y), 0};
    region.imageExtent = {size->width, size->height, 1};
    if (gpu_timing::on) gpu_timing::begin(e->timer, e->cb, gpu_timing::kCopyTexture);
    vkCmdCopyImageToBuffer(e->cb, t->image, VK_IMAGE_LAYOUT_GENERAL, dst->buffer->buffer, 1, &region);
    gpu_timing::end(e->timer, e->cb);
    e->use(t), e->use(dst->buffer);
    e->dirty = true;
}

void wgpuCommandEncoderCopyBufferToTexture(WGPUCommandEncoder e, WGPUTexelCopyBufferInfo const *src, WGPUTexelCopyTextureInfo const *dst,
                                           WGPUExtent3D const *size) {
    e->barrier();
    WGPUTextureImpl *t = dst->texture;
    VkBufferImageCopy region{};
    region.bufferOffset = src->layout.offset;
    region.bufferRowLength = src->layout.bytesPerRow != WGPU_COPY_STRIDE_UNDEFINED ? src->layout.bytesPerRow / texel_bytes(t->format) : 0;
    region.bufferImageHeight = src->layout.rowsPerImage != WGPU_COPY_STRIDE_UNDEFINED ? src->layout.rowsPerImage : 0;
    region.imageSubresource = {is_depth(t->format) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, dst->mipLevel, dst->origin.z, 1};
    region.imageOffset = {static_cast<std::int32_t>(dst->origin.x), static_cast<std::int32_t>(dst->origin.y), 0};
    region.imageExtent = {size->width, size->height, 1};
    if (gpu_timing::on) gpu_timing::begin(e->timer, e->cb, gpu_timing::kCopyTexture);
    vkCmdCopyBufferToImage(e->cb, src->buffer->buffer, t->image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
    gpu_timing::end(e->timer, e->cb);
    e->use(t), e->use(src->buffer);
    e->dirty = true;
}

void wgpuCommandEncoderCopyTextureToTexture(WGPUCommandEncoder e, WGPUTexelCopyTextureInfo const *src, WGPUTexelCopyTextureInfo const *dst,
                                            WGPUExtent3D const *size) {
    e->barrier();
    WGPUTextureImpl *s = src->texture, *d = dst->texture;
    VkImageCopy region{};
    region.srcSubresource = {is_depth(s->format) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, src->mipLevel, src->origin.z, 1};
    region.srcOffset = {static_cast<std::int32_t>(src->origin.x), static_cast<std::int32_t>(src->origin.y), 0};
    region.dstSubresource = {is_depth(d->format) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, dst->mipLevel, dst->origin.z, 1};
    region.dstOffset = {static_cast<std::int32_t>(dst->origin.x), static_cast<std::int32_t>(dst->origin.y), 0};
    region.extent = {size->width, size->height, 1};
    if (gpu_timing::on) gpu_timing::begin(e->timer, e->cb, gpu_timing::kCopyTexture);
    vkCmdCopyImage(e->cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
    gpu_timing::end(e->timer, e->cb);
    e->use(s), e->use(d);
    e->dirty = true;
}

void wgpuCommandEncoderResolveQuerySet(WGPUCommandEncoder, WGPUQuerySet, uint32_t, uint32_t, WGPUBuffer, uint64_t) {}

// compute passes

WGPUComputePassEncoder wgpuCommandEncoderBeginComputePass(WGPUCommandEncoder e, WGPUComputePassDescriptor const *) {
    auto *p = new WGPUComputePassEncoderImpl;
    p->encoder = e;
    return p;
}

void wgpuComputePassEncoderSetPipeline(WGPUComputePassEncoder p, WGPUComputePipeline pipeline) {
    if (p->pipeline == pipeline) return;
    p->pipeline = pipeline;
    vkCmdBindPipeline(p->encoder->cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline->pipeline);
    p->encoder->use(pipeline);
}

void wgpuComputePassEncoderSetBindGroup(WGPUComputePassEncoder p, uint32_t index, WGPUBindGroup group, size_t count, uint32_t const *offsets) {
    p->bindings.set(index, group, count, offsets);
    p->encoder->use(group);
}

void wgpuComputePassEncoderDispatchWorkgroups(WGPUComputePassEncoder p, uint32_t x, uint32_t y, uint32_t z) {
    if (!p->pipeline) return;
    WGPUCommandEncoderImpl *e = p->encoder;
    e->barrier();
    p->bindings.flush(e->cb, VK_PIPELINE_BIND_POINT_COMPUTE, p->pipeline->layout);
    const bool timed = gpu_timing::on && gpu_timing::dispatches;
    if (timed) gpu_timing::begin(e->timer, e->cb, p->pipeline->kind);
    vkCmdDispatch(e->cb, x, y, z);
    if (timed) gpu_timing::end(e->timer, e->cb);
    e->dirty = true;
}

void wgpuComputePassEncoderEnd(WGPUComputePassEncoder) {}
void wgpuComputePassEncoderRelease(WGPUComputePassEncoder p) { release(p); }

// render passes

namespace {

void set_viewport(VkCommandBuffer cb, float x, float y, float w, float h, float min_depth, float max_depth) {
    const VkViewport v{x, y + h, w, -h, min_depth, max_depth};  // y flipped (WebGPU's clip space is y up), as wgpu-hal
    vkCmdSetViewport(cb, 0, 1, &v);
}

VkAttachmentLoadOp load_op(WGPULoadOp op) { return op == WGPULoadOp_Clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD; }
VkAttachmentStoreOp store_op(WGPUStoreOp op) { return op == WGPUStoreOp_Discard ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE; }

}  // namespace

WGPURenderPassEncoder begin_pass(WGPUCommandEncoder e, WGPURenderPassDescriptor const *d, bool secondary);

WGPURenderPassEncoder wgpuCommandEncoderBeginRenderPass(WGPUCommandEncoder e, WGPURenderPassDescriptor const *d) { return begin_pass(e, d, false); }

// secondary: the pass's contents come from secondary command buffers (ps2vk_parallel_pass_*)
WGPURenderPassEncoder begin_pass(WGPUCommandEncoder e, WGPURenderPassDescriptor const *d, bool secondary) {
    auto *p = new WGPURenderPassEncoderImpl;
    p->encoder = e;
    p->secondary_contents = secondary;
    e->barrier();
    if (gpu_timing::on) {  // the kind follows with the first pipeline; a pass with none: "clear only" and its first target's label
        std::uint32_t k = gpu_timing::kClearOnly;
        const WGPUTextureViewImpl *v = d->colorAttachmentCount && d->colorAttachments[0].view ? d->colorAttachments[0].view
                                       : d->depthStencilAttachment ? d->depthStencilAttachment->view : nullptr;
        if (v && v->texture) {
            const WGPUTextureImpl *t = v->texture;
            k = gpu_timing::kind(std::string(secondary ? "draw (parallel-recorded pass) " : "draw (clear only) ") + (t->label.empty() ? std::string("?") : t->label) + " " + std::to_string(t->width) + "x" + std::to_string(t->height));
        }
        gpu_timing::begin(e->timer, e->cb, k, gpu_timing::split_passes ? gpu_timing::kPassReserve : 2);
    }
    std::uint32_t width = 0, height = 0;
    VkRenderingAttachmentInfo colors[8];
    std::uint32_t color_count = 0;
    for (std::size_t i = 0; i < d->colorAttachmentCount && i < 8; ++i) {
        const WGPURenderPassColorAttachment &a = d->colorAttachments[i];
        VkRenderingAttachmentInfo &c = colors[color_count++];
        c = VkRenderingAttachmentInfo{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        if (!a.view) continue;
        c.imageView = a.view->view;
        p->color_formats.push_back(a.view->texture->format);
        c.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        c.loadOp = load_op(a.loadOp);
        c.storeOp = store_op(a.storeOp);
        c.clearValue.color.float32[0] = static_cast<float>(a.clearValue.r);
        c.clearValue.color.float32[1] = static_cast<float>(a.clearValue.g);
        c.clearValue.color.float32[2] = static_cast<float>(a.clearValue.b);
        c.clearValue.color.float32[3] = static_cast<float>(a.clearValue.a);
        width = a.view->width, height = a.view->height;
        e->use(a.view);
        if (WGPUTextureImpl *t = a.view->texture; t->surface) {  // the acquired swapchain image: into GENERAL to draw
            image_barrier(e->cb, t->image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                          VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, 0, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                          VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT);
            p->swapchain_images.push_back(t);
            e->surface = t->surface;
        }
    }
    VkRenderingAttachmentInfo depth{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    const WGPURenderPassDepthStencilAttachment *da = d->depthStencilAttachment;
    if (da && da->view) {
        depth.imageView = da->view->view;
        p->depth_format = da->view->texture->format;
        depth.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        if (da->depthReadOnly) {
            depth.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, depth.storeOp = VK_ATTACHMENT_STORE_OP_NONE;
        } else {
            depth.loadOp = load_op(da->depthLoadOp), depth.storeOp = store_op(da->depthStoreOp);
        }
        depth.clearValue.depthStencil.depth = da->depthClearValue;
        if (!width) width = da->view->width, height = da->view->height;
        e->use(da->view);
    }
    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = {{0, 0}, {width, height}};
    ri.layerCount = 1;
    ri.colorAttachmentCount = color_count;
    ri.pColorAttachments = colors;
    if (da && da->view) ri.pDepthAttachment = &depth;
    p->pass_width = width, p->pass_height = height;
    if (secondary) {  // (no commands of its own inside: the chunks set their viewport and scissor)
        ri.flags = VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT;
        vkCmdBeginRendering(e->cb, &ri);
        return p;
    }
    vkCmdBeginRendering(e->cb, &ri);
    set_viewport(e->cb, 0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f);
    const VkRect2D scissor{{0, 0}, {width, height}};
    vkCmdSetScissor(e->cb, 0, 1, &scissor);
    return p;
}

// H26 #2: a render pass recorded on several threads. ps2vk_parallel_pass_begin (the encoder's thread) begins it with
// secondary contents; ps2vk_parallel_pass_chunk (any thread) gives a render pass encoder recording into a secondary
// command buffer of that thread's own pool (the usual wgpuRenderPassEncoder* calls; its viewport and scissor start as
// the pass's); ps2vk_parallel_pass_chunk_end ends it (on that thread); ps2vk_parallel_pass_execute (the encoder's thread)
// runs the chunks in the given order (their references and command buffers go to the encoder: back to their pools when
// its submit is done) and releases them; then wgpuRenderPassEncoderEnd / Release as for any pass.
WGPURenderPassEncoder ps2vk_parallel_pass_begin(WGPUCommandEncoder e, WGPURenderPassDescriptor const *d) { return begin_pass(e, d, true); }

WGPURenderPassEncoder ps2vk_parallel_pass_chunk(WGPURenderPassEncoder main) {
    VkCommandBufferInheritanceRenderingInfo ri{VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO};
    ri.colorAttachmentCount = static_cast<std::uint32_t>(main->color_formats.size());
    ri.pColorAttachmentFormats = main->color_formats.data();
    ri.depthAttachmentFormat = main->depth_format;
    ri.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkCommandBufferInheritanceInfo ii{VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO, &ri};
    auto *e = new WGPUCommandEncoderImpl;
    e->pool = thread_secondary_pool();
    e->cb = begin_secondary(e->pool, &ii);
    e->id = g.next_tag.fetch_add(1);
    e->dirty = false;  // (no barriers inside a pass)
    auto *p = new WGPURenderPassEncoderImpl;
    p->encoder = e;
    p->chunk_encoder = e;
    set_viewport(e->cb, 0.0f, 0.0f, static_cast<float>(main->pass_width), static_cast<float>(main->pass_height), 0.0f, 1.0f);
    const VkRect2D scissor{{0, 0}, {main->pass_width, main->pass_height}};
    vkCmdSetScissor(e->cb, 0, 1, &scissor);
    return p;
}

void ps2vk_parallel_pass_chunk_end(WGPURenderPassEncoder chunk) { vkEndCommandBuffer(chunk->chunk_encoder->cb); }

void ps2vk_parallel_pass_execute(WGPURenderPassEncoder main, WGPURenderPassEncoder const *chunks, std::uint32_t count) {
    WGPUCommandEncoderImpl *e = main->encoder;
    std::vector<VkCommandBuffer> cbs;
    for (std::uint32_t i = 0; i < count; ++i) {
        WGPUCommandEncoderImpl *c = chunks[i]->chunk_encoder;
        cbs.push_back(c->cb);
        e->secondaries.push_back({c->pool, c->cb});
        c->cb = VK_NULL_HANDLE;  // (now the encoder's)
        for (Object *o : c->refs) e->use(o);
        release(chunks[i]);  // the chunk pass
        release(c);          // and its encoder (its references: the encoder holds its own now)
    }
    if (!cbs.empty()) vkCmdExecuteCommands(e->cb, static_cast<std::uint32_t>(cbs.size()), cbs.data());
}

// (H131 R1) The Rust renderer records a chunk's draws with Vulkan calls of its own (native/rust/render): the chunk's
// command buffer, the Vulkan objects behind the webgpu.h ones, and the hold the webgpu.h calls take on each object they
// bind (kept until the encoder's submit is done on the GPU). Any thread; a chunk belongs to the thread that began it.
extern "C" {
VkCommandBuffer ps2vk_chunk_cb(WGPURenderPassEncoder chunk) { return chunk->encoder->cb; }
void ps2vk_chunk_use(WGPURenderPassEncoder chunk, void *object) { chunk->encoder->use(static_cast<Object *>(object)); }
void ps2vk_pipeline_handles(WGPURenderPipeline p, VkPipeline *pipeline, VkPipelineLayout *layout, std::uint32_t *sets) {
    *pipeline = p->pipeline, *layout = p->layout ? p->layout->layout : VK_NULL_HANDLE;
    *sets = p->layout ? static_cast<std::uint32_t>(p->layout->sets.size()) : 0u;
}
VkDescriptorSet ps2vk_bind_group_set(WGPUBindGroup group) { return group ? group->set : VK_NULL_HANDLE; }
// (H131 R3) the bytes of a buffer made with WGPUBufferUsage_MapWrite (host memory, mapped for its whole life): written by
// the caller in place, read by the GPU as they stand when its commands run (no queue write, no staging copy)
void *ps2vk_buffer_mapped(WGPUBuffer buffer) { return buffer ? buffer->memory.mapped : nullptr; }
}

void wgpuRenderPassEncoderSetPipeline(WGPURenderPassEncoder p, WGPURenderPipeline pipeline) {
    if (p->pipeline == pipeline) return;
    p->pipeline = pipeline;
    vkCmdBindPipeline(p->encoder->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline->pipeline);
    if (gpu_timing::on && !p->timed && p->encoder->timer) p->encoder->timer->kinds.back() = pipeline->kind, p->timed = true;
    else if (gpu_timing::split_passes && p->encoder->timer && p->encoder->timer->kinds.back() != pipeline->kind &&
             p->encoder->timer->used + 2 < gpu_timing::kPoolQueries) {  // PS2_GPU_TIMING=pipelines: a new stretch (room left in the pool)
        gpu_timing::Timer *t = p->encoder->timer;
        vkCmdWriteTimestamp2(p->encoder->cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, t->pools.back(), t->used++);
        vkCmdWriteTimestamp2(p->encoder->cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, t->pools.back(), t->used++);
        t->kinds.push_back(pipeline->kind);
    }
    p->encoder->use(pipeline);
}

void wgpuRenderPassEncoderSetBindGroup(WGPURenderPassEncoder p, uint32_t index, WGPUBindGroup group, size_t count, uint32_t const *offsets) {
    p->bindings.set(index, group, count, offsets);
    p->encoder->use(group);
}

void wgpuRenderPassEncoderSetVertexBuffer(WGPURenderPassEncoder p, uint32_t slot, WGPUBuffer buffer, uint64_t offset, uint64_t) {
    if (!buffer) return;
    const VkDeviceSize o = offset;
    vkCmdBindVertexBuffers(p->encoder->cb, slot, 1, &buffer->buffer, &o);
    p->encoder->use(buffer);
}

void wgpuRenderPassEncoderSetIndexBuffer(WGPURenderPassEncoder p, WGPUBuffer buffer, WGPUIndexFormat format, uint64_t offset, uint64_t) {
    vkCmdBindIndexBuffer(p->encoder->cb, buffer->buffer, offset, format == WGPUIndexFormat_Uint32 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
    p->encoder->use(buffer);
}

void wgpuRenderPassEncoderSetViewport(WGPURenderPassEncoder p, float x, float y, float w, float h, float min_depth, float max_depth) {
    set_viewport(p->encoder->cb, x, y, w, h, min_depth, max_depth);
}

void wgpuRenderPassEncoderSetScissorRect(WGPURenderPassEncoder p, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    const VkRect2D r{{static_cast<std::int32_t>(x), static_cast<std::int32_t>(y)}, {w, h}};
    vkCmdSetScissor(p->encoder->cb, 0, 1, &r);
}

void wgpuRenderPassEncoderDraw(WGPURenderPassEncoder p, uint32_t vertices, uint32_t instances, uint32_t first_vertex, uint32_t first_instance) {
    if (!p->pipeline) return;
    p->bindings.flush(p->encoder->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p->pipeline->layout);
    vkCmdDraw(p->encoder->cb, vertices, instances, first_vertex, first_instance);
}

void wgpuRenderPassEncoderDrawIndexed(WGPURenderPassEncoder p, uint32_t indices, uint32_t instances, uint32_t first_index, int32_t base_vertex,
                                      uint32_t first_instance) {
    if (!p->pipeline) return;
    p->bindings.flush(p->encoder->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p->pipeline->layout);
    vkCmdDrawIndexed(p->encoder->cb, indices, instances, first_index, base_vertex, first_instance);
}

void wgpuRenderPassEncoderEnd(WGPURenderPassEncoder p) {
    WGPUCommandEncoderImpl *e = p->encoder;
    vkCmdEndRendering(e->cb);
    if (gpu_timing::on) gpu_timing::end(e->timer, e->cb);
    for (WGPUTextureImpl *t : p->swapchain_images)
        image_barrier(e->cb, t->image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                      VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_NONE, 0);
    p->swapchain_images.clear();
    e->dirty = true;
}

void wgpuRenderPassEncoderRelease(WGPURenderPassEncoder p) { release(p); }

// --- the queue -------------------------------------------------------------------------------------------------------

void wgpuQueueSubmit(WGPUQueue, size_t count, WGPUCommandBuffer const *commands) {
    {   // (H169, the toolkit's fault injection) PS2_FAULT_DEVICE_LOST=<frame>: at that frame the graphics device counts as lost, as
        // when a driver crashes or the card is taken away. A test switch.
        static const long long at = [] { const char *v = std::getenv("PS2_FAULT_DEVICE_LOST"); return v && *v ? std::atoll(v) : -1ll; }();
        if (at >= 0 && ps2::frame_count() >= static_cast<std::uint64_t>(at)) {
            std::fprintf(stderr, "[fault] PS2_FAULT_DEVICE_LOST at frame %llu (a test)\n", static_cast<unsigned long long>(ps2::frame_count()));
            check(VK_ERROR_DEVICE_LOST, "PS2_FAULT_DEVICE_LOST");
        }
    }
    std::lock_guard<std::mutex> lock(q.m);
    submit_locked(static_cast<std::uint32_t>(count), commands);
}

void wgpuQueueWriteBuffer(WGPUQueue, WGPUBuffer buffer, uint64_t offset, void const *data, size_t size) {
    if (!size) return;
    const std::int64_t t0 = upload_log::on ? upload_log::now() : 0;
    std::lock_guard<std::mutex> lock(q.m);
    const std::int64_t t1 = upload_log::on ? upload_log::now() : 0;
    writes_begin();
    VkBuffer staging = VK_NULL_HANDLE;
    std::uint64_t at = 0;
    void *dst = staging_alloc(size, staging, at);
    const std::int64_t t2 = upload_log::on ? upload_log::now() : 0;
    std::memcpy(dst, data, size);
    if (upload_log::on) {
        upload_log::Acc &a = upload_log::mine();
        const std::int64_t t3 = upload_log::now();
        ++a.writes, a.bytes += size, a.lock_ns += t1 - t0, a.staging_ns += t2 - t1, a.copy_ns += t3 - t2;
        upload_log::maybe_print();
    }
    writes_order(buffer, offset, offset + size);
    const VkBufferCopy region{at, offset, size};
    vkCmdCopyBuffer(q.writes, staging, buffer->buffer, 1, &region);
    writes_use(buffer);
}

void wgpuQueueWriteTexture(WGPUQueue, WGPUTexelCopyTextureInfo const *dst, void const *data, size_t size, WGPUTexelCopyBufferLayout const *layout,
                           WGPUExtent3D const *extent) {
    if (!size) return;
    const std::int64_t t0 = upload_log::on ? upload_log::now() : 0;
    std::lock_guard<std::mutex> lock(q.m);
    const std::int64_t t1 = upload_log::on ? upload_log::now() : 0;
    writes_begin();
    VkBuffer staging = VK_NULL_HANDLE;
    std::uint64_t at = 0;
    void *to = staging_alloc(size, staging, at);
    const std::int64_t t2 = upload_log::on ? upload_log::now() : 0;
    std::memcpy(to, data, size);
    if (upload_log::on) {
        upload_log::Acc &a = upload_log::mine();
        const std::int64_t t3 = upload_log::now();
        ++a.writes, a.bytes += size, a.lock_ns += t1 - t0, a.staging_ns += t2 - t1, a.copy_ns += t3 - t2;
        upload_log::maybe_print();
    }
    WGPUTextureImpl *t = dst->texture;
    writes_order(t, 0, UINT64_MAX);
    VkBufferImageCopy region{};
    region.bufferOffset = at + layout->offset;
    region.bufferRowLength = layout->bytesPerRow != WGPU_COPY_STRIDE_UNDEFINED ? layout->bytesPerRow / texel_bytes(t->format) : 0;
    region.bufferImageHeight = layout->rowsPerImage != WGPU_COPY_STRIDE_UNDEFINED ? layout->rowsPerImage : 0;
    region.imageSubresource = {is_depth(t->format) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, dst->mipLevel, dst->origin.z, 1};
    region.imageOffset = {static_cast<std::int32_t>(dst->origin.x), static_cast<std::int32_t>(dst->origin.y), 0};
    region.imageExtent = {extent->width, extent->height, 1};
    vkCmdCopyBufferToImage(q.writes, staging, t->image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
    writes_use(t);
}

WGPUFuture wgpuQueueOnSubmittedWorkDone(WGPUQueue, WGPUQueueWorkDoneCallbackInfo info) {
    {
        std::lock_guard<std::mutex> lock(q.m);
        q.done.push_back({g.submitted.load(), info});
    }
    if (info.mode == WGPUCallbackMode_AllowSpontaneous) process_completed();
    return WGPUFuture{1};
}

// --- surfaces --------------------------------------------------------------------------------------------------------

WGPUSurface wgpuInstanceCreateSurface(WGPUInstance, WGPUSurfaceDescriptor const *d) {
    auto *s = new WGPUSurfaceImpl;
    VkResult r = VK_ERROR_INITIALIZATION_FAILED;
#ifndef PS2_PLATFORM_PS5
    for (const WGPUChainedStruct *c = d ? d->nextInChain : nullptr; c; c = c->next) {
#if defined(_WIN32)
        if (c->sType == WGPUSType_SurfaceSourceWindowsHWND) {
            const auto *w = reinterpret_cast<const WGPUSurfaceSourceWindowsHWND *>(c);
            VkWin32SurfaceCreateInfoKHR ci{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
            ci.hinstance = static_cast<HINSTANCE>(w->hinstance);
            ci.hwnd = static_cast<HWND>(w->hwnd);
            r = vkCreateWin32SurfaceKHR(g.instance, &ci, nullptr, &s->surface);
        }
#elif defined(__APPLE__)
        if (c->sType == WGPUSType_SurfaceSourceMetalLayer) {
            VkMetalSurfaceCreateInfoEXT ci{VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT};
            ci.pLayer = static_cast<const CAMetalLayer *>(reinterpret_cast<const WGPUSurfaceSourceMetalLayer *>(c)->layer);
            r = vkCreateMetalSurfaceEXT(g.instance, &ci, nullptr, &s->surface);
        }
#else
        if (c->sType == WGPUSType_SurfaceSourceXlibWindow) {
            const auto *x = reinterpret_cast<const WGPUSurfaceSourceXlibWindow *>(c);
            VkXlibSurfaceCreateInfoKHR ci{VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR};
            ci.dpy = static_cast<Display *>(x->display);
            ci.window = static_cast<Window>(x->window);
            r = vkCreateXlibSurfaceKHR(g.instance, &ci, nullptr, &s->surface);
        } else if (c->sType == WGPUSType_SurfaceSourceWaylandSurface) {
            const auto *w = reinterpret_cast<const WGPUSurfaceSourceWaylandSurface *>(c);
            VkWaylandSurfaceCreateInfoKHR ci{VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR};
            ci.display = static_cast<wl_display *>(w->display);
            ci.surface = static_cast<wl_surface *>(w->surface);
            r = vkCreateWaylandSurfaceKHR(g.instance, &ci, nullptr, &s->surface);
        }
#endif
    }
#else
    // (H145) the console: the display's own plane (VK_KHR_display), its largest mode. H144's probe: one display, modes
    // 3840x2160 / 2560x1440 / 1920x1080 all listed at 59.94 Hz (the real rate is the title's param.json: 119.88), 1 plane
    (void)d;
    std::uint32_t n = 0;
    vkGetPhysicalDeviceDisplayPropertiesKHR(g.phys, &n, nullptr);
    std::vector<VkDisplayPropertiesKHR> displays(n);
    vkGetPhysicalDeviceDisplayPropertiesKHR(g.phys, &n, displays.data());
    VkDisplayModeKHR best = VK_NULL_HANDLE;
    VkExtent2D extent{};
    std::uint32_t rate = 0;
    for (std::uint32_t i = 0; i < n; ++i) {
        std::uint32_t m = 0;
        vkGetDisplayModePropertiesKHR(g.phys, displays[i].display, &m, nullptr);
        std::vector<VkDisplayModePropertiesKHR> modes(m);
        vkGetDisplayModePropertiesKHR(g.phys, displays[i].display, &m, modes.data());
        for (const VkDisplayModePropertiesKHR &mode : modes) {
            const std::uint64_t px = static_cast<std::uint64_t>(mode.parameters.visibleRegion.width) * mode.parameters.visibleRegion.height;
            const std::uint64_t have = static_cast<std::uint64_t>(extent.width) * extent.height;
            if (px > have || (px == have && mode.parameters.refreshRate > rate)) best = mode.displayMode, extent = mode.parameters.visibleRegion, rate = mode.parameters.refreshRate;
        }
    }
    std::uint32_t planes = 0;
    vkGetPhysicalDeviceDisplayPlanePropertiesKHR(g.phys, &planes, nullptr);
    std::fprintf(stderr, "[vk] displays %u, planes %u, the mode %ux%u at %.3f Hz\n", n, planes, extent.width, extent.height, rate / 1000.0);
    if (best && planes) {
        VkDisplaySurfaceCreateInfoKHR ci{VK_STRUCTURE_TYPE_DISPLAY_SURFACE_CREATE_INFO_KHR};
        ci.displayMode = best;
        ci.planeIndex = 0;
        ci.transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
        ci.globalAlpha = 1.0f;
        ci.alphaMode = VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR;
        ci.imageExtent = extent;
        r = vkCreateDisplayPlaneSurfaceKHR(g.instance, &ci, nullptr, &s->surface);
    }
#endif
    if (r != VK_SUCCESS) {
        std::fprintf(stderr, "[vk] no surface for this window (%d)\n", static_cast<int>(r));
        release(s);
        return nullptr;
    }
    return s;
}

void wgpuSurfaceRelease(WGPUSurface s) { release(s); }

WGPUStatus wgpuSurfaceGetCapabilities(WGPUSurface s, WGPUAdapter, WGPUSurfaceCapabilities *caps) {
    VkBool32 supported = VK_FALSE;
    vkGetPhysicalDeviceSurfaceSupportKHR(g.phys, g.family, s->surface, &supported);
    if (!supported) return WGPUStatus_Error;
    std::uint32_t count = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(g.phys, s->surface, &count, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(count);
    vkGetPhysicalDeviceSurfaceFormatsKHR(g.phys, s->surface, &count, formats.data());
    auto *fs = static_cast<WGPUTextureFormat *>(std::calloc(count + 2, sizeof(WGPUTextureFormat)));
    std::size_t nf = 0;
    for (const VkSurfaceFormatKHR &f : formats)
        if (f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
            if (const WGPUTextureFormat w = wgpu_format(f.format); w != WGPUTextureFormat_Undefined) fs[nf++] = w;
    // (PS2_HDR=1) a 10-bit picture in the HDR10 colour space (BT.2020 primaries, the PQ curve), when the screen's compositor
    // offers it: listed last, as RGB10A2Unorm - configuring the surface with that format asks for HDR10
    if (const char *hdr = std::getenv("PS2_HDR"); hdr && *hdr == '1')
        for (const VkSurfaceFormatKHR &f : formats)
            if (f.colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT && f.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32) fs[nf++] = WGPUTextureFormat_RGB10A2Unorm;
    vkGetPhysicalDeviceSurfacePresentModesKHR(g.phys, s->surface, &count, nullptr);
    std::vector<VkPresentModeKHR> modes(count);
    vkGetPhysicalDeviceSurfacePresentModesKHR(g.phys, s->surface, &count, modes.data());
    auto *ms = static_cast<WGPUPresentMode *>(std::calloc(count + 1, sizeof(WGPUPresentMode)));
    std::size_t nm = 0;
    for (VkPresentModeKHR m : modes) {
        if (m == VK_PRESENT_MODE_FIFO_KHR) ms[nm++] = WGPUPresentMode_Fifo;
        else if (m == VK_PRESENT_MODE_FIFO_RELAXED_KHR) ms[nm++] = WGPUPresentMode_FifoRelaxed;
        else if (m == VK_PRESENT_MODE_IMMEDIATE_KHR) ms[nm++] = WGPUPresentMode_Immediate;
        else if (m == VK_PRESENT_MODE_MAILBOX_KHR) ms[nm++] = WGPUPresentMode_Mailbox;
    }
    auto *as = static_cast<WGPUCompositeAlphaMode *>(std::calloc(1, sizeof(WGPUCompositeAlphaMode)));
    as[0] = WGPUCompositeAlphaMode_Opaque;
    caps->usages = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_CopyDst | WGPUTextureUsage_CopySrc;
    caps->formatCount = nf, caps->formats = fs;
    caps->presentModeCount = nm, caps->presentModes = ms;
    caps->alphaModeCount = 1, caps->alphaModes = as;
    return WGPUStatus_Success;
}

void wgpuSurfaceCapabilitiesFreeMembers(WGPUSurfaceCapabilities caps) {
    std::free(const_cast<WGPUTextureFormat *>(caps.formats));
    std::free(const_cast<WGPUPresentMode *>(caps.presentModes));
    std::free(const_cast<WGPUCompositeAlphaMode *>(caps.alphaModes));
}

void wgpuSurfaceConfigure(WGPUSurface s, WGPUSurfaceConfiguration const *config) {
    std::lock_guard<std::recursive_mutex> surface_lock(s->lock);
    std::uint32_t latency = 2;  // wgpu's default desired maximum frame latency
    for (const WGPUChainedStruct *c = config->nextInChain; c; c = c->next)
        if (static_cast<std::uint32_t>(c->sType) == static_cast<std::uint32_t>(WGPUSType_SurfaceConfigurationExtras))
            if (const std::uint32_t l = reinterpret_cast<const WGPUSurfaceConfigurationExtras *>(c)->desiredMaximumFrameLatency) latency = l;
    s->config_format = config->format, s->config_width = config->width, s->config_height = config->height;
    s->config_mode = config->presentMode, s->config_latency = latency, s->configured = true;
    {
        std::lock_guard<std::mutex> lock(q.m);
        vkDeviceWaitIdle(g.dev);
    }
    process_completed();
    VkSurfaceCapabilitiesKHR caps;
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g.phys, s->surface, &caps);
    std::uint32_t images = std::max(latency + 1, caps.minImageCount);
#ifdef __APPLE__  // (MoltenVK's least is 2: one on the screen, one waiting, and the presenter stands until a refresh; others ask for 3 themselves)
    images = std::max(images, 3u);
#endif
    if (caps.maxImageCount) images = std::min(images, caps.maxImageCount);
    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
    switch (config->presentMode) {
    case WGPUPresentMode_FifoRelaxed: mode = VK_PRESENT_MODE_FIFO_RELAXED_KHR; break;
    case WGPUPresentMode_Immediate: mode = VK_PRESENT_MODE_IMMEDIATE_KHR; break;
    case WGPUPresentMode_Mailbox: mode = VK_PRESENT_MODE_MAILBOX_KHR; break;
    default: break;
    }
    s->format = vk_format(config->format);
    s->color_space = config->format == WGPUTextureFormat_RGB10A2Unorm ? VK_COLOR_SPACE_HDR10_ST2084_EXT : VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;  // (PS2_HDR)
    s->width = std::clamp(config->width, caps.minImageExtent.width, std::max(caps.maxImageExtent.width, caps.minImageExtent.width));
    s->height = std::clamp(config->height, caps.minImageExtent.height, std::max(caps.maxImageExtent.height, caps.minImageExtent.height));
    if (caps.currentExtent.width != UINT32_MAX) s->width = caps.currentExtent.width, s->height = caps.currentExtent.height;
    VkSwapchainCreateInfoKHR ci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    ci.surface = s->surface;
    ci.minImageCount = images;
    ci.imageFormat = s->format;
    ci.imageColorSpace = s->color_space;
    ci.imageExtent = {s->width, s->height};
    ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.preTransform = caps.currentTransform;
    ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if (!(caps.supportedCompositeAlpha & ci.compositeAlpha)) ci.compositeAlpha = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    ci.presentMode = mode;
    ci.clipped = VK_TRUE;
    ci.oldSwapchain = s->swapchain;
    if (g_rust_presenter) {  // H42: the Rust presenter makes (and remakes) the swapchain on its thread
        nfs_present_configure(s->surface, s->width, s->height, s->format, s->color_space, mode, images);
        return;
    }
    // present ids and waits when the surface takes them (the presenter times the screen's refreshes with them)
    s->timing = false;
    if (g.present_timing) {
        if (auto caps2 = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR>(vkGetInstanceProcAddr(g.instance, "vkGetPhysicalDeviceSurfaceCapabilities2KHR"))) {
            VkPresentTimingSurfaceCapabilitiesEXT stages{VK_STRUCTURE_TYPE_PRESENT_TIMING_SURFACE_CAPABILITIES_EXT};
            VkSurfaceCapabilitiesPresentWait2KHR wait2{VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_PRESENT_WAIT_2_KHR, g.stage_timing ? &stages : nullptr};
            VkSurfaceCapabilitiesPresentId2KHR id2{VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_PRESENT_ID_2_KHR, &wait2};
            VkSurfaceCapabilities2KHR sc{VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR, &id2};
            VkPhysicalDeviceSurfaceInfo2KHR si2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR};
            si2.surface = s->surface;
            if (caps2(g.phys, &si2, &sc) == VK_SUCCESS && id2.presentId2Supported && wait2.presentWait2Supported) s->timing = true;
            s->stage_timing = s->timing && g.stage_timing && stages.presentTimingSupported && stages.presentStageQueries;
            s->stages = s->stage_timing ? stages.presentStageQueries : 0;
        }
    }
    if (s->timing) ci.flags |= VK_SWAPCHAIN_CREATE_PRESENT_ID_2_BIT_KHR | VK_SWAPCHAIN_CREATE_PRESENT_WAIT_2_BIT_KHR;
    if (s->stage_timing) ci.flags |= VK_SWAPCHAIN_CREATE_PRESENT_TIMING_BIT_EXT;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    check(vkCreateSwapchainKHR(g.dev, &ci, nullptr, &swapchain), "vkCreateSwapchainKHR");
    if (s->stage_timing) {
        // results for up to 64 presents held (read after every present wait); CLOCK_MONOTONIC preferred (our own clock)
        s->stage_timing = g.set_timing_queue_size(g.dev, swapchain, 64) == VK_SUCCESS;
        VkTimeDomainKHR domains[16];
        std::uint64_t ids[16];
        VkSwapchainTimeDomainPropertiesEXT dp{VK_STRUCTURE_TYPE_SWAPCHAIN_TIME_DOMAIN_PROPERTIES_EXT};
        dp.timeDomainCount = 16, dp.pTimeDomains = domains, dp.pTimeDomainIds = ids;
        const VkResult dr = s->stage_timing ? g.get_time_domains(g.dev, swapchain, &dp, nullptr) : VK_ERROR_UNKNOWN;
        if (dr != VK_SUCCESS && dr != VK_INCOMPLETE) dp.timeDomainCount = 0;
        int pick = -1;
        for (std::uint32_t i = 0; i < dp.timeDomainCount; ++i)
            if (pick < 0 || domains[i] == VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR) pick = static_cast<int>(i);
        s->stage_timing = s->stage_timing && pick >= 0;
        if (pick >= 0) s->time_domain = domains[pick], s->time_domain_id = ids[pick];
        std::fprintf(stderr, "[repeat] present timing %s: stages 0x%x, time domain %d (%s), %u domains\n", s->stage_timing ? "on" : "off", s->stages,
                     static_cast<int>(s->time_domain), s->time_domain == VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR ? "CLOCK_MONOTONIC, our clock" : "not our clock", dp.timeDomainCount);
    }
    if (s->swapchain) vkDestroySwapchainKHR(g.dev, s->swapchain, nullptr);
    s->swapchain = swapchain;
    std::uint32_t count = 0;
    vkGetSwapchainImagesKHR(g.dev, swapchain, &count, nullptr);
    s->images.resize(count);
    vkGetSwapchainImagesKHR(g.dev, swapchain, &count, s->images.data());
    for (VkSemaphore sem : s->present_ready) vkDestroySemaphore(g.dev, sem, nullptr);
    for (WGPUSurfaceImpl::Acquire &a : s->acquires) vkDestroySemaphore(g.dev, a.semaphore, nullptr);
    s->present_ready.assign(count, VK_NULL_HANDLE);
    s->acquires.assign(count + 1, {});
    VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (VkSemaphore &sem : s->present_ready) vkCreateSemaphore(g.dev, &si, nullptr, &sem);
    for (WGPUSurfaceImpl::Acquire &a : s->acquires) vkCreateSemaphore(g.dev, &si, nullptr, &a.semaphore);
    s->next_acquire = 0;
    s->acquired = s->rendered = false;
}

void wgpuSurfaceGetCurrentTexture(WGPUSurface s, WGPUSurfaceTexture *out) {
    std::lock_guard<std::recursive_mutex> surface_lock(s->lock);
    out->texture = nullptr;
    if (!s->swapchain) {
        out->status = WGPUSurfaceGetCurrentTextureStatus_Error;
        return;
    }
    // the acquire semaphore of this slot is free again once the submit that waited for it is done
    const std::uint32_t slot = s->next_acquire;
    s->next_acquire = (slot + 1) % static_cast<std::uint32_t>(s->acquires.size());
    WGPUSurfaceImpl::Acquire &a = s->acquires[slot];
    const auto gpu_from = std::chrono::steady_clock::now();
    if (a.serial > g.completed.load()) wait_serial(a.serial, "swapchain: the acquire slot's previous picture");
    const auto acquire_from = std::chrono::steady_clock::now();
    std::uint32_t index = 0;
    // not for ever (H25: at 9x6 fullscreen it blocked 0.8-0.9 s before answering SUBOPTIMAL): PS2_ACQUIRE_TIMEOUT_MS
    static const std::uint64_t timeout_ns = [] {
        const char *v = std::getenv("PS2_ACQUIRE_TIMEOUT_MS");
        return static_cast<std::uint64_t>((v && *v ? std::atof(v) : 100.0) * 1e6);
    }();
    const VkResult r = vkAcquireNextImageKHR(g.dev, s->swapchain, timeout_ns, a.semaphore, VK_NULL_HANDLE, &index);
    s->last_gpu_wait_ms = std::chrono::duration<double, std::milli>(acquire_from - gpu_from).count();  // PS2_PRESENT_LOG's timeline (H25)
    s->last_acquire_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - acquire_from).count();
    s->last_acquire_status = r;
    switch (r) {
    case VK_SUCCESS: out->status = WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal; break;
    case VK_SUBOPTIMAL_KHR: out->status = WGPUSurfaceGetCurrentTextureStatus_SuccessSuboptimal; break;
    case VK_TIMEOUT:
    case VK_NOT_READY: out->status = WGPUSurfaceGetCurrentTextureStatus_Timeout; return;
    case VK_ERROR_OUT_OF_DATE_KHR: out->status = WGPUSurfaceGetCurrentTextureStatus_Outdated; return;
    case VK_ERROR_SURFACE_LOST_KHR: out->status = WGPUSurfaceGetCurrentTextureStatus_Lost; return;
    default: out->status = WGPUSurfaceGetCurrentTextureStatus_Error; return;
    }
    s->acquired = true, s->rendered = false;
    s->image = index, s->acquire_slot = slot;
    auto *t = new WGPUTextureImpl;
    t->image = s->images[index];
    t->format = s->format;
    t->wgpu_format = wgpu_format(s->format);
    t->width = s->width, t->height = s->height;
    t->surface = s;
    t->image_index = index;
    out->texture = t;
}

WGPUStatus wgpuSurfacePresent(WGPUSurface s) {
    std::lock_guard<std::recursive_mutex> surface_lock(s->lock);
    if (!s->acquired) return WGPUStatus_Error;
    std::lock_guard<std::mutex> lock(q.m);
    if (!s->rendered) {  // nothing drew into it: still hand it over (in PRESENT_SRC) so the swapchain moves on
        CmdPool *pool = queue_pool();
        VkCommandBuffer cb = begin_commands(pool);
        image_barrier(cb, s->images[s->image], VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                      VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0, VK_PIPELINE_STAGE_2_NONE, 0);
        vkEndCommandBuffer(cb);
        auto *b = new WGPUCommandBufferImpl;
        b->pool = pool, b->cb = cb, b->surface = s;
        WGPUCommandBufferImpl *list[1] = {b};
        submit_locked(1, list);
        release(b);
    }
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &s->present_ready[s->image];
    pi.swapchainCount = 1;
    pi.pSwapchains = &s->swapchain;
    pi.pImageIndices = &s->image;
    VkPresentId2KHR id{VK_STRUCTURE_TYPE_PRESENT_ID_2_KHR};
    std::uint64_t present_id = 0;
    if (s->timing) {
        present_id = ++s->present_id;
        id.swapchainCount = 1, id.pPresentIds = &present_id;
        pi.pNext = &id;
    }
    VkPresentTimingInfoEXT stage_info{VK_STRUCTURE_TYPE_PRESENT_TIMING_INFO_EXT};
    VkPresentTimingsInfoEXT stage_infos{VK_STRUCTURE_TYPE_PRESENT_TIMINGS_INFO_EXT};
    if (s->timing && s->stage_timing) {  // (H41: no target time, the stage times only)
        stage_info.timeDomainId = s->time_domain_id, stage_info.presentStageQueries = s->stages;
        stage_infos.swapchainCount = 1, stage_infos.pTimingInfos = &stage_info;
        id.pNext = &stage_infos;
    }
    const VkResult r = vkQueuePresentKHR(g.queue, &pi);
    s->acquired = s->rendered = false;
    if (gpu_timing::on) gpu_timing::picture();
    return r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR ? WGPUStatus_Success : WGPUStatus_Error;
}


}  // extern "C"

// =====================================================================================================================
// The presenter (PRESENTER_DESIGN.md, phase 1): a thread of its own owns the swapchain. The GS backend renders each
// game tick's finished picture into an offscreen image and hands it over (ps2vk_present_picture); at every screen
// refresh this thread copies the newest one onto the swapchain image and presents it. The swapchain runs FIFO with
// one picture queued, so this thread is paced by the screen and the game by its own clock: the game never waits for
// the display, and a picture that came while the thread waited for an image is replaced by the newer one (latency
// does not build up). PS2_PRESENT_LOG=1: once a second, presents, pictures handed over and pictures never shown.

namespace {

struct Presenter {
    std::mutex m;
    std::condition_variable cv;
    bool running = false;
    WGPUSurfaceImpl *surface = nullptr;
    WGPUTextureImpl *latest = nullptr;  // referenced
    std::uint64_t published = 0;
    std::chrono::steady_clock::time_point latest_at{};  // when the latest picture was handed over
    std::uint64_t latest_tick = 0;  // its game tick (PS2_SHOWN_LOG)
    // the screen's timing (present waits): its refresh period and where in it pictures arrive, for the game's clock
    // (ps2vk_display_timing): phase = how far into the refresh interval a picture was handed over, target 40%
    std::atomic<double> period_ms{0.0}, phase_error_ms{0.0};
    std::atomic<int> samples{0};
    std::atomic<std::int64_t> vblank_ns{0};  // when the last present wait returned (the blend clock's refresh grid)
    // in-between pictures (H21, ps2vk_present_blend_picture): pictures of a tick at an alpha below 1, handed over
    // before the tick's own; those of older ticks than the newest are let go when a tick's own picture comes
    struct Extra {
        WGPUTextureImpl *picture;  // referenced
        std::uint64_t tick;
        float alpha;
    };
    std::vector<Extra> extras;
    // (H143) the tick before the newest: its own picture (referenced), shown while a refresh's moment is still in it
    // (two of them: in a heavy race a tick can arrive while the screen is still at the end of the one two back)
    WGPUTextureImpl *before[2] = {};
    std::uint64_t before_tick[2] = {};
    // set once the GS backend asks for in-between alphas (ps2vk_blend_alphas): from then on every refresh is presented,
    // a new picture or not, so the blend clock sees (learns L from) every refresh, not only those after a new tick
    std::atomic<bool> every_refresh{false};
};
// never destroyed: its thread waits on cv for good, and destroying a condition variable with a waiter blocks the program's exit
// (glibc pthread_cond_destroy; a run that ends through exit(), e.g. --frames-dir's one-thread window run, H23)
Presenter &g_presenter = *new Presenter;

constexpr std::size_t kMaxExtras = 12;  // (H143: three ticks' in-betweens on a screen of 4 refreshes a tick)

// The screen's refresh as the window knows it (ps2vk_screen_refresh, host/window.cpp: the display mode's rate;
// PS2_REFRESH_HZ=<Hz> instead): where the period estimate starts (H141). The presenter shows new pictures only, 60 a
// second, so on a 120 Hz screen an estimate that started at 60 Hz stayed there (each 16.7 ms gap "one refresh"), and
// with every refresh presented (blending) each 8.3 ms gap was half a refresh: it started again for ever.
std::atomic<double> g_screen_hz{[] { const char *v = std::getenv("PS2_REFRESH_HZ"); const double hz = v && *v ? std::atof(v) : 0.0; return hz >= 20.0 && hz <= 1000.0 ? hz : 0.0; }()};
double first_period_ms() { const double hz = g_screen_hz.load(); return hz > 0.0 ? 1000.0 / hz : 1000.0 / 60.0; }

// where in a refresh interval pictures should be handed over (0.4: 40 % in); PS2_PHASE_TARGET=<0..1> moves it (H41: to
// see whether the visible repeats follow our presents' place against the compositor's deadline)
const double kPhaseTarget = [] {
    const char *v = std::getenv("PS2_PHASE_TARGET");
    const double t = v && *v ? std::atof(v) : 0.4;
    return t > 0.02 && t < 0.98 ? t : 0.4;
}();

// The blend clock (H18, PRESENTER_DESIGN.md "Blending between ticks" / "Input lag"): which moment each screen refresh
// shows. A refresh displayed at time d shows the moment m = d - L (L: the latency target) and draws the newest tick N
// handed over at alpha = (m - t(N-1)) / (t(N) - t(N-1)), capped to [0, 1] (no extrapolation; 0 is tick N-1's pose, which
// the blending inputs keep). t(): the ticks' moments on the host clock (ps2/tick_clock.hpp: the deadlines clock_pace
// released them at; the hand-over time when there are none).
//
// The latency target L: the 95th percentile of the lead e = d - t(N) seen at each refresh (the newest tick at the time the
// refresh is prepared) over the last 256 refreshes, followed slowly (5% a refresh); PS2_BLEND_LATENCY=<ms> fixes it.
// With L at the high end of the leads, m stays at or below the newest tick, so alpha is rarely capped above:
//   ~60 Hz, locked (clock_pace): e is the same at every refresh, L = e: alpha 1, every refresh is a tick as today, the
//                                lag unchanged.
//   120 Hz:  the refresh right after a tick has e0, the next one e0 + 8.3 ms: L = e0 + 8.3, alphas 0.5 and 1. A tick's
//            movement starts showing one refresh earlier than with the tick simply shown twice (at alpha 0.5, at
//            t(N) + e0 - 8.3 ms) and is complete at the same refresh as before, so the input lag does not grow.
//   144 Hz:  e spreads over [e0, e0 + 9.7 ms] (2.4 refreshes a tick): alphas at even steps of 0.42, same argument.
// On a screen whose refresh is a whole k refreshes per tick (within 0.5%, as clock_pace locks), alpha is snapped to
// multiples of 1/k (the steps are even anyway; the snap takes out the jitter of the prediction, so the k-th refresh is
// the tick itself, bit for bit).
//
// The refresh's display time d: the presenter predicts it after acquiring the swapchain image, from the last present wait
// (the previous picture's vblank) plus whole refresh periods. ps2vk_blend_target hands the tick and alpha of the refresh
// being prepared to the native renderer (presenter thread). PS2_BLEND_LOG=1: a thread evaluates every refresh (the
// presenter's measured grid, or PS2_FAKE_REFRESH=<Hz> to time a 120 / 144 Hz screen on this one) and prints once a second
// the alpha histogram, refreshes per tick, refreshes with no new tick, the capped ones and the prediction's error.
struct BlendClock {
    std::mutex m;
    bool have = false;
    std::uint64_t tick = 0;                          // the newest tick handed over
    std::int64_t tick_ns = 0, previous_ns = 0;        // its moment and its previous tick's (0: unknown)
    double tick_period_ms = 1000.0 / 60.0;            // smoothed, for the snap
    double leads[256] = {};
    unsigned lead_count = 0, lead_next = 0;
    double latency_ms = -1.0;                          // L, negative until the first leads
    // (H143) whole k >= 2 refreshes a tick: the last ticks handed over (newest first) and how long each took from its
    // stamp to its hand-over - a refresh shows the moment d - L in whichever of them holds it (blend_at)
    struct Rec {
        std::uint64_t tick = 0;
        std::int64_t ns = 0, previous_ns = 0;
    } recs[3];
    unsigned rec_count = 0;
    double pipes[128] = {};
    unsigned pipe_count = 0, pipe_next = 0;
    double pipe_latency_ms = -1.0, pipe_smooth_ms = -1.0;
    unsigned older = 0;  // PS2_BLEND_LOG: refreshes that showed a moment of the tick before the newest
    // the refresh the presenter is preparing (ps2vk_blend_target)
    std::uint64_t target_tick = 0;
    float target_alpha = 1.0f;
    bool target_valid = false;
    // PS2_BLEND_LOG
    std::uint64_t last_refresh_tick = ~0ull;
    unsigned histogram[10] = {}, refreshes = 0, new_ticks = 0, no_new_tick = 0, above = 0, below = 0, cut = 0;
    double predict_error_ms = 0.0;
    unsigned predictions = 0;
    // PS2_BLEND_LOG, in-between pictures (H21): refreshes the presenter showed, how many with one, and its alpha's
    // distance from the refresh's target
    unsigned presented = 0, inbetween = 0;
    double inbetween_error = 0.0;
} g_blend;

const double g_fixed_latency_ms = [] { const char *v = std::getenv("PS2_BLEND_LATENCY"); return v && *v && *v != '+' ? std::atof(v) : -1.0; }();
// PS2_BLEND_LATENCY=+<ms>: L = the learned target plus that (a test on a screen of one refresh per tick: the target follows
// how late the pictures come, e.g. with in-between pictures to draw first, and the offset puts the refreshes between ticks)
const double g_latency_offset_ms = [] { const char *v = std::getenv("PS2_BLEND_LATENCY"); return v && *v == '+' ? std::atof(v + 1) : 0.0; }();
// PS2_BLEND_SNAP=0: alphas not snapped to multiples of 1/k on screens of whole k refreshes per tick (with k = 1, 60 Hz, the
// snap leaves only 0 and 1: a test there wants the fractions)
const bool g_blend_snap = [] { const char *v = std::getenv("PS2_BLEND_SNAP"); return !(v && *v == '0'); }();
double latency_target(double learned) { return g_fixed_latency_ms >= 0.0 ? g_fixed_latency_ms : learned < 0.0 ? learned : learned + g_latency_offset_ms; }
const double g_fake_refresh_hz = [] { const char *v = std::getenv("PS2_FAKE_REFRESH"); return v && *v ? std::atof(v) : 0.0; }();
const bool g_blend_log = [] { const char *v = std::getenv("PS2_BLEND_LOG"); return v && *v && *v != '0'; }() || g_fake_refresh_hz > 0.0;

std::int64_t now_ns() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

// a picture of tick `tick` was handed over (ps2vk_present_picture); stamps 0: unknown
void blend_tick(std::uint64_t tick, std::int64_t tick_ns, std::int64_t previous_ns, std::int64_t handed_ns) {
    std::lock_guard<std::mutex> lock(g_blend.m);
    if (!tick_ns) {  // no tick clock: the hand-over times
        previous_ns = g_blend.have && g_blend.tick + 1 == tick ? g_blend.tick_ns : 0;
        tick_ns = handed_ns;
    }
    if (previous_ns) {
        const double interval = static_cast<double>(tick_ns - previous_ns) / 1e6;
        // (H143: up to 100 ms - the estimate starts at 1/60 s and a game at 30 ticks a second is 2.0 x that, on the old limit's edge)
        // (a late tick's interval - a loop over its time in a heavy race - is not the period: once 60 ticks have settled it,
        // only intervals within 10 % move it; before, a few late ticks took the estimate off the whole k and the moments
        // off the 1/k steps for seconds)
        static unsigned settled = 0;
        const bool near = std::fabs(interval - g_blend.tick_period_ms) < 0.1 * g_blend.tick_period_ms;
        static unsigned far = 0;
        if (interval > 0.0 && interval < 100.0 && (settled < 60 || near)) g_blend.tick_period_ms += (interval - g_blend.tick_period_ms) * 0.05, settled += near, far = near ? 0 : far;
        else if (interval > 0.0 && interval < 100.0 && settled >= 60) {
            // (the game really changed its rate - the menus at 60, a race at 30: 30 far intervals in a row start it again)
            if (++far >= 30) {  // (and the latency is learned again: the old rate's hand-over times do not describe the new one)
                settled = 0, far = 0;
                g_blend.tick_period_ms = interval;
                g_blend.pipe_count = g_blend.pipe_next = 0, g_blend.pipe_latency_ms = g_blend.pipe_smooth_ms = -1.0;
            }
        }
    }
    g_blend.have = true;
    g_blend.tick = tick, g_blend.tick_ns = tick_ns, g_blend.previous_ns = previous_ns;
    g_blend.recs[2] = g_blend.recs[1], g_blend.recs[1] = g_blend.recs[0];
    g_blend.recs[0] = {tick, tick_ns, previous_ns};
    g_blend.rec_count = std::min(g_blend.rec_count + 1, 3u);
    const double pipe = static_cast<double>(handed_ns - tick_ns) / 1e6;
    if (pipe > 0.0 && pipe < 250.0) {
        g_blend.pipes[g_blend.pipe_next] = pipe;
        g_blend.pipe_next = (g_blend.pipe_next + 1) % 128;
        g_blend.pipe_count = std::min(g_blend.pipe_count + 1, 128u);
    }
}

// The tick and alpha for a refresh displayed at display_ns, with refreshes of refresh_ms. learn: this is the one
// evaluation of this refresh (it feeds L and the log); the presenter's own evaluation does not learn while the
// PS2_BLEND_LOG thread does it for every refresh.
bool blend_at(std::int64_t display_ns, double refresh_ms, bool learn, std::uint64_t &tick, float &alpha) {
    std::lock_guard<std::mutex> lock(g_blend.m);
    if (!g_blend.have) return false;
    BlendClock &b = g_blend;
    const double lead = static_cast<double>(display_ns - b.tick_ns) / 1e6;
    // (H143: the limit was 4 tick periods - at 60 ticks a second 66.7 ms, and a 4K picture with RT is on the screen 60-75 ms
    // after its tick's stamp: only the few leads under the limit were learned, L sat at ~62 ms below every real lead and
    // every alpha was capped above 1 - H141's "the presenter never picks an in-between")
    if (learn && lead >= 0.0 && lead < std::max(4.0 * b.tick_period_ms, 250.0)) {  // not across a pause or a load
        b.leads[b.lead_next] = lead;
        b.lead_next = (b.lead_next + 1) % 256;
        b.lead_count = std::min(b.lead_count + 1, 256u);
        if (b.lead_count >= 16) {
            double sorted[256];
            std::copy(b.leads, b.leads + b.lead_count, sorted);
            const unsigned k = b.lead_count * 95 / 100;
            std::nth_element(sorted, sorted + k, sorted + b.lead_count);
            b.latency_ms = b.latency_ms < 0.0 ? sorted[k] : b.latency_ms + (sorted[k] - b.latency_ms) * 0.05;
        }
    }
    const double latency = latency_target(b.latency_ms);
    tick = b.tick;
    double raw = 1.0;
    const double interval = static_cast<double>(b.tick_ns - b.previous_ns) / 1e6;
    const bool cut = !b.previous_ns || interval <= 0.0 || interval > 4.0 * b.tick_period_ms || latency < 0.0;
    if (!cut) raw = (static_cast<double>(display_ns - b.previous_ns) / 1e6 - latency) / interval;
    double a = std::clamp(raw, 0.0, 1.0);
    const double per_tick = b.tick_period_ms / refresh_ms, k = std::round(per_tick);
    if (g_blend_snap && k >= 1.0 && std::fabs(per_tick / k - 1.0) < 0.02) a = std::round(a * k) / k;  // whole refreshes a tick
    // (H143) k >= 2 whole refreshes a tick (a 120 Hz screen, the game at 60 or 30): the moment in the tick that holds it.
    // Ticks reach the presenter unevenly (the simulation's and the drawing's time change from tick to tick: 30-60 ms
    // in a 16-car race); with only the newest tick considered, an early tick was shown at alpha 0 - the tick before's
    // picture again - while that tick's own in-betweens for those refreshes lay unused. L here: the 95th percentile of
    // the stamp -> hand-over times, plus the tick's first in-between's place (interval x (1 - 1/k)), plus one refresh
    // (a refresh is prepared one before it shows) and 2 ms; kept on whole refreshes with hysteresis, so the moments
    // stay on the 1/k steps.
    const bool whole = g_blend_snap && k >= 2.0 && std::fabs(per_tick / k - 1.0) < 0.02;
    if (whole && !cut && b.pipe_count >= 8 && g_fixed_latency_ms < 0.0) {
        if (learn || b.pipe_latency_ms < 0.0) {
            double sorted[128];
            std::copy(b.pipes, b.pipes + b.pipe_count, sorted);
            // (PS2_BLEND_PERCENTILE=<50..100>, default 95: a late tick past it shows the tick before once more, then jumps)
            static const unsigned percentile = [] { const char *v = std::getenv("PS2_BLEND_PERCENTILE"); const int p = v && *v ? std::atoi(v) : 95; return static_cast<unsigned>(std::clamp(p, 50, 100)); }();
            const unsigned n95 = std::min(b.pipe_count - 1, b.pipe_count * percentile / 100);
            std::nth_element(sorted, sorted + n95, sorted + b.pipe_count);
            const double want = sorted[n95] + b.tick_period_ms * (1.0 - 1.0 / k) + refresh_ms + 2.0 + g_latency_offset_ms;
            b.pipe_smooth_ms = b.pipe_smooth_ms < 0.0 ? want : b.pipe_smooth_ms + (want - b.pipe_smooth_ms) * 0.02;
            if (b.pipe_latency_ms < 0.0) b.pipe_latency_ms = std::ceil(b.pipe_smooth_ms / refresh_ms) * refresh_ms;
            else if (b.pipe_smooth_ms > b.pipe_latency_ms + 0.3 * refresh_ms) b.pipe_latency_ms += refresh_ms;
            else if (b.pipe_smooth_ms < b.pipe_latency_ms - 1.5 * refresh_ms) b.pipe_latency_ms -= refresh_ms;
        }
        const std::int64_t moment = display_ns - static_cast<std::int64_t>(b.pipe_latency_ms * 1e6);
        unsigned at = 0;  // the newest tick whose interval holds the moment (the oldest kept when it is before them all)
        while (at + 1 < b.rec_count && b.recs[at].previous_ns && moment <= b.recs[at].previous_ns && b.recs[at + 1].ns == b.recs[at].previous_ns) ++at;
        const BlendClock::Rec &r = b.recs[at];
        const double span = static_cast<double>(r.ns - r.previous_ns);
        raw = r.previous_ns && span > 0.0 ? static_cast<double>(moment - r.previous_ns) / span : 1.0;
        a = std::round(std::clamp(raw, 0.0, 1.0) * k) / k;
        tick = r.tick;
        if (a <= 0.0 && at + 1 < b.rec_count && b.recs[at + 1].ns == r.previous_ns) ++at, tick = b.recs[at].tick, a = 1.0;  // (the tick before, itself)
        if (learn && at) ++b.older;
    }
    alpha = static_cast<float>(a);
    if (learn) {
        ++b.refreshes;
        if (b.tick != b.last_refresh_tick) ++b.new_ticks;
        else ++b.no_new_tick;
        b.last_refresh_tick = b.tick;
        if (cut) ++b.cut;
        else if (raw > 1.0) ++b.above;
        else if (raw < 0.0) ++b.below;
        ++b.histogram[std::min(9, static_cast<int>(a * 10.0))];
    }
    return true;
}

// The alphas below 1 that the refreshes showing tick `tick` (moments tick_ns, previous_ns) are expected to draw, ascending
// and distinct, at most max: refreshes on the presenter's grid whose moment (display time - L) falls between the two ticks,
// for as long as the tick is the newest (about a tick period after it is handed over). None until the presenter has timed
// the screen and L is known, or without the previous tick's moment.
int blend_alphas(std::int64_t tick_ns, std::int64_t previous_ns, float *alphas, int max) {
    if (g_presenter.samples.load() < 30 || !g_presenter.vblank_ns.load() || !tick_ns || !previous_ns || tick_ns <= previous_ns) return 0;
    const double refresh_ms = g_presenter.period_ms.load();
    double latency, tick_period_ms;
    {
        std::lock_guard<std::mutex> lock(g_blend.m);
        latency = latency_target(g_blend.latency_ms);
        tick_period_ms = g_blend.tick_period_ms;
    }
    const double interval = static_cast<double>(tick_ns - previous_ns) / 1e6;
    if (latency < 0.0 || refresh_ms <= 0.0 || interval > 4.0 * tick_period_ms) return 0;
    const std::int64_t refresh_ns = static_cast<std::int64_t>(refresh_ms * 1e6), vblank = g_presenter.vblank_ns.load();
    const double per_tick = tick_period_ms / refresh_ms, k = std::round(per_tick);
    const bool snap = g_blend_snap && k >= 1.0 && std::fabs(per_tick / k - 1.0) < 0.02;
    if (snap && k >= 2.0) {  // (H143) every step: which refresh shows which is the presenter's choice, tick by tick
        int n = 0;
        for (int i = 1; i < static_cast<int>(k) && n < max; ++i) alphas[n++] = static_cast<float>(i / k);
        return n;
    }
    // the refreshes from the one after now up to a tick period later (when the next tick takes over)
    const std::int64_t from = now_ns(), to = from + static_cast<std::int64_t>((tick_period_ms + refresh_ms) * 1e6);
    int n = 0;
    for (std::int64_t d = vblank + ((from - vblank) / refresh_ns + 1) * refresh_ns; d <= to && n < max; d += refresh_ns) {
        double a = std::clamp((static_cast<double>(d - previous_ns) / 1e6 - latency) / interval, 0.0, 1.0);
        if (snap) a = std::round(a * k) / k;
        if (a >= 1.0) continue;
        const float f = static_cast<float>(a);
        if (std::find(alphas, alphas + n, f) == alphas + n) alphas[n++] = f;
    }
    std::sort(alphas, alphas + n);
    return n;
}

// PS2_BLEND_LOG=1: every refresh evaluated as the presenter would (at its vblank it prepares the picture for the next
// one), on the presenter's measured grid or PS2_FAKE_REFRESH's; the line once a second
void blend_log_loop() {
    using Clock = std::chrono::steady_clock;
    const double fake_ms = g_fake_refresh_hz > 0.0 ? 1000.0 / g_fake_refresh_hz : 0.0;
    std::int64_t fake_base = now_ns();
    auto since = Clock::now();
    for (;;) {
        const std::int64_t vblank = g_presenter.vblank_ns.load();
        const bool measured = !fake_ms && vblank && g_presenter.samples.load() >= 30;
        const double period_ms = fake_ms ? fake_ms : measured ? g_presenter.period_ms.load() : 1000.0 / 60.0;
        const std::int64_t base = measured ? vblank : fake_base, period = static_cast<std::int64_t>(period_ms * 1e6);
        const std::int64_t now = now_ns();
        const std::int64_t next = base + ((now - base) / period + 1) * period;  // the next vblank
        if (!measured) fake_base = next;
        std::this_thread::sleep_for(std::chrono::nanoseconds(next - now));
        std::uint64_t tick = 0;
        float alpha = 1.0f;
        blend_at(next + period, period_ms, true, tick, alpha);
        if (Clock::now() - since < std::chrono::seconds(1)) continue;
        const double seconds = std::chrono::duration<double>(Clock::now() - since).count();
        since = Clock::now();
        std::lock_guard<std::mutex> lock(g_blend.m);
        BlendClock &b = g_blend;
        char bins[128];
        int at = 0;
        for (unsigned i = 0; i < 10; ++i) at += std::snprintf(bins + at, sizeof bins - at, "%s%u", i ? " " : "", b.histogram[i]);
        std::fprintf(stderr,
                     "[blend] %.1f refreshes/s (%s %.3f ms), %.1f new ticks/s (tick period %.3f ms): %.2f refreshes per tick, %u with no new tick; latency target %.2f ms%s; "
                     "alpha capped above 1: %u, below 0: %u, no previous tick: %u; alpha histogram 0.0-0.1 .. 0.9-1.0: %s; presenter display-time prediction off by %.2f ms on average; "
                     "in-between pictures: %u of %u presents (alpha off by %.3f on average)\n",
                     b.refreshes / seconds, fake_ms ? "fake" : measured ? "screen" : "assumed", period_ms, b.new_ticks / seconds, b.tick_period_ms,
                     b.new_ticks ? static_cast<double>(b.refreshes) / b.new_ticks : 0.0, b.no_new_tick, latency_target(b.latency_ms),
                     g_fixed_latency_ms >= 0.0 ? " (fixed)" : g_latency_offset_ms != 0.0 ? " (learned + offset)" : "", b.above, b.below, b.cut, bins, b.predictions ? b.predict_error_ms / b.predictions : 0.0, b.inbetween, b.presented,
                     b.inbetween ? b.inbetween_error / b.inbetween : 0.0);
        for (auto &h : b.histogram) h = 0;
        b.refreshes = b.new_ticks = b.no_new_tick = b.above = b.below = b.cut = b.predictions = 0;
        b.predict_error_ms = 0.0;
        if (b.pipe_latency_ms >= 0.0)
            std::fprintf(stderr, "[blend] whole refreshes a tick: L %.2f ms (stamp -> hand-over p95 + first step + a refresh: %.2f), %u refreshes showed a moment of the tick before the newest\n",
                         b.pipe_latency_ms, b.pipe_smooth_ms, b.older);
        b.older = 0;
        b.presented = b.inbetween = 0;
        b.inbetween_error = 0.0;
    }
}

// The swapchain made again with the surface's last configuration (wgpuSurfaceConfigure takes the surface's current
// extent), by the presenter itself when an acquire says SUBOPTIMAL or OUT_OF_DATE (H25: fullscreen at 9x6 kept answering
// SUBOPTIMAL after a 0.8 s wait in vkAcquireNextImageKHR, and nothing recreated it). At most twice a second.
void recreate_swapchain(WGPUSurfaceImpl *s, const char *why) {
    static std::chrono::steady_clock::time_point last{};
    const auto now = std::chrono::steady_clock::now();
    if (!s->configured || (last != std::chrono::steady_clock::time_point{} && now - last < std::chrono::milliseconds(500))) return;
    last = now;
    const std::uint32_t w = s->width, h = s->height;
    WGPUSurfaceConfigurationExtras extras{};
    extras.chain.sType = static_cast<WGPUSType>(WGPUSType_SurfaceConfigurationExtras);
    extras.desiredMaximumFrameLatency = s->config_latency;
    WGPUSurfaceConfiguration config = WGPU_SURFACE_CONFIGURATION_INIT;
    config.nextInChain = &extras.chain;
    config.format = s->config_format;
    config.width = s->config_width, config.height = s->config_height;
    config.presentMode = s->config_mode;
    wgpuSurfaceConfigure(s, &config);
    static const bool log = std::getenv("PS2_PRESENT_LOG") != nullptr;
    if (log)
        std::fprintf(stderr, "[presenter] swapchain made again (%s): %ux%u -> %ux%u, configured %ux%u\n", why, w, h, s->width, s->height, s->config_width, s->config_height);
}

// PS2_REPEAT_LOG=1 (H41): which side is late when the screen shows a picture again. Each present's own times (picture
// handed over, presenter woke, image acquired, blit submitted, vkQueuePresentKHR returned, present wait returned: on
// Wayland the wait returns within 0.1 ms of the compositor's presentation time, so it stands for the first pixel out) and,
// with PS2_REPEAT_LOG=2, VK_EXT_present_timing's stage times too (GPU done with the blit, buffer taken by the compositor,
// first pixel out; but on mutter it changes the pacing: every present a refresh late).
// At a repeat (the present wait came 2+ refreshes after the previous one) the 6 presents before it and the 3 after are
// printed, in ms from the last on-time present's first pixel out (or its present wait, without stage times). Once a
// second: where in the refresh we present, and how long the compositor takes from our present to taking the buffer and
// to its first pixel out (min / mean / max), so a slow slide towards the compositor's deadline shows.
namespace repeat_log {

const bool on = [] { const char *v = std::getenv("PS2_REPEAT_LOG"); return v && (*v == '1' || *v == '2'); }();

std::int64_t ns(std::chrono::steady_clock::time_point t) { return std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()).count(); }

enum Stage { kGpuDone, kDequeued, kPixelOut, kVisible, kStages };

struct Record {
    std::uint64_t id = 0;
    std::int64_t handed = 0, woke = 0, acquired = 0, submitted = 0, presented = 0, waited = 0;  // steady clock ns (0: none)
    double gpu_wait_ms = 0, acquire_ms = 0;
    int refreshes = 0;   // refreshes since the previous present wait (0: unknown)
    int wait = 0;        // the present wait: 0 shown, 1 timed out, 2 no present timing / error
    unsigned skipped = 0;
    std::int64_t stage[kStages] = {};  // in the swapchain's time domain (0: not reported)
    bool complete = false;
};

constexpr std::uint64_t kRing = 256;
Record ring[kRing];
std::vector<std::uint64_t> pending;  // repeats waiting for the presents after them
std::uint64_t newest = 0;
bool our_clock = false;  // stage times on CLOCK_MONOTONIC = steady_clock

Record &at(std::uint64_t id) { return ring[id % kRing]; }

// the compositor's times of the presents done so far (after each present wait; also keeps the driver's queue from filling)
void collect(WGPUSurfaceImpl *s) {
    if (!s->stage_timing) return;
    our_clock = s->time_domain == VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR;
    for (int round = 0; round < 4; ++round) {
        VkPastPresentationTimingEXT t[32];
        VkPresentStageTimeEXT st[32][kStages];
        for (int i = 0; i < 32; ++i) {
            t[i] = VkPastPresentationTimingEXT{VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_EXT};
            t[i].presentStageCount = kStages, t[i].pPresentStages = st[i];
        }
        VkPastPresentationTimingPropertiesEXT props{VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_PROPERTIES_EXT};
        props.presentationTimingCount = 32, props.pPresentationTimings = t;
        VkPastPresentationTimingInfoEXT info{VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_INFO_EXT};
        info.swapchain = s->swapchain;
        const VkResult r = g.get_past_timing(g.dev, &info, &props);
        if (r != VK_SUCCESS && r != VK_INCOMPLETE) {
            static int errors = 0;
            if (errors++ < 5) std::fprintf(stderr, "[repeat] vkGetPastPresentationTimingEXT: %d\n", static_cast<int>(r));
            return;
        }
        for (std::uint32_t i = 0; i < props.presentationTimingCount; ++i) {
            Record &rec = at(t[i].presentId);
            if (rec.id != t[i].presentId) continue;
            for (std::uint32_t k = 0; k < t[i].presentStageCount; ++k)
                for (int b = 0; b < kStages; ++b)
                    if (t[i].pPresentStages[k].stage == (1u << b)) rec.stage[b] = static_cast<std::int64_t>(t[i].pPresentStages[k].time);
            rec.complete = rec.complete || t[i].reportComplete;
        }
        if (r != VK_INCOMPLETE) return;
    }
}

void print_row(const Record &r, std::int64_t base_ours, std::int64_t base_stage, bool is_repeat) {
    const auto ms = [](std::int64_t t, std::int64_t base) { return t ? static_cast<double>(t - base) / 1e6 : NAN; };
    std::fprintf(stderr, "[repeat]   #%llu%s: handed %+.2f, woke %+.2f, acquired %+.2f (GPU slot %.2f, vkAcquire %.2f), submitted %+.2f, presented %+.2f | "
                         "blit done %+.2f, taken %+.2f, first pixel out %+.2f, visible %+.2f | present wait %+.2f (%s, %d refreshes)%s%s\n",
                 static_cast<unsigned long long>(r.id), is_repeat ? " REPEAT" : "", ms(r.handed, base_ours), ms(r.woke, base_ours), ms(r.acquired, base_ours), r.gpu_wait_ms,
                 r.acquire_ms, ms(r.submitted, base_ours), ms(r.presented, base_ours), ms(r.stage[kGpuDone], base_stage), ms(r.stage[kDequeued], base_stage),
                 ms(r.stage[kPixelOut], base_stage), ms(r.stage[kVisible], base_stage), ms(r.waited, base_ours),
                 r.wait == 0 ? "shown" : r.wait == 1 ? "timed out" : "no wait", r.refreshes, r.skipped ? ", pictures skipped" : "", r.complete ? "" : ", stages incomplete");
}

void dump(std::uint64_t p) {
    const std::uint64_t first = p > 6 ? p - 6 : 1;
    const Record &base = at(p - 1);
    // the base: the last on-time present's first pixel out (on our clock when the stage times are; else its present wait)
    const std::int64_t base_stage = base.id == p - 1 && base.stage[kPixelOut] ? base.stage[kPixelOut] : 0;
    const std::int64_t base_ours = our_clock && base_stage ? base_stage : base.id == p - 1 ? base.waited : 0;
    const Record &rp = at(p);
    std::fprintf(stderr, "[repeat] present #%llu shown after %d refreshes; ms from #%llu's %s%s:\n", static_cast<unsigned long long>(p), rp.refreshes,
                 static_cast<unsigned long long>(p - 1), base_stage && our_clock ? "first pixel out" : "present wait",
                 base_stage && !our_clock ? " (stage times from its first pixel out, on their own clock)" : "");
    for (std::uint64_t i = first; i <= p + 3 && i <= newest; ++i)
        if (at(i).id == i) print_row(at(i), base_ours, base_stage ? base_stage : base_ours, i == p);
}

// after each present wait: the present's record is complete on our side
void presented(const Record &r) {
    at(r.id) = r;
    newest = r.id;
    static auto since = std::chrono::steady_clock::now();
    static int dumps = 0;
    if ((r.refreshes >= 2 || r.wait == 1) && dumps < 40 && newest > 8) pending.push_back(r.id), ++dumps;  // (H130: a present never reported too)
    for (std::size_t i = 0; i < pending.size();) {
        const std::uint64_t p = pending[i];
        if (newest >= p + 12 || (newest >= p + 4 && at(p + 3).id == p + 3 && (at(p + 3).complete || at(p + 3).stage[kPixelOut]))) {
            dump(p);
            pending.erase(pending.begin() + static_cast<std::ptrdiff_t>(i));
        } else {
            ++i;
        }
    }
    // the once-a-second line, from presents whose stage times are in (a few presents behind)
    static double in_min = 1e9, in_max = -1e9, in_sum = 0, take_min = NAN, take_max = NAN, take_sum = 0, out_min = 1e9, out_max = -1e9, out_sum = 0, gpu_max = NAN;
    static double period_sum = 0;
    static int n = 0, periods = 0, repeats = 0, late = 0;
    const std::uint64_t k = r.id > 4 ? r.id - 4 : 0;  // a present 4 back: its stages are in by now
    const Record &a = at(k), &prev = at(k - 1);
    // first pixel out: the stage time when it is on our clock, else the present wait's return
    const auto pixel_out = [](const Record &x) { return our_clock && x.stage[kPixelOut] ? x.stage[kPixelOut] : x.waited; };
    if (k > 1 && a.id == k && prev.id == k - 1 && pixel_out(a) && pixel_out(prev) && a.presented) {
        const double refresh = static_cast<double>(pixel_out(a) - pixel_out(prev)) / 1e6;
        const double into = static_cast<double>(a.presented - pixel_out(prev)) / 1e6;  // our present, after the previous pixel out
        in_min = std::min(in_min, into), in_max = std::max(in_max, into), in_sum += into;
        if (our_clock && a.stage[kDequeued]) {
            const double take = static_cast<double>(a.stage[kDequeued] - a.presented) / 1e6;
            take_min = std::isnan(take_min) ? take : std::min(take_min, take), take_max = std::isnan(take_max) ? take : std::max(take_max, take), take_sum += take;
        }
        const double out = static_cast<double>(pixel_out(a) - a.presented) / 1e6;
        out_min = std::min(out_min, out), out_max = std::max(out_max, out), out_sum += out;
        if (our_clock && a.stage[kGpuDone]) gpu_max = std::fmax(gpu_max, static_cast<double>(a.stage[kGpuDone] - a.presented) / 1e6);
        ++n;
        if (refresh < 25.0) period_sum += refresh, ++periods;
        else ++repeats, late += out > 25.0;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - since >= std::chrono::seconds(1)) {
        if (n)
            std::fprintf(stderr, "[repeat] second: %d presents, refresh %.5f ms (first pixel out to first pixel out), %d repeats (%d with our present > 25 ms before its pixel out); "
                                 "present after the previous pixel out %.2f / %.2f / %.2f ms; present -> taken %.2f / %.2f / %.2f; present -> pixel out %.2f / %.2f / %.2f; "
                                 "present -> blit done max %.2f (pixel out: %s)\n",
                         n, periods ? period_sum / periods : 0.0, repeats, late, in_min, in_sum / n, in_max, take_min, take_sum / n, take_max, out_min, out_sum / n, out_max, gpu_max, our_clock ? "present timing" : "present wait");
        in_min = out_min = 1e9, in_max = out_max = -1e9, take_min = take_max = gpu_max = NAN, in_sum = take_sum = out_sum = period_sum = 0;
        n = periods = repeats = late = 0;
        since = now;
    }
}

}  // namespace repeat_log

void presenter_loop() {
    static const bool log = std::getenv("PS2_PRESENT_LOG") != nullptr;
    static const std::int64_t present_delay_ns = [] { const char *v = std::getenv("PS2_PRESENT_DELAY_MS"); return v && *v ? static_cast<std::int64_t>(std::atof(v) * 1e6) : 0; }();
    std::uint64_t shown = 0, presents = 0, handed = 0, unseen = 0;
    double acquire_ms = 0.0, submit_wait_ms = 0.0;
    unsigned wait_timeouts = 0;
    auto since = std::chrono::steady_clock::now();
    bool blending = false;  // the last refresh showed an in-between picture: present the next refresh too, new tick or not
    bool failed = false;    // the last acquire failed: wait for a new picture (no presenting every refresh meanwhile)
    std::int64_t slot_last_ns = 0;       // PS2_PRESENT_SLOT: when the newest tick shown came on the screen,
    std::uint64_t slot_last_tick = 0;    // which tick that was,
    unsigned slot_held = 0;              // and the pictures held for their slot (the once-a-second line)
    // PS2_PRESENT_EVERY_REFRESH=1 (H141, a test): every refresh presented, a new picture or not, without blending
    if (const char *v = std::getenv("PS2_PRESENT_EVERY_REFRESH"); v && *v == '1') g_presenter.every_refresh.store(true);
    for (;;) {
        WGPUSurfaceImpl *s = nullptr;
        {
            std::unique_lock<std::mutex> lock(g_presenter.m);
            g_presenter.cv.wait(lock, [&] { return g_presenter.published != shown || ((blending || g_presenter.every_refresh.load()) && !failed); });
            s = g_presenter.surface;
        }
        // PS2_PRESENT_SLOT=1 (the lead's microstutter, 2026-12-14): a new picture is held to its slot, a tick's worth of
        // refreshes after the tick before it came on the screen. The pictures are handed over 13 - 26 ms apart (the render
        // thread's and the GPU's time differ a picture), so on a 120 Hz screen one that misses its refresh by a little is
        // shown a refresh late and the next, on time, one refresh after it: 3 then 1 instead of 2 and 2 (30 % of the
        // ticks in a replay of the lead's Palm City drive). Held, the late one moves the slots after it instead (up to a
        // refresh more from the game to the screen); with two pictures waiting the newest goes out as before.
        // (a live switch: the flight recorder may try it while the game runs, ps2/flight.hpp's pokes)
        static ps2::flight::Switch &slot_switch = ps2::flight::live_switch("PS2_PRESENT_SLOT", "presenter", [] { const char *v = std::getenv("PS2_PRESENT_SLOT"); return v && *v == '1'; }() ? 1 : 0, -1);
        const bool slot_on = slot_switch.value.load(std::memory_order_relaxed) == 1;
        bool slot_was_held = false;
        if (slot_on && s && s->timing && slot_last_ns && g_presenter.samples.load() >= 30) {
            const double period = g_presenter.period_ms.load();
            double tick_ms = 1000.0 / 60.0;
            {
                std::lock_guard<std::mutex> lock(g_blend.m);
                tick_ms = g_blend.tick_period_ms;
            }
            const double k = std::round(tick_ms / period);
            const std::int64_t r_ns = static_cast<std::int64_t>(period * 1e6), vblank = g_presenter.vblank_ns.load(), soon = now_ns() + 500'000;
            if (k >= 2 && r_ns > 0 && vblank && soon - vblank < 4 * r_ns) {
                const std::int64_t display = vblank + ((soon - vblank) / r_ns + 1) * r_ns;       // where a present made now lands
                const std::int64_t slot = slot_last_ns + static_cast<std::int64_t>(k) * r_ns;  // where this tick belongs
                std::unique_lock<std::mutex> lock(g_presenter.m);
                if (g_presenter.published == shown + 1 && g_presenter.latest_tick > slot_last_tick && slot - display > r_ns / 2 && slot - display < 3 * r_ns) {
                    // presented just after the refresh before the slot's (the compositor has taken that one's buffer by then)
                    const auto until = std::chrono::steady_clock::now() + std::chrono::nanoseconds(slot - r_ns + 300'000 - now_ns());
                    g_presenter.cv.wait_until(lock, until, [&] { return g_presenter.published > shown + 1; });
                    ++slot_held;
                    slot_was_held = g_presenter.published == shown + 1;
                }
            }
        }
        const auto t_woke = std::chrono::steady_clock::now();
        std::lock_guard<std::recursive_mutex> surface_lock(s->lock);
        const auto t0 = std::chrono::steady_clock::now();
        WGPUSurfaceTexture st{};
        wgpuSurfaceGetCurrentTexture(s, &st);  // FIFO: waits for an image, i.e. for the screen
#ifdef __APPLE__
        // MoltenVK's acquire does not wait: the wait for the screen's image (nextDrawable) came in the submit below, under the queue's lock, and
        // the drawing thread stood at that lock 6.3 ms of every frame (the flight recorder on the lead's Mac, 2026-12-19). Asking for the image's
        // texture waits here. PS2_MAC_EARLY_DRAWABLE=0: as before.
        static const bool early_drawable = [] { const char *v = std::getenv("PS2_MAC_EARLY_DRAWABLE"); return !(v && *v == '0'); }();
        if (early_drawable && g.export_metal && st.texture &&
            (st.status == WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal || st.status == WGPUSurfaceGetCurrentTextureStatus_SuccessSuboptimal)) {
            VkExportMetalTextureInfoEXT texture{VK_STRUCTURE_TYPE_EXPORT_METAL_TEXTURE_INFO_EXT};
            texture.image = st.texture->image, texture.plane = VK_IMAGE_ASPECT_COLOR_BIT;
            VkExportMetalObjectsInfoEXT objects{VK_STRUCTURE_TYPE_EXPORT_METAL_OBJECTS_INFO_EXT, &texture};
            g.export_metal(g.dev, &objects);
        }
#endif
        const auto t_acquired = std::chrono::steady_clock::now();
        acquire_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        if (st.status != WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal && st.status != WGPUSurfaceGetCurrentTextureStatus_SuccessSuboptimal) {
            if (st.texture) release(st.texture);
            if (st.status == WGPUSurfaceGetCurrentTextureStatus_Outdated) recreate_swapchain(s, "out of date");
            std::lock_guard<std::mutex> lock(g_presenter.m);
            shown = g_presenter.published;  // try again with the next picture (the window thread reconfigures)
            failed = true, blending = false;
            continue;
        }
        // PS2_PRESENT_DELAY_MS=<ms> (H41 test): present that long after the previous picture was shown, not right away. We
        // present ~0.2 ms after the present wait returns, i.e. right after mutter's presentation event; if mutter starts its
        // next frame at about that moment (its frame clock's own schedule), the commit races it and loses now and then
        if (present_delay_ns > 0) {
            const std::int64_t last = g_presenter.vblank_ns.load(), until = last + present_delay_ns, now = now_ns();
            if (last && until > now && until - now < 34'000'000) std::this_thread::sleep_for(std::chrono::nanoseconds(until - now));
        }
        // the newest picture now: one may have come while waiting for the image
        float shown_alpha_row = 1.0f;  // (PS2_SHOWN_LOG's alpha column)
        std::uint64_t shown_tick_row = 0;  // (its frame column when the tick before the newest is shown)
        WGPUTextureImpl *picture = nullptr;
        std::uint64_t seq = 0, picture_tick = 0;
        std::chrono::steady_clock::time_point handed_at{};
        {
            std::lock_guard<std::mutex> lock(g_presenter.m);
            picture = g_presenter.latest;
            seq = g_presenter.published;
            handed_at = g_presenter.latest_at;
            picture_tick = g_presenter.latest_tick;
            add_ref(picture);
        }
        failed = false;
        handed += seq - shown;
        unseen += seq != shown ? seq - shown - 1 : 0;
        const unsigned skipped = seq != shown ? static_cast<unsigned>(seq - shown - 1) : 0;
        // the blend clock: when this refresh will be on the screen (the next vblank after the copy: nothing else is queued,
        // the previous present was waited for), and the tick / alpha it shows (ps2vk_blend_target)
        const double refresh_ms = g_presenter.samples.load() >= 30 ? g_presenter.period_ms.load() : first_period_ms();
        const std::int64_t refresh_ns = static_cast<std::int64_t>(refresh_ms * 1e6), vblank = g_presenter.vblank_ns.load(), soon = now_ns() + 500'000;
        const std::int64_t display_ns = vblank && soon - vblank < 4 * refresh_ns ? vblank + ((soon - vblank) / refresh_ns + 1) * refresh_ns : soon + refresh_ns;
        {
            std::uint64_t tick = 0;
            float alpha = 1.0f;
            const bool valid = blend_at(display_ns, refresh_ms, !g_blend_log, tick, alpha);
            {
                std::lock_guard<std::mutex> lock(g_blend.m);
                g_blend.target_valid = valid, g_blend.target_tick = tick, g_blend.target_alpha = alpha;
            }
            // the picture for it: the target tick's in-between picture whose alpha is nearest, if nearer than the tick's
            // own (alpha 1); never another tick's
            blending = false;
            float shown_alpha = 1.0f;
            shown_alpha_row = 1.0f;
            // (PS2_PRESENT_SLOT: the newest picture always - with ray tracing off, the pictures early, the tick before
            // the newest was picked for 111 + 437 of 1,929 presents and 43 % of the ticks came unevenly)
            if (valid && !slot_on) {
                std::lock_guard<std::mutex> lock(g_presenter.m);
                const Presenter::Extra *best = nullptr;
                for (const auto &e : g_presenter.extras)
                    if (e.tick == tick && std::fabs(e.alpha - alpha) < std::fabs((best ? best->alpha : 1.0f) - alpha)) best = &e;
                // (H143) a moment of the tick before the newest: its in-between, or its own picture
                WGPUTextureImpl *own = nullptr;
                for (int i = 0; i < 2; ++i)
                    if (g_presenter.before[i] && tick == g_presenter.before_tick[i]) own = g_presenter.before[i];
                const bool older = seq == g_presenter.published && tick != picture_tick && own;
                if (best && seq == g_presenter.published && (tick == picture_tick || older)) {  // (and the tick's own picture is still the one taken above)
                    add_ref(best->picture);
                    release(picture);
                    picture = best->picture;
                    shown_alpha = best->alpha;
                    shown_alpha_row = best->alpha;
                    blending = true;
                } else if (older) {
                    add_ref(own);
                    release(picture);
                    picture = own;
                    blending = true;  // (not the newest tick's own picture: the next refresh goes on from here)
                }
                if (older) shown_tick_row = tick;
            }
            if (g_blend_log) {
                std::lock_guard<std::mutex> lock(g_blend.m);
                ++g_blend.presented;
                if (blending) ++g_blend.inbetween, g_blend.inbetween_error += std::fabs(shown_alpha - alpha);
            }
        }
        const auto t_blended = std::chrono::steady_clock::now();
        WGPUTextureImpl *target = st.texture;
        CmdPool *pool = thread_pool();
        VkCommandBuffer cb = begin_commands(pool);
        full_barrier(cb);  // after the submit that rendered the picture
        image_barrier(cb, target->image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                      VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, 0, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkImageBlit region{};
        region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.srcOffsets[1] = {static_cast<std::int32_t>(picture->width), static_cast<std::int32_t>(picture->height), 1};
        region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.dstOffsets[1] = {static_cast<std::int32_t>(target->width), static_cast<std::int32_t>(target->height), 1};
        vkCmdBlitImage(cb, picture->image, VK_IMAGE_LAYOUT_GENERAL, target->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region, VK_FILTER_LINEAR);
        image_barrier(cb, target->image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                      VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_NONE, 0);
        vkEndCommandBuffer(cb);
        auto *b = new WGPUCommandBufferImpl;
        b->pool = pool, b->cb = cb, b->surface = s;
        b->refs = {picture, target};  // both kept until the copy is done (the references taken above)
        const auto t_lock = std::chrono::steady_clock::now();
        {
            std::lock_guard<std::mutex> lock(q.m);
            const auto t_locked = std::chrono::steady_clock::now();
            submit_wait_ms = std::chrono::duration<double, std::milli>(t_locked - t_lock).count();
            WGPUCommandBufferImpl *list[1] = {b};
            submit_locked(1, list);
        }
        release(b);
        const auto t_submitted = std::chrono::steady_clock::now();
        wgpuSurfacePresent(s);
        const auto t_presented = std::chrono::steady_clock::now();
        const bool suboptimal = st.status == WGPUSurfaceGetCurrentTextureStatus_SuccessSuboptimal;  // shown, then made again (below)
        const char kind = seq != shown ? 'n' : blending ? 'b' : 'r';  // (PS2_SHOWN_LOG, below)
        shown = seq;
        ++presents;
        VkResult waited = VK_NOT_READY;
        int repeat_refreshes = 0;  // PS2_REPEAT_LOG: refreshes since the previous present wait
        // PS2_SHOWN_LOG=<file> (H125 step 0, the lead's 1 % / 0.1 % lows of the pictures on screen): one line per present - the
        // picture's number, its game tick, n (a new picture) / b (an in-between picture) / r (the same picture again), the moment
        // it was on the screen in ms since the first (the present's return when the screen gives no timing: the last column 0).
        // The Rust presenter (H42) writes the same (native/rust_assets/src/present.rs).
        // H130: a present whose wait gave way to a newer picture (below) is written when the screen reports it during the next
        // present's wait (ShownRow, `left`), so its line has the real moment too.
        static std::FILE *const shown_log = [] {
            const char *path = std::getenv("PS2_SHOWN_LOG");
            std::FILE *f = path && *path ? std::fopen(path, "w") : nullptr;
            if (f) std::fprintf(f, "picture frame kind shown_ms timed alpha\n");
            return f;
        }();
        struct ShownRow {
            std::uint64_t id = 0, seq = 0, tick = 0;
            char kind = 'n';
            float alpha = 1.0f;  // (H143) the moment shown: below 1 an in-between picture of `tick`
            std::chrono::steady_clock::time_point presented{};
        };
        static std::deque<ShownRow> left;  // presented, their waits left early: not written yet (oldest first; while the GPU is the
                                           // slower one a report comes up to two presents later)
        const auto shown_row = [](const ShownRow &r, std::chrono::steady_clock::time_point at, bool timed) {
            // the flight recorder's present channel (ps2/flight.hpp): the moment on the screen, the picture, its kind
            if (ps2::flight::on())
                ps2::flight::note_at(std::chrono::duration_cast<std::chrono::nanoseconds>(at.time_since_epoch()).count(), ps2::flight::kPresent,
                                     static_cast<double>(r.seq), r.kind == 'n' ? 0.0 : r.kind == 'b' ? 1.0 : 2.0, timed ? "timed" : "returned");
            if (!shown_log) return;
            static const auto start = std::chrono::steady_clock::now();
            static unsigned lines = 0;
            std::fprintf(shown_log, "%llu %llu %c %.3f %d %.2f\n", static_cast<unsigned long long>(r.seq), static_cast<unsigned long long>(r.tick), r.kind,
                         std::chrono::duration<double, std::milli>(at - start).count(), timed ? 1 : 0, static_cast<double>(r.alpha));
            if (++lines % 60 == 0) std::fflush(shown_log);
        };
        bool gave_way = false;
        std::chrono::steady_clock::time_point left_shown{};  // `left` was on the screen at (the hitch count below: not a repeat)
        // the moment it is on the screen: the refresh period and the phase the picture came in at. The wait is short (two
        // refresh periods, PS2_PRESENT_WAIT_MS=<ms>): a late or lost present signal must not hold this thread (H25: at
        // 100 ms a time-out each present gave ~12 presents a second while the game ran on time)
        if (s->timing) {
            static const double wait_ms = [] { const char *v = std::getenv("PS2_PRESENT_WAIT_MS"); return v && *v ? std::atof(v) : 0.0; }();
            const double limit_ms = wait_ms > 0.0 ? wait_ms : std::max(33.4, 2.0 * refresh_ms);  // (H141: two ticks' worth on a faster screen too - 20 ms there ended before a picture shown 18 ms after its hand-over)
            VkPresentWait2InfoKHR wi{VK_STRUCTURE_TYPE_PRESENT_WAIT_2_INFO_KHR};
            wi.presentId = s->present_id;
            // H130: in slices, and no longer than one refresh (+ 1 ms) once a newer picture is waiting. While the GPU is the
            // slower one (a picture every ~18 ms on a 16.7 ms screen) the blit waits for its picture on the GPU, the picture
            // misses the first refresh, and waiting on for it to be shown held the next picture back until it missed its
            // refresh too: 2 of every 3 pictures on the screen (the lead's 4K drive, the present wait at its limit every other
            // present). The screen takes the presents in order (FIFO), so the next one can go in behind it.
            // PS2_PRESENT_WAIT_EARLY=0: the whole wait as before.
            static ps2::flight::Switch &early_switch = ps2::flight::live_switch("PS2_PRESENT_WAIT_EARLY", "presenter", [] { const char *v = std::getenv("PS2_PRESENT_WAIT_EARLY"); return !(v && *v == '0'); }() ? 1 : 0, -1);
            const bool early = early_switch.value.load(std::memory_order_relaxed) == 1;
            const auto wait_from = std::chrono::steady_clock::now();
            for (;;) {
                const double elapsed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - wait_from).count();
                if (elapsed_ms >= limit_ms) break;
                if (early && elapsed_ms >= refresh_ms + 1.0) {
                    std::lock_guard<std::mutex> lock(g_presenter.m);
                    if (g_presenter.published != seq) {
                        gave_way = true;
                        break;
                    }
                }
                wi.timeout = static_cast<std::uint64_t>(std::min(limit_ms - elapsed_ms, early ? 2.0 : limit_ms) * 1e6);
                if (!left.empty()) {  // the presents before this one first (the screen shows them in order)
                    wi.presentId = left.front().id;
                    const VkResult r = g.wait_for_present(g.dev, s->swapchain, &wi);
                    wi.presentId = s->present_id;
                    if (r == VK_TIMEOUT) continue;
                    shown_row(left.front(), r == VK_SUCCESS ? std::chrono::steady_clock::now() : left.front().presented, r == VK_SUCCESS);
                    if (r == VK_SUCCESS) left_shown = std::chrono::steady_clock::now();
                    left.pop_front();
                    continue;
                }
                waited = g.wait_for_present(g.dev, s->swapchain, &wi);
                if (waited != VK_TIMEOUT) break;
            }
            if (waited == VK_NOT_READY) waited = VK_TIMEOUT;
            if (waited == VK_TIMEOUT) ++wait_timeouts;
            // PS2_PRESENT_SLOT_LOG=1: one line a present (ms on the steady clock): the picture's hand-over, the present, the
            // screen's report (0: none), whether it was held and how many pictures came since the one before
            static const bool slot_log = [] { const char *v = std::getenv("PS2_PRESENT_SLOT_LOG"); return v && *v == '1'; }();
            if (slot_log) {
                const auto ms_of = [](std::chrono::steady_clock::time_point t) { return std::chrono::duration<double, std::milli>(t.time_since_epoch()).count(); };
                std::fprintf(stderr, "[slot] tick %llu kind %c handed %.2f presented %.2f shown %.2f held %d skipped %u\n", static_cast<unsigned long long>(shown_tick_row ? shown_tick_row : picture_tick), kind,
                             ms_of(handed_at), ms_of(t_presented), waited == VK_SUCCESS ? ms_of(std::chrono::steady_clock::now()) : 0.0, slot_was_held ? 1 : 0, skipped);
            }
            // (PS2_PRESENT_SLOT) a tick not shown before: its moment on the screen. With no report (the wait left early for
            // a newer picture, or timed out) it is not on the screen yet: the next refresh from now at the earliest
            if (const std::uint64_t t = shown_tick_row ? shown_tick_row : picture_tick; t > slot_last_tick || !slot_last_ns) {
                slot_last_tick = t;
                const std::int64_t at = now_ns();
                slot_last_ns = waited == VK_SUCCESS || slot_was_held ? (waited == VK_SUCCESS ? at : display_ns)  // (held: presented right after a refresh, on the screen at the next)
                               : vblank && refresh_ns > 0 && at - vblank < 8 * refresh_ns ? std::max(display_ns, vblank + ((at - vblank) / refresh_ns + 1) * refresh_ns) : display_ns;
            }
            if (waited == VK_SUCCESS) {
                // the period: all the time since timing began over all the refreshes counted in it (each wake-up is late
                // by a varying amount, but that does not add up); a gap that is not a whole number of refreshes starts again
                static std::chrono::steady_clock::time_point first_shown{}, last_shown{};
                static double refreshes = 0.0, period = first_period_ms();
                const auto now = std::chrono::steady_clock::now();
                const std::int64_t shown_ns = now_ns();
                if (g_blend_log && vblank && display_ns - vblank < 4 * refresh_ns) {
                    std::lock_guard<std::mutex> lock(g_blend.m);
                    g_blend.predict_error_ms += std::fabs(static_cast<double>(shown_ns - display_ns)) / 1e6;
                    ++g_blend.predictions;
                }
                g_presenter.vblank_ns.store(shown_ns);
                const double delta = std::chrono::duration<double, std::milli>(now - last_shown).count();
                const double n = std::round(delta / period);  // (all the refreshes since the last counted one: the period's count)
                if (last_shown != std::chrono::steady_clock::time_point{}) repeat_refreshes = static_cast<int>(n);
                // (H141) gaps of a whole fraction of the period, 30 in a row: the screen is that much faster than the estimate
                // began at (no rate from the window, or a wrong one): the period starts again from the gap
                static int fraction_run = 0;
                const double part = delta > 1.0 ? std::round(period / delta) : 0.0;
                fraction_run = part >= 2 && part <= 8 && std::fabs(period / part - delta) < delta * 0.2 ? fraction_run + 1 : 0;
                if (fraction_run >= 30) {
                    std::fprintf(stderr, "[presenter] pictures %.3f ms apart on a screen taken for %.3f ms a refresh: the period starts again at %.3f ms\n", delta, period, period / part);
                    period /= part, fraction_run = 0, first_shown = now, refreshes = 0.0;
                } else {
                    // (H141) the refreshes are counted from the first one's moment, not gap by gap: a wake-up a few ms late
                    // (seen: up to ~3 ms, a third of a 120 Hz refresh) is one late sample, not a new start, and the period
                    // is all the time over all the refreshes. A real break (a load, a pause, a hidden window: over a quarter
                    // of a second, or off the grid by 0.4 of a refresh) starts again and keeps the period it had until
                    // the new count is long enough: 5 s when there is a period to keep (the screen's rate from the window
                    // or an earlier count - half a second of refreshes is only good to ~0.5 %, and the game's clock
                    // follows this: 0.2 % off held the pictures 1.6 ms from their place), else 60 refreshes as before.
                    static bool counted = g_screen_hz.load() > 0.0;
                    const double since_first = std::chrono::duration<double, std::milli>(now - first_shown).count();
                    const double count = std::round(since_first / period);
                    if (last_shown == std::chrono::steady_clock::time_point{} || delta > 250.0 || count < refreshes + 1 || std::fabs(since_first - count * period) > period * 0.4) {
                        first_shown = now, refreshes = 0.0;
                    } else {
                        refreshes = count;
                        if (refreshes >= (counted ? std::max(60.0, 5000.0 / period) : 60.0)) period = since_first / refreshes, counted = true;
                    }
                }
                // a visible hitch: the screen showed the old picture again, or a picture was never shown (not across a
                // load or a pause, gaps of more than a third of a second); the picture skipped while catching up right
                // after a repeat is the same hitch
                // (H130: a present whose wait was left early and that the screen reported since - left_shown - was on the
                // screen in between: the refreshes count from it)
                static bool repeated = false;
                const bool between = left_shown != std::chrono::steady_clock::time_point{};
                const double seen_delta = between ? std::chrono::duration<double, std::milli>(now - left_shown).count() : delta;
                const double seen_n = between ? std::round(seen_delta / period) : n;
                // (H141) on a screen of k refreshes per tick with new pictures only presented, a picture stays k refreshes:
                // a repeat is one more than that. With every refresh presented (blending) each refresh has its present.
                double tick_ms = 1000.0 / 60.0;
                {
                    std::lock_guard<std::mutex> lock(g_blend.m);
                    tick_ms = g_blend.tick_period_ms;
                }
                const double stays = blending || kind != 'n' || g_presenter.every_refresh.load() ? 1.0 : std::max(1.0, std::round(tick_ms / period));
                const bool repeat = seen_n >= stays + 1;
                if (ps2_note_visible_hitch && refreshes >= 60 && delta < 333.0 && (repeat || (skipped && !repeated)))
                    ps2_note_visible_hitch(seen_delta, repeat ? static_cast<unsigned>(seen_n - stays) : 0, skipped);
                repeated = repeat;
                last_shown = now;
                const double slack = std::chrono::duration<double, std::milli>(now - handed_at).count();
                // (H141) the target is a place in the TICK's interval (k refreshes): 40 % in = shown 10 ms after the hand-over
                // on a 60 Hz screen and on a 120 Hz one (where 40 % of a refresh would leave the GPU 5 ms)
                const double tick_refreshes = std::max(1.0, std::round(tick_ms / period));
                double error = std::fmod((1.0 - kPhaseTarget) * tick_refreshes * period - slack, period);
                if (error > period / 2) error -= period;
                if (error < -period / 2) error += period;
                g_presenter.period_ms.store(period);
                g_presenter.phase_error_ms.store(g_presenter.phase_error_ms.load() * 0.9 + error * 0.1);
                g_presenter.samples.fetch_add(1);
                // PS2_PACE_LOG=1 (H41): once a second, the raw phase errors (unsmoothed), the period estimate and its reset count
                static const bool pace_log = [] { const char *v = std::getenv("PS2_PACE_LOG"); return v && *v == '1'; }();
                if (pace_log) {
                    static auto pl_since = now;
                    static double e_min = 1e9, e_max = -1e9, e_sum = 0, s_min = 1e9, s_max = -1e9;
                    static int e_n = 0, resets = 0, repeats = 0;
                    static double last_refreshes = 0;
                    if (refreshes < last_refreshes) ++resets;
                    last_refreshes = refreshes;
                    repeats += n >= 2;
                    e_min = std::min(e_min, error), e_max = std::max(e_max, error), e_sum += error, ++e_n;
                    s_min = std::min(s_min, slack), s_max = std::max(s_max, slack);
                    if (now - pl_since >= std::chrono::seconds(1)) {
                        std::fprintf(stderr, "[pace] presenter: %d presents, period %.5f ms over %.0f refreshes (%d resets), raw phase error %.3f (%.3f..%.3f) ms, "
                                             "hand-over to shown %.2f..%.2f ms, repeats %d\n",
                                     e_n, period, refreshes, resets, e_sum / e_n, e_min, e_max, s_min, s_max, repeats);
                        pl_since = now, e_min = 1e9, e_max = -1e9, e_sum = 0, e_n = 0, resets = 0, repeats = 0, s_min = 1e9, s_max = -1e9;
                    }
                }
            }
        }
        // (not reported in time: as before, the present's return. All of them when this present's own wait ended - the rows
        // stay in order -, else the ones more than three presents back)
        while (!left.empty() && (!gave_way || left.size() > 3)) shown_row(left.front(), left.front().presented, false), left.pop_front();
        {
            ShownRow row;
            row.id = s->present_id, row.seq = seq, row.tick = shown_tick_row ? shown_tick_row : picture_tick, row.kind = kind, row.alpha = shown_alpha_row, row.presented = t_presented;
            if (gave_way) left.push_back(row);
            else shown_row(row, waited == VK_SUCCESS ? std::chrono::steady_clock::now() : t_presented, waited == VK_SUCCESS);
        }
        if (repeat_log::on && s->timing) {
            repeat_log::Record r;
            r.id = s->present_id;
            r.handed = handed_at != std::chrono::steady_clock::time_point{} ? repeat_log::ns(handed_at) : 0;
            r.woke = repeat_log::ns(t_woke), r.acquired = repeat_log::ns(t_acquired), r.submitted = repeat_log::ns(t_submitted), r.presented = repeat_log::ns(t_presented);
            r.waited = waited == VK_SUCCESS ? now_ns() : 0;
            r.gpu_wait_ms = s->last_gpu_wait_ms, r.acquire_ms = s->last_acquire_ms;
            r.refreshes = repeat_refreshes, r.wait = waited == VK_SUCCESS ? 0 : waited == VK_TIMEOUT ? 1 : 2, r.skipped = skipped;
            repeat_log::presented(r);
            repeat_log::collect(s);
        }
        if (log) {
            const auto now = std::chrono::steady_clock::now();
            // the timeline of a refresh that took over 1.5 screen periods (H25): where this thread was
            const auto ms = [](std::chrono::steady_clock::time_point a, std::chrono::steady_clock::time_point b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
            const double total = ms(t_woke, now);
            static int lines = 0;
            static auto lines_since = now;
            if (now - lines_since > std::chrono::seconds(1)) lines = 0, lines_since = now;
            if (total > 1.5 * refresh_ms && lines++ < 20)
                std::fprintf(stderr, "[presenter] slow refresh %.1f ms: surface lock %.1f, acquire %.1f (GPU done with the slot %.1f, vkAcquireNextImage %.1f, %d), blend clock + pick %.1f, "
                                     "blit: queue lock %.1f + submit %.1f, present %.1f, present wait %.1f (%s)%s\n",
                             total, ms(t_woke, t0), ms(t0, t_acquired), s->last_gpu_wait_ms, s->last_acquire_ms, static_cast<int>(s->last_acquire_status), ms(t_acquired, t_blended),
                             submit_wait_ms, ms(t_lock, t_submitted) - submit_wait_ms, ms(t_submitted, t_presented), ms(t_presented, now),
                             waited == VK_SUCCESS ? "shown" : waited == VK_TIMEOUT ? "timed out" : waited == VK_NOT_READY ? "no present timing" : "error",
                             skipped ? ", pictures skipped meanwhile" : "");
        }
        if (suboptimal) recreate_swapchain(s, "suboptimal");
        if (log) {
            const auto now = std::chrono::steady_clock::now();
            if (now - since >= std::chrono::seconds(1)) {
                std::fprintf(stderr, "[presenter] %llu presents, %llu pictures handed over, %llu never shown; waiting for an image %.2f ms per present; screen period %.3f ms, phase error %+.2f ms; "
                                     "present waits timed out %u\n",
                             static_cast<unsigned long long>(presents), static_cast<unsigned long long>(handed), static_cast<unsigned long long>(unseen),
                             presents ? acquire_ms / static_cast<double>(presents) : 0.0, g_presenter.period_ms.load(), g_presenter.phase_error_ms.load(), wait_timeouts);
                if (slot_held) std::fprintf(stderr, "[presenter] PS2_PRESENT_SLOT: %u picture(s) held for their slot\n", slot_held), slot_held = 0;
                presents = handed = unseen = 0, acquire_ms = 0.0, since = now, wait_timeouts = 0;
            }
        }
    }
}

}  // namespace

extern "C" {

// H130 (the stall hunt): the pictures in flight on the GPU, bounded. Nothing held the render thread back while the GPU was
// the slower one (the lead's 4K drive: 15.5-18 ms of GPU a picture against a 16.7 ms tick): the queue grew to ~6 pictures
// (~100 ms), the presenter's blit of the newest picture went in behind all of it, its present wait (33 ms) timed out every
// time and the next acquire waited ~90 ms for the slot - 7-10 pictures a second on the screen while the game made 55-60.
// So the render thread, before it submits a picture, waits until the picture PS2_VK_PICTURES_IN_FLIGHT (default 1, 0: no
// bound as before) before it is done: the presenter's blit then waits for one picture at most. While the GPU keeps up
// (a picture done before the next is submitted) nothing waits. The serials: the last submit at each hand-over.
static std::atomic<std::uint64_t> g_picture_serials[8];
static std::atomic<std::int64_t> g_picture_handed_ns[8];
static std::atomic<std::uint64_t> g_pictures_handed{0};

void ps2vk_pictures_in_flight_wait() {
    static const std::uint64_t limit = [] {
        const char *v = std::getenv("PS2_VK_PICTURES_IN_FLIGHT");
        return static_cast<std::uint64_t>(std::clamp(v && *v ? std::atoi(v) : 1, 0, 7));
    }();
    // PS2_VK_PICTURES_LOG=<file>: per picture, before its submit: ms since the previous hand-over, ms waited here, and (when it
    // waited) how long after its own hand-over the awaited picture was done on the GPU
    static std::FILE *const log = [] {
        const char *path = std::getenv("PS2_VK_PICTURES_LOG");
        std::FILE *f = path && *path ? std::fopen(path, "w") : nullptr;
        if (f) std::fprintf(f, "picture frame since_handover_ms waited_ms awaited_done_after_ms\n");
        return f;
    }();
    const std::uint64_t n = g_pictures_handed.load(std::memory_order_relaxed);
    if (!limit || n < limit) return;
    const std::uint64_t serial = g_picture_serials[(n - limit) % 8].load(std::memory_order_relaxed);
    const std::int64_t t0 = log ? now_ns() : 0;
    bool waited = false;
    if (serial > g.completed.load()) {
        std::uint64_t completed = 0;
        vkGetSemaphoreCounterValue(g.dev, g.timeline, &completed);
        if (serial > completed) wait_serial(serial, "pictures in flight (the GPU is behind the render thread)"), waited = true;
    }
    if (log) {
        const std::int64_t t1 = now_ns();
        std::fprintf(log, "%llu %llu %.3f %.3f %.3f\n", static_cast<unsigned long long>(n), static_cast<unsigned long long>(ps2::frame_count()),
                     static_cast<double>(t0 - g_picture_handed_ns[(n - 1) % 8].load()) / 1e6, static_cast<double>(t1 - t0) / 1e6,
                     waited ? static_cast<double>(t1 - g_picture_handed_ns[(n - limit) % 8].load()) / 1e6 : -1.0);
    }
}

// (H143) For the GS backend between a tick's in-between pictures: returns when the GPU is done with everything submitted
// so far. A tick's picture and its in-betweens submitted in one go kept the GPU busy for 2 refreshes at 4K and the
// presenter's blit waited behind them (one refresh a tick without a present); one at a time, a blit waits for one
// picture at most.
void ps2vk_wait_submitted() {
    const std::uint64_t serial = g.submitted.load();
    if (serial <= g.completed.load()) return;
    std::uint64_t completed = 0;
    vkGetSemaphoreCounterValue(g.dev, g.timeline, &completed);
    if (serial > completed) wait_serial(serial, "a tick's in-between pictures one at a time");
}

// The GS backend's hand-over of a finished picture (an offscreen image of the surface's size and format).
void ps2vk_present_picture(WGPUSurface s, WGPUTexture t, std::uint64_t tick, std::int64_t tick_ns, std::int64_t previous_tick_ns) {
    g_picture_serials[g_pictures_handed.load(std::memory_order_relaxed) % 8].store(g.submitted.load(), std::memory_order_relaxed);
    g_picture_handed_ns[g_pictures_handed.load(std::memory_order_relaxed) % 8].store(now_ns(), std::memory_order_relaxed);
    g_pictures_handed.fetch_add(1, std::memory_order_relaxed);
    if (gpu_timing::on) gpu_timing::produced.fetch_add(1, std::memory_order_relaxed);  // H39: the picture log's pictures
    if (g_rust_presenter) return nfs_present_picture(t, tick, tick_ns, previous_tick_ns);  // (its own blend clock and log)
    static const bool log_thread = g_blend_log && (std::thread(blend_log_loop).detach(), true);
    (void)log_thread;
    std::lock_guard<std::mutex> lock(g_presenter.m);
    blend_tick(tick, tick_ns, previous_tick_ns, now_ns());  // with the picture: the presenter never sees a tick before its picture
    // (H143) the tick before stays with its in-betweens (the GS backend's rings hold two ticks: 3 pictures, 8 in-betweens)
    const std::uint64_t keep_from = g_presenter.before[0] ? g_presenter.before_tick[0] : g_presenter.latest ? g_presenter.latest_tick : tick;
    std::erase_if(g_presenter.extras, [&](const Presenter::Extra &e) {
        if (e.tick >= keep_from) return false;
        release(e.picture);
        return true;
    });
    add_ref(t);
    if (g_presenter.before[1]) release(g_presenter.before[1]);
    g_presenter.before[1] = g_presenter.before[0], g_presenter.before_tick[1] = g_presenter.before_tick[0];
    g_presenter.before[0] = g_presenter.latest, g_presenter.before_tick[0] = g_presenter.latest_tick;
    g_presenter.latest = t;
    g_presenter.surface = s;
    g_presenter.latest_at = std::chrono::steady_clock::now();
    g_presenter.latest_tick = tick;
    ++g_presenter.published;
    if (!g_presenter.running) {
        g_presenter.running = true;
        std::thread(presenter_loop).detach();
    }
    g_presenter.cv.notify_one();
}


// The GS backend's in-between picture (H21, ps2/gpu_access.hpp set_blend_pictures): tick `tick` at alpha (below 1), an
// offscreen image like the tick's own picture, handed over before it. The presenter shows it at a refresh whose target
// is that tick at an alpha nearer this one than the tick's own picture (1). At most kMaxExtras are kept (the oldest goes).
void ps2vk_present_blend_picture(WGPUSurface, WGPUTexture t, std::uint64_t tick, float alpha) {
    if (g_rust_presenter) return nfs_present_blend_picture(t, tick, alpha);
    std::lock_guard<std::mutex> lock(g_presenter.m);
    if (g_presenter.extras.size() >= kMaxExtras) {
        release(g_presenter.extras.front().picture);
        g_presenter.extras.erase(g_presenter.extras.begin());
    }
    add_ref(t);
    g_presenter.extras.push_back({t, tick, alpha});
}

// For the GS backend, before it draws a tick's in-between pictures: the alphas the presenter expects that tick's
// refreshes to show (blend_alphas above), at most max; 0: draw none.
int ps2vk_blend_alphas(std::uint64_t, std::int64_t tick_ns, std::int64_t previous_tick_ns, float *alphas, int max) {
    if (g_rust_presenter) return nfs_present_blend_alphas(tick_ns, previous_tick_ns, alphas, max);
    if (!g_presenter.every_refresh.load()) {
        g_presenter.every_refresh.store(true);
        g_presenter.cv.notify_one();
    }
    return blend_alphas(tick_ns, previous_tick_ns, alphas, max);
}

// The screen's refresh rate from the window (its display mode), before the presenter has timed anything (H141).
void ps2vk_screen_refresh(double hz) {
    if (std::getenv("PS2_REFRESH_HZ") || !(hz >= 20.0 && hz <= 1000.0)) return;
    g_screen_hz.store(hz);
}

// For the game's clock (host/window.cpp clock_pace): the screen's refresh period and how far (ms, smoothed) the
// pictures arrive from 40% into the refresh interval; false until the presenter has timed enough refreshes.
bool ps2vk_display_timing(double *period_ms, double *phase_error_ms) {
    if (g_rust_presenter) return nfs_present_display_timing(period_ms, phase_error_ms);
    if (g_presenter.samples.load() < 30) return false;
    *period_ms = g_presenter.period_ms.load();
    *phase_error_ms = g_presenter.phase_error_ms.load();
    return true;
}

// ---- The device side for the Rust presenter (H42; RUST_RENDERER_DESIGN.md section 6). Rules: every queue submit and
// present under the queue lock (these calls take it), every submit signals the one timeline (ps2vk_submit), pictures in
// GENERAL, nothing freed across the line except through texture references.

struct Ps2VkHandles {
    VkInstance instance;
    VkPhysicalDevice physical_device;
    VkDevice device;
    VkQueue queue;
    std::uint32_t queue_family;
    std::uint32_t present_timing;  // VK_KHR_present_id2 + present_wait2 enabled on the device
    PFN_vkGetInstanceProcAddr get_instance_proc_addr;
};

void ps2vk_handles(Ps2VkHandles *h) {
    h->instance = g.instance, h->physical_device = g.phys, h->device = g.dev, h->queue = g.queue, h->queue_family = g.family;
    h->present_timing = g.present_timing ? 1u : 0u;
    h->get_instance_proc_addr = vkGetInstanceProcAddr;
}

// Submits command buffers recorded by the caller (from its own pool) after the queue's pending writes, signalling the next
// timeline value (returned) and, when given, a binary semaphore; waits on `wait` (binary) at `wait_stage` when given.
// The textures in `holds` are kept (referenced) until the GPU is done with the submit.
std::uint64_t ps2vk_submit(const VkCommandBuffer *cbs, std::uint32_t count, VkSemaphore wait, VkPipelineStageFlags2 wait_stage, VkSemaphore signal,
                           void *const *holds, std::uint32_t hold_count) {
    std::lock_guard<std::mutex> lock(q.m);
    InFlight f;
    std::vector<VkCommandBufferSubmitInfo> infos;
    if (q.writes) {
        gpu_timing::end(q.writes_timer, q.writes);
        if (q.writes_timer) f.timers.push_back(q.writes_timer), q.writes_timer = nullptr;
        vkEndCommandBuffer(q.writes);
        infos.push_back({VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, q.writes, 0});
        f.cbs.push_back({&q.writes_pool, q.writes});
        f.refs = std::move(q.writes_refs);
        f.temps = std::move(q.writes_temps);
        q.writes = VK_NULL_HANDLE;
        q.writes_refs.clear();
        q.writes_temps.clear();
    }
    for (std::uint32_t i = 0; i < count; ++i) infos.push_back({VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, cbs[i], 0});
    for (std::uint32_t i = 0; i < hold_count; ++i)
        if (holds[i]) add_ref(static_cast<WGPUTextureImpl *>(holds[i])), f.refs.push_back(static_cast<WGPUTextureImpl *>(holds[i]));
    const std::uint64_t serial = g.submitted.load() + 1;
    VkSemaphoreSubmitInfo signals[2] = {{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO}, {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO}};
    signals[0].semaphore = g.timeline, signals[0].value = serial, signals[0].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    signals[1].semaphore = signal, signals[1].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    VkSemaphoreSubmitInfo w{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    w.semaphore = wait, w.stageMask = wait_stage;
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.commandBufferInfoCount = static_cast<std::uint32_t>(infos.size()), si.pCommandBufferInfos = infos.data();
    si.signalSemaphoreInfoCount = signal ? 2 : 1, si.pSignalSemaphoreInfos = signals;
    if (wait) si.waitSemaphoreInfoCount = 1, si.pWaitSemaphoreInfos = &w;
    {
        const ps2::rt_stats::SubmitScope cost;
        check(vkQueueSubmit2(g.queue, 1, &si, VK_NULL_HANDLE), "vkQueueSubmit2 (Rust)");
    }
    g.submitted.store(serial);
    f.serial = serial;
    f.staging_end = q.head;
    q.in_flight.push_back(std::move(f));
    return serial;
}

// vkQueuePresentKHR under the queue lock; the GPU timing's picture mark as wgpuSurfacePresent does.
VkResult ps2vk_queue_present(const VkPresentInfoKHR *info) {
    VkResult r;
    {
        std::lock_guard<std::mutex> lock(q.m);
        r = vkQueuePresentKHR(g.queue, info);
    }
    if (gpu_timing::on) gpu_timing::picture();
    return r;
}

// The timeline value the GPU has finished; a wait for one. Neither runs the backend's completion work (frees, map and
// done callbacks): that stays on the threads that run it today (the GS -> EE downloads' callbacks among them, H20b).
std::uint64_t ps2vk_completed() {
    std::uint64_t value = 0;
    vkGetSemaphoreCounterValue(g.dev, g.timeline, &value);
    return value;
}
void ps2vk_wait_serial(std::uint64_t serial) { wait_serial(serial, "Rust presenter"); }

// A picture handed over: its image (in GENERAL), size and format; references for holding it.
bool ps2vk_texture_image(void *texture, VkImage *image, std::uint32_t *width, std::uint32_t *height, VkFormat *format) {
    const auto *t = static_cast<const WGPUTextureImpl *>(texture);
    if (!t) return false;
    *image = t->image, *width = t->width, *height = t->height, *format = t->format;
    return true;
}
// (H131 R6) A place in an encoder's order for the Rust renderer's own Vulkan commands outside a pass (the upscaler's
// plug-in: a copy / blit / dispatch between the scene and the HUD): the barrier before them, the textures they read and
// write held by the encoder, the encoder marked written. Images are in GENERAL. Returns the encoder's command buffer.
VkCommandBuffer ps2vk_encoder_raw(WGPUCommandEncoder e, WGPUTexture const *textures, std::uint32_t count) {
    e->barrier();
    for (std::uint32_t i = 0; i < count; ++i)
        if (textures[i]) e->use(textures[i]);
    e->dirty = true;
    return e->cb;
}
// The robustness bits the shaders are compiled with (ps2_shaderc_compile's `robust`): the Rust renderer compiles the same
// WGSL with them, so its SPIR-V is this backend's byte for byte (H43).
std::uint32_t ps2vk_shader_robust() { return g.robust; }

// A buffer's VkBuffer (H43: the C++ picture copied aside for the Rust renderer's comparison).
void *ps2vk_buffer(WGPUBuffer buffer) { return buffer ? reinterpret_cast<void *>(static_cast<WGPUBufferImpl *>(buffer)->buffer) : nullptr; }
void ps2vk_texture_ref(void *texture) { add_ref(static_cast<WGPUTextureImpl *>(texture)); }
void ps2vk_texture_release(void *texture) { release(static_cast<WGPUTextureImpl *>(texture)); }

// The clock the Rust presenter's blend clock reads (tick_ns / handed_ns are on it: steady_clock).
std::int64_t ps2vk_now_ns() { return now_ns(); }

// A visible hitch (hitches.log / PS2_HITCH_FILE), when the runtime has the note.
void ps2vk_note_hitch(double gap_ms, unsigned repeats, unsigned skipped) {
    if (ps2_note_visible_hitch) ps2_note_visible_hitch(gap_ms, repeats, skipped);
}

// For the native renderer, on the presenter thread (the blend clock above): the tick to draw and its alpha (0 the previous
// tick's moment, 1 the tick's own) for the refresh being prepared; the presenter works them out after acquiring the
// swapchain image, before the copy. False until a picture with a tick has been handed over.
bool ps2vk_blend_target(std::uint64_t *tick, float *alpha) {
    if (g_rust_presenter) return nfs_present_blend_target(tick, alpha);
    std::lock_guard<std::mutex> lock(g_blend.m);
    if (!g_blend.target_valid) return false;
    *tick = g_blend.target_tick;
    *alpha = g_blend.target_alpha;
    return true;
}


// --- ray tracing (RAY_TRACING_PLAN.md R0) ------------------------------------------------------------------------------

// NFS_RT=1 and the device has acceleration structures and ray queries
bool ps2vk_rt_on() { return g.rt; }
// the device could, NFS_RT set or not (never on macOS)
bool ps2vk_rt_possible() { return g.rt_possible; }

// The device address of the mesh's BLAS (vertices: 36-byte vertices with float3 at 0, vertex_count of them; indices: u16;
// parts: (first index, index count, base vertex) each), made on first use and built with the next ps2vk_rt_tlas_build into
// the same encoder; 0: none (ray tracing off, nothing to build). The encoder keeps the mesh's buffers for its work.
// parts are (first index, index count, base vertex, flags: bit 0 not opaque - a cut-out part, its candidate hits go to the
// shader's alpha test); parts with fewer than 3 indices or a base past the vertices are left out (the caller leaves them
// out of its geometry table the same way)
std::uint64_t ps2vk_rt_blas(WGPUCommandEncoder e, WGPUBuffer vertices, WGPUBuffer indices, std::uint32_t vertex_count, const std::uint32_t *parts,
                            std::uint32_t part_count) {
    if (!g.rt || !vertices || !indices) return 0;
    if (vertices->blas) {
        e->use(vertices);
        return vertices->blas->address;
    }
    rt::PendingBuild b;
    const VkDeviceAddress va = rt::buffer_address(vertices->buffer), ia = rt::buffer_address(indices->buffer);
    std::vector<std::uint32_t> counts;
    for (std::uint32_t i = 0; i < part_count; ++i) {
        const std::uint32_t first = parts[i * 4], count = parts[i * 4 + 1], base = parts[i * 4 + 2], flags = parts[i * 4 + 3];
        if (count < 3 || base >= vertex_count) continue;
        VkAccelerationStructureGeometryKHR geo{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
        geo.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
        geo.flags = flags & 1u ? VK_GEOMETRY_NO_DUPLICATE_ANY_HIT_INVOCATION_BIT_KHR : VK_GEOMETRY_OPAQUE_BIT_KHR;
        VkAccelerationStructureGeometryTrianglesDataKHR &t = geo.geometry.triangles;
        t = VkAccelerationStructureGeometryTrianglesDataKHR{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR};
        t.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
        t.vertexData.deviceAddress = va + static_cast<VkDeviceAddress>(base) * 36u;
        t.vertexStride = 36;
        t.maxVertex = vertex_count - base - 1;
        t.indexType = VK_INDEX_TYPE_UINT16;
        t.indexData.deviceAddress = ia + static_cast<VkDeviceAddress>(first) * 2u;
        b.geometries.push_back(geo);
        b.ranges.push_back({count / 3, 0, 0, 0});
        counts.push_back(count / 3);
    }
    if (b.geometries.empty()) return 0;
    const auto t0 = std::chrono::steady_clock::now();
    b.info.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    b.info.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    b.info.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    b.info.geometryCount = static_cast<std::uint32_t>(b.geometries.size());
    b.info.pGeometries = b.geometries.data();
    VkAccelerationStructureBuildSizesInfoKHR sizes{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    g.as_sizes(g.dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &b.info, counts.data(), &sizes);
    const auto t1 = std::chrono::steady_clock::now();
    RtStructure *s = rt::make_structure(VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, sizes.accelerationStructureSize);
    const auto t2 = std::chrono::steady_clock::now();
    b.scratch = rt::device_buffer(sizes.buildScratchSize + g.rt_scratch_align, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false);
    if (std::getenv("NFS_RT_TIME")) {
        const auto t3 = std::chrono::steady_clock::now();
        const auto ms = [](auto a, auto b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
        std::fprintf(stderr, "[rt] BLAS %u geometries: sizes %.2f ms, structure %.2f ms, scratch %.2f ms\n", b.info.geometryCount, ms(t0, t1), ms(t1, t2), ms(t2, t3));
    }
    b.info.dstAccelerationStructure = s->as;
    b.info.scratchData.deviceAddress = rt::align_up(rt::buffer_address(b.scratch->buffer), g.rt_scratch_align);
    add_ref(vertices), add_ref(indices);
    b.vertices = vertices, b.indices = indices;
    vertices->blas = s;
    rt::g_blas_count.fetch_add(1, std::memory_order_relaxed), rt::g_blas_bytes.fetch_add(s->bytes, std::memory_order_relaxed);
    e->use(vertices);
    std::lock_guard<std::mutex> lock(rt::g_m);
    rt::g_pending.push_back(std::move(b));
    rt::g_pending.back().info.pGeometries = rt::g_pending.back().geometries.data();  // (the vector moved: same storage, said again)
    return s->address;
}

// (RAY_TRACING_PLAN.md 13) One BLAS from many meshes' parts, each with its own 3 x 4 row-major transform (a track cell: the
// static pieces in a patch of ground, one structure the rays walk instead of dozens of overlapping ones). The meshes' buffers
// are read as they are (no copy) and referenced until the build is recorded with the next ps2vk_rt_tlas_build. Returns the
// structure (the caller's reference: ps2vk_rt_structure_release; ps2vk_rt_structure_use each encoder that traces it) and
// its address in *address; nullptr: nothing to build.
struct Ps2vkRtCellGeo {
    WGPUBuffer vertices, indices;
    std::uint32_t vertex_count, first, count, base, flags;  // flags bit 0: not opaque (a cut-out part)
    float transform[12];
};
void *ps2vk_rt_blas_cell(const Ps2vkRtCellGeo *geos, std::uint32_t n, std::uint64_t *address) {
    *address = 0;
    if (!g.rt || !n) return nullptr;
    rt::PendingBuild b;
    std::vector<std::uint32_t> counts;
    WGPUBufferImpl *tf = rt::device_buffer(static_cast<std::uint64_t>(n) * sizeof(VkTransformMatrixKHR), VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR, true);
    const VkDeviceAddress ta = rt::buffer_address(tf->buffer);
    auto *mats = static_cast<VkTransformMatrixKHR *>(tf->memory.mapped);
    for (std::uint32_t i = 0; i < n; ++i) {
        const Ps2vkRtCellGeo &c = geos[i];
        if (!c.vertices || !c.indices || c.count < 3 || c.base >= c.vertex_count) continue;
        const std::uint32_t k = static_cast<std::uint32_t>(b.geometries.size());
        std::memcpy(&mats[k], c.transform, sizeof(VkTransformMatrixKHR));
        VkAccelerationStructureGeometryKHR geo{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
        geo.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
        geo.flags = c.flags & 1u ? VK_GEOMETRY_NO_DUPLICATE_ANY_HIT_INVOCATION_BIT_KHR : VK_GEOMETRY_OPAQUE_BIT_KHR;
        VkAccelerationStructureGeometryTrianglesDataKHR &t = geo.geometry.triangles;
        t = VkAccelerationStructureGeometryTrianglesDataKHR{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR};
        t.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
        t.vertexData.deviceAddress = rt::buffer_address(c.vertices->buffer) + static_cast<VkDeviceAddress>(c.base) * 36u;
        t.vertexStride = 36;
        t.maxVertex = c.vertex_count - c.base - 1;
        t.indexType = VK_INDEX_TYPE_UINT16;
        t.indexData.deviceAddress = rt::buffer_address(c.indices->buffer) + static_cast<VkDeviceAddress>(c.first) * 2u;
        t.transformData.deviceAddress = ta + static_cast<VkDeviceAddress>(k) * sizeof(VkTransformMatrixKHR);
        b.geometries.push_back(geo);
        b.ranges.push_back({c.count / 3, 0, 0, 0});
        counts.push_back(c.count / 3);
        add_ref(c.vertices), add_ref(c.indices);
        b.refs.push_back(c.vertices), b.refs.push_back(c.indices);
    }
    if (b.geometries.empty()) {
        for (WGPUBufferImpl *r : b.refs) release(r);
        release(tf);
        return nullptr;
    }
    b.refs.push_back(tf);  // (the transforms: the build's own reference)
    b.info.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    b.info.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    b.info.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    b.info.geometryCount = static_cast<std::uint32_t>(b.geometries.size());
    b.info.pGeometries = b.geometries.data();
    VkAccelerationStructureBuildSizesInfoKHR sizes{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    g.as_sizes(g.dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &b.info, counts.data(), &sizes);
    RtStructure *st = rt::make_structure(VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, sizes.accelerationStructureSize);
    add_ref(st);  // (the pending build's; the caller has the first)
    b.scratch = rt::device_buffer(sizes.buildScratchSize + g.rt_scratch_align, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false);
    b.info.dstAccelerationStructure = st->as;
    b.info.scratchData.deviceAddress = rt::align_up(rt::buffer_address(b.scratch->buffer), g.rt_scratch_align);
    b.cell = st;
    rt::g_blas_count.fetch_add(1, std::memory_order_relaxed), rt::g_blas_bytes.fetch_add(st->bytes, std::memory_order_relaxed);
    *address = st->address;
    std::lock_guard<std::mutex> lock(rt::g_m);
    rt::g_pending.push_back(std::move(b));
    rt::g_pending.back().info.pGeometries = rt::g_pending.back().geometries.data();
    return st;
}
void ps2vk_rt_structure_release(void *s) { release_rt(static_cast<RtStructure *>(s)); }
// (H170) the live GPU memory's bytes, all kinds together (what we made and still hold; any thread)
extern "C" std::uint64_t ps2vk_memory_live() {
    std::int64_t n = 0;
    for (int k = 0; k < live::kKinds; ++k) n += live::bytes[k].load(std::memory_order_relaxed);
    return n > 0 ? static_cast<std::uint64_t>(n) : 0;
}
// (H153) "render targets 812 MB (31), textures ...": the live GPU memory by kind, any thread
int ps2vk_memory_text(char *out, std::size_t size) {
    int at = 0;
    for (int k = 0; k < live::kKinds && at >= 0 && static_cast<std::size_t>(at) < size; ++k)
        at += std::snprintf(out + at, size - static_cast<std::size_t>(at), "%s%s %lld MB (%lld)", k ? ", " : "", live::kNames[k],
                            static_cast<long long>(live::bytes[k].load(std::memory_order_relaxed) >> 20), static_cast<long long>(live::count[k].load(std::memory_order_relaxed)));
    if (live::targets_on()) {  // the render targets by kind, the largest first
        std::map<std::string, std::pair<std::uint64_t, int>> by;
        {
            std::lock_guard lock(live::targets_m);
            for (const auto &[p, t] : live::targets) by[t.what].first += t.bytes, ++by[t.what].second;
        }
        std::vector<std::pair<std::uint64_t, std::string>> list;
        for (const auto &[w, v] : by) list.push_back({v.first, w + " x" + std::to_string(v.second)});
        std::sort(list.rbegin(), list.rend());
        std::string text;
        for (std::size_t i = 0; i < list.size() && i < 25; ++i) text += "\n    [targets] " + std::to_string(list[i].first >> 20) + " MB " + list[i].second;
        std::fprintf(stderr, "[targets] %zu kinds of render target and buffer:%s\n", list.size(), text.c_str());
    }
    return at;
}
// (RAY_TRACING_PLAN.md 14) the newest finished picture's GPU ms (timing on: NFS_RT, PS2_GPU_TIMING or the picture log); 0: none yet
float ps2vk_gpu_picture_ms() { return gpu_timing::last_picture_ms.load(std::memory_order_relaxed); }
void ps2vk_rt_structure_use(WGPUCommandEncoder e, void *s) {
    if (s) e->use(static_cast<RtStructure *>(s));
}

// Records the BLAS builds made since the last call, then the tick's TLAS from `instances` (count records laid out as
// VkAccelerationStructureInstanceKHR: 3 x 4 row-major transform, custom index 24 | mask 8, SBT offset 24 | flags 8, the
// BLAS address) into the encoder (outside a pass). Returns the TLAS (bind it with a Ps2vkTlasBinding); it changes only
// when it grows.
void *tlas_into(rt::Tlas &t, WGPUCommandEncoder e, const void *instances, std::uint32_t count, bool pending);
void *ps2vk_rt_tlas_build(WGPUCommandEncoder e, const void *instances, std::uint32_t count) {
    if (!g.rt) return nullptr;
    return tlas_into(rt::g_tlas, e, instances, count, true);
}
// (RAY_TRACING_PLAN.md 17) a second TLAS of the tick: the cars alone (the shadow rays that can only meet a car walk 16
// instances instead of the scene's ~340 - this GPU walks the tree in shader code). After ps2vk_rt_tlas_build, same rules
void *ps2vk_rt_tlas_build_cars(WGPUCommandEncoder e, const void *instances, std::uint32_t count) {
    if (!g.rt) return nullptr;
    static rt::Tlas cars;
    return tlas_into(cars, e, instances, count, false);
}
void *tlas_into(rt::Tlas &t, WGPUCommandEncoder e, const void *instances, std::uint32_t count, bool pending) {
    e->barrier();
    std::vector<rt::PendingBuild> builds;
    if (pending) {
        std::lock_guard<std::mutex> lock(rt::g_m);
        builds.swap(rt::g_pending);
    }
    if (!builds.empty()) {
        std::vector<VkAccelerationStructureBuildGeometryInfoKHR> infos;
        std::vector<const VkAccelerationStructureBuildRangeInfoKHR *> ranges;
        for (rt::PendingBuild &b : builds) {
            b.info.pGeometries = b.geometries.data();
            infos.push_back(b.info), ranges.push_back(b.ranges.data());
        }
        g.build_as(e->cb, static_cast<std::uint32_t>(infos.size()), infos.data(), ranges.data());
        for (rt::PendingBuild &b : builds) {
            e->use(b.scratch), e->use(b.vertices), e->use(b.indices);
            release(b.scratch), release(b.vertices), release(b.indices);
            for (WGPUBufferImpl *r : b.refs) e->use(r), release(r);
            if (b.cell) e->use(b.cell), release(b.cell);
        }
        rt::g_blas_built.fetch_add(builds.size(), std::memory_order_relaxed);
        full_barrier(e->cb);
    }
    if (count > t.capacity || !t.as) {  // (grown: the old TLAS goes when the bind groups and encoders holding it let go)
        const std::uint32_t capacity = std::max<std::uint32_t>(count + count / 2, pending ? 1024u : 64u);
        VkAccelerationStructureGeometryKHR geo{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
        geo.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
        geo.geometry.instances = VkAccelerationStructureGeometryInstancesDataKHR{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR};
        VkAccelerationStructureBuildGeometryInfoKHR info{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
        info.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
        info.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
        info.geometryCount = 1, info.pGeometries = &geo;
        VkAccelerationStructureBuildSizesInfoKHR sizes{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
        g.as_sizes(g.dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &info, &capacity, &sizes);
        release(t.as);
        t.as = rt::make_structure(VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, sizes.accelerationStructureSize);
        release(t.scratch);
        t.scratch = rt::device_buffer(sizes.buildScratchSize + g.rt_scratch_align, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false);
        t.capacity = capacity;
        std::fprintf(stderr, "[rt] TLAS for up to %u instances: %.1f MB (+ %.1f MB scratch)\n", capacity, sizes.accelerationStructureSize / 1048576.0,
                     sizes.buildScratchSize / 1048576.0);
    }
    // the instances in a buffer of this build's own (a ring overwritten from the CPU went wrong when more ticks were recorded
    // than it had slots before the GPU ran the first: a TLAS built from a later tick's instances, BLAS not yet built)
    static const bool keep_buffers = [] { const char *v = std::getenv("PS2_RT_INSTANCE_POOL"); return !(v && *v == '0'); }();
    const std::uint64_t ib_bytes = std::max<std::uint64_t>(count, 1) * sizeof(VkAccelerationStructureInstanceKHR);
    WGPUBufferImpl *ib = nullptr;
    if (keep_buffers) {
        for (WGPUBufferImpl *b : t.instance_buffers)  // (refs 1: only this list's reference - free; the encoder's thread only)
            if (b->size >= ib_bytes && b->refs.load(std::memory_order_acquire) == 1) {
                ib = b;
                break;
            }
        if (!ib) {
            if (t.instance_buffers.size() >= 16) {  // (never seen: every one still held - let the oldest go when it is done)
                release(t.instance_buffers.front());
                t.instance_buffers.erase(t.instance_buffers.begin());
            }
            const std::uint64_t room = std::max<std::uint64_t>(count + count / 2, pending ? 1024u : 64u) * sizeof(VkAccelerationStructureInstanceKHR);
            ib = rt::device_buffer(room, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR, true);
            t.instance_buffers.push_back(ib);
        }
        add_ref(ib);  // (this build's own reference, let go below as before)
    } else {
        ib = rt::device_buffer(ib_bytes, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR, true);
    }
    std::memcpy(ib->memory.mapped, instances, static_cast<std::size_t>(count) * sizeof(VkAccelerationStructureInstanceKHR));
    VkAccelerationStructureGeometryKHR geo{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    geo.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    geo.geometry.instances = VkAccelerationStructureGeometryInstancesDataKHR{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR};
    geo.geometry.instances.data.deviceAddress = rt::buffer_address(ib->buffer);
    VkAccelerationStructureBuildGeometryInfoKHR info{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
    info.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    info.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    info.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    info.dstAccelerationStructure = t.as->as;
    info.geometryCount = 1, info.pGeometries = &geo;
    info.scratchData.deviceAddress = rt::align_up(rt::buffer_address(t.scratch->buffer), g.rt_scratch_align);
    const VkAccelerationStructureBuildRangeInfoKHR range{count, 0, 0, 0};
    const VkAccelerationStructureBuildRangeInfoKHR *ranges = &range;
    g.build_as(e->cb, 1, &info, &ranges);
    full_barrier(e->cb);
    e->dirty = false;
    e->use(t.as), e->use(t.scratch), e->use(ib);
    release(ib);  // (the encoder keeps it until the GPU is done)
    return t.as;
}

// The bindless set (ray shaders' set 1: binding 0 buffers as array<u32> words, 1 textures, 2 a linear repeat sampler): its
// layout for pipeline layouts and the one group (both owned here)
WGPUBindGroupLayout ps2vk_rt_bindless_layout() {
    if (!g.rt) return nullptr;
    std::lock_guard<std::mutex> lock(rt::g_bindless.m);
    return rt::make_bindless() ? rt::g_bindless.layout : nullptr;
}
WGPUBindGroup ps2vk_rt_bindless_group() {
    if (!g.rt) return nullptr;
    std::lock_guard<std::mutex> lock(rt::g_bindless.m);
    return rt::make_bindless() ? rt::g_bindless.group : nullptr;
}
// A mesh buffer's / texture's slot in the bindless set, written on first use (0: none - the set is full or ray tracing off)
std::uint32_t ps2vk_rt_buffer_slot(WGPUBuffer buffer) {
    if (!g.rt || !buffer) return 0;
    std::lock_guard<std::mutex> lock(rt::g_bindless.m);
    if (buffer->rt_slot || !rt::make_bindless()) return buffer->rt_slot;
    const std::uint32_t slot = rt::take_slot(false);
    if (!slot) return 0;
    VkDescriptorBufferInfo bi{buffer->buffer, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = rt::g_bindless.group->set, w.dstBinding = 0, w.dstArrayElement = slot, w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, w.pBufferInfo = &bi;
    vkUpdateDescriptorSets(g.dev, 1, &w, 0, nullptr);
    return buffer->rt_slot = slot;
}
std::uint32_t ps2vk_rt_texture_slot(WGPUTexture texture) {
    if (!g.rt || !texture || !texture->image) return 0;
    std::lock_guard<std::mutex> lock(rt::g_bindless.m);
    if (texture->rt_slot || !rt::make_bindless()) return texture->rt_slot;
    const std::uint32_t slot = rt::take_slot(true);
    if (!slot) return 0;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = texture->image, vi.viewType = VK_IMAGE_VIEW_TYPE_2D, vi.format = texture->format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, 1};
    check(vkCreateImageView(g.dev, &vi, nullptr, &texture->rt_view), "vkCreateImageView (bindless)");
    VkDescriptorImageInfo ii{VK_NULL_HANDLE, texture->rt_view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = rt::g_bindless.group->set, w.dstBinding = 1, w.dstArrayElement = slot, w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, w.pImageInfo = &ii;
    vkUpdateDescriptorSets(g.dev, 1, &w, 0, nullptr);
    return texture->rt_slot = slot;
}

// Keeps the caller's object (ctx, let go by fn) until the GPU has finished the encoder's / pass's work: the C++ side's meshes
// and textures a tick's ray tracing reads through the bindless set (RAY_TRACING_PLAN.md: lifetimes by GPU completion)
namespace {
struct RtHold : Object {
    void *ctx = nullptr;
    void (*fn)(void *) = nullptr;
    ~RtHold() override {
        if (fn) fn(ctx);
    }
};
}  // namespace
void ps2vk_rt_hold(WGPUCommandEncoder e, void *ctx, void (*fn)(void *)) {
    auto *h = new RtHold;
    h->ctx = ctx, h->fn = fn;
    e->use(h);
    release(h);
}
void ps2vk_rt_hold_pass(WGPURenderPassEncoder p, void *ctx, void (*fn)(void *)) {
    auto *h = new RtHold;
    h->ctx = ctx, h->fn = fn;
    p->encoder->use(h);
    release(h);
}

// BLAS made (alive), their bytes, and built since the start
void ps2vk_rt_stats(std::uint64_t *blas, std::uint64_t *bytes, std::uint64_t *built) {
    *blas = rt::g_blas_count.load(), *bytes = rt::g_blas_bytes.load(), *built = rt::g_blas_built.load();
}
}  // extern "C"

// H71: the stutter log's line about this backend since its last call (runtime/src/stutter.inc, a weak reference there): the
// counts are taken and zeroed. Returns the length written into out.
extern "C" int ps2vk_stutter_text(char *out, int size) {
    StutterCounts &c = g_stutter_counts;
    const auto take = [](std::atomic<std::uint64_t> &a) { return a.exchange(0, std::memory_order_relaxed); };
    const std::uint64_t waits = take(c.waits), wait_ns = take(c.wait_ns), wait_max = take(c.wait_max_ns), staging = take(c.staging), staging_ns = take(c.staging_ns);
    const std::uint64_t pipelines = take(c.pipelines), pipeline_ns = take(c.pipeline_ns), pipeline_max = take(c.pipeline_max_ns), saves = take(c.saves), save_ns = take(c.save_ns);
    const char *why = c.wait_max_why.exchange(nullptr, std::memory_order_relaxed);
    const auto ms = [](std::uint64_t ns) { return static_cast<double>(ns) / 1e6; };
    const int n = std::snprintf(out, static_cast<std::size_t>(size),
                                "the CPU waited for the GPU %llu times (%.1f ms, longest %.1f ms: %s), the staging ring full %llu (%.1f ms); "
                                "pipelines made %llu (%.1f ms, longest %.1f ms); the pipeline cache written %llu (%.1f ms, %llu KB)",
                                static_cast<unsigned long long>(waits), ms(wait_ns), ms(wait_max), why ? why : "-", static_cast<unsigned long long>(staging), ms(staging_ns),
                                static_cast<unsigned long long>(pipelines), ms(pipeline_ns), ms(pipeline_max), static_cast<unsigned long long>(saves), ms(save_ns),
                                static_cast<unsigned long long>(c.save_bytes.load(std::memory_order_relaxed) / 1024));
    return n < 0 ? 0 : std::min(n, size - 1);
}

// (the problem report's memory line, Diagnostics on) the graphics memory in use and the budget the driver gives the game, in bytes,
// over the card's own heaps (VK_EXT_memory_budget; false without it)
extern "C" bool ps2vk_memory_use(std::uint64_t *used, std::uint64_t *budget) {
    *used = *budget = 0;
    if (!g.memory_budget || !g.phys) return false;
    VkPhysicalDeviceMemoryBudgetPropertiesEXT b{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
    VkPhysicalDeviceMemoryProperties2 m{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2};
    m.pNext = &b;
    vkGetPhysicalDeviceMemoryProperties2(g.phys, &m);
    bool any_local = false;
    for (std::uint32_t i = 0; i < m.memoryProperties.memoryHeapCount; ++i)
        any_local |= (m.memoryProperties.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0;
    for (std::uint32_t i = 0; i < m.memoryProperties.memoryHeapCount; ++i)
        if (!any_local || m.memoryProperties.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) *used += b.heapUsage[i], *budget += b.heapBudget[i];
    return true;
}
