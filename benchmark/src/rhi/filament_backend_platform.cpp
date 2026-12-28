/*
 * HeavenBench — Filament RHI Backend: platform and GPU identity
 *
 * Native window handle extraction (dual X11/Wayland WSI, Android, Windows,
 * macOS) and Vulkan/OpenGL GPU, driver and telemetry queries. This is the
 * only translation unit that reads GPU-API specifics (AGENTS.md).
 * Part of FilamentBackend; see filament_backend.cpp.
 */
// nlohmann/json (via input_response.h) must precede the platform headers
// pulled in by filament_backend.h, whose X11 macros break json.hpp.
#include "benchmark/microprofiler.h"
#include "benchmark/input_response.h"
#include "rhi/filament_backend.h"
#include "rhi/filament_backend_internal.h"
#include "rhi/filament_util.h"
#include "rhi/opaque_depth_prepass_policy.h"
#include "rhi/hdr_surface_formats.h"
#include "rhi/screenshot_ppm.h"
#include "rhi/screenshot_hdr.h"
#include "rhi/features/cloud_feature.h"
#include "rhi/features/volumetric_cloud_feature.h"
#include "rhi/features/godrays_feature.h"
#include "rhi/features/ssgi_feature.h"
#include "rhi/features/volfog_feature.h"
#include "rhi/features/grass_feature.h"
#include "rhi/features/massive_foliage_feature.h"
#include "rhi/features/sky_feature.h"
#include "rhi/features/particle_feature.h"
#include "rhi/features/lens_flare_feature.h"
#include "rhi/features/wind_arrows_feature.h"
#include "rhi/features/rain_feature.h"
#include "rhi/features/wet_reflections_feature.h"
#include "rhi/features/advanced_materials_feature.h"
#include "rhi/post_process.h"
#include "rhi/scene_displacement_preparation.h"
#include "rhi/render_test_scene_assets.h"
#include "engine/render_test_scene_catalog.h"
#include "rhi/frame_timing.h"
#include "rhi/frame_generation/frame_generation_runtime.h"
#include "rhi/frame_generation/temporal_effects.h"
#if HEAVEN_HAS_FSR3
#include "rhi/frame_generation/frame_generation_platform.h"
#endif
#if HEAVEN_HAS_DLSS
#include "rhi/frame_generation/dlss_platform.h"
#endif
#include "rhi/profile_bridge.h"
#include "rhi/variable_rate_shading.h"
#include "engine/render_presets.h"
#include "engine/startup_timer.h"
#ifdef __APPLE__
#include "rhi/macos_surface.h"
#endif

#include <filament/Engine.h>
#include <filament/FrameHistoryStream.h>
#include <filament/Renderer.h>
#include <filament/Scene.h>
#include <filament/View.h>
#include <filament/Camera.h>
#include <filament/SwapChain.h>
#include <filament/Viewport.h>
#include <filament/Texture.h>
#include <filament/ColorGrading.h>
#include <filament/Options.h>
#include <filament/RenderableManager.h>
#include <filament/RenderTarget.h>

#include <utils/Entity.h>
#include <utils/EntityManager.h>
#include <utils/Path.h>
#include <utils/CString.h>

// GPU / render-API info. VulkanPlatform exposes the
// selected VkPhysicalDevice / VkInstance and pulls in BlueVK (Filament's
// Vulkan loader), giving us the vkGetPhysicalDevice* entry points used by
// gpu_info() on the Vulkan path. Platform.h provides the DeviceInfoType
// query used on the OpenGL fallback. This is the only TU that reads
// GPU-API specifics (AGENTS.md).
#include <backend/Platform.h>
#include <backend/PixelBufferDescriptor.h>
#include <backend/platforms/VulkanPlatform.h>
#ifdef __ANDROID__
#include <backend/platforms/VulkanPlatformAndroid.h>
#elifdef _WIN32
#include <backend/platforms/VulkanPlatformWindows.h>
#elifdef __APPLE__
#include <backend/platforms/VulkanPlatformApple.h>
#else
#include <backend/platforms/VulkanPlatformLinux.h>
#endif

#include <math/mat4.h>
#include <math/vec3.h>
#include <math/vec4.h>

#include <SDL2/SDL.h>
#include <SDL2/SDL_syswm.h>
#include <SDL2/SDL_vulkan.h>

#include <glm/glm.hpp>
#include <glm/gtc/type_ptr.hpp>

// Dear ImGui + filagui overlay. filagui::ImGuiHelper translates ImGui draw
// data into a Filament View/Scene; imgui.h gives us the immediate-mode API
// and the input-queue (io.AddMouse*/AddKeyEvent) used by overlay_handle_event.
#include <filagui/ImGuiHelper.h>
#include <imgui.h>

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cmath>
#include <algorithm>
#include <atomic>
#include <bit>
#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <unordered_set>
#include <vector>
#include <utility>

namespace heaven {

// ── Helper: extract native window handle from SDL ───────────────

// Returns a pointer to a statically-stored tagged struct that our
// patched Filament VulkanPlatformLinux understands. The tag's first
// 4 bytes tell the platform whether the rest of the struct holds
// Wayland (display+surface) or X11 (window id) data, so a single
// binary can drive either windowing system at runtime.

// The struct layout MUST stay in sync with `UgxLinuxNativeWindow`
// in lib/filament/.../vulkan/platform/VulkanPlatformLinux.cpp.

#if defined(__linux__) && !defined(__ANDROID__)
namespace {
constexpr uint32_t kUgxNativeWaylandTag = 0x57414c44u; // 'WALD'
constexpr uint32_t kUgxNativeX11Tag     = 0x58313158u; // 'X11X'
struct UgxLinuxNativeWindow {
    uint32_t       tag;
    struct wl_display* wl_display;
    struct wl_surface* wl_surface;
    uint32_t       width;
    uint32_t       height;
    unsigned long  x11_window;
};
} // anonymous namespace
#endif

void* FilamentBackend::get_native_window(SDL_Window* sdl_window) {
#ifdef __APPLE__
    if (!macos_surface_) {
        macos_surface_ = std::make_unique<MacOsSurface>(sdl_window);
    }
    return macos_surface_->native_layer();
#else
    SDL_SysWMinfo wmi;
    SDL_VERSION(&wmi.version);
    if (!SDL_GetWindowWMInfo(sdl_window, &wmi)) {
        std::fprintf(stderr, "FilamentBackend: SDL_GetWindowWMInfo failed: %s\n", SDL_GetError());
        return nullptr;
    }
#ifdef __ANDROID__
    if (wmi.subsystem == SDL_SYSWM_ANDROID) {
        std::printf("FilamentBackend: native window = Android\n");
        return reinterpret_cast<void*>(wmi.info.android.window);
    }
    std::fprintf(stderr, "FilamentBackend: unsupported SDL subsystem %d\n",
                 static_cast<int>(wmi.subsystem));
    return nullptr;
#elifdef __linux__
    // Static storage so the pointer stays valid for the program
    // lifetime (Filament keeps the native-window pointer around and
    // re-reads the extent on swap-chain recreation).
    static UgxLinuxNativeWindow native{};

    if (wmi.subsystem == SDL_SYSWM_X11) {
        if (engine_->getBackend() == filament::Engine::Backend::OPENGL) {
            // GLX consumes the XID itself, not our Vulkan dual-WSI structure.
            return std::bit_cast<void*>(wmi.info.x11.window);
        }
        native.tag        = kUgxNativeX11Tag;
        native.x11_window = static_cast<unsigned long>(wmi.info.x11.window);
        std::printf("FilamentBackend: native window = X11 (window=0x%lx)\n",
                    native.x11_window);
        return &native;
    }
    #if SDL_VERSION_ATLEAST(2, 0, 17)
    if (wmi.subsystem == SDL_SYSWM_WAYLAND) {
        if (engine_->getBackend() == filament::Engine::Backend::OPENGL) {
            std::fprintf(stderr,
                "FilamentBackend: OpenGL requires an X11 window on Linux\n");
            return nullptr;
        }
        int w = 0, h = 0;
        // The tagged native handle is consumed by our dual-WSI Filament patch
        // as the Vulkan surface extent. Wayland window coordinates are logical
        // units, but Vulkan swap-chain extents are physical drawable pixels.
        // Using SDL_GetWindowSize here made the swap chain undersized by the
        // compositor scale (2x on the affected SDR setup).
        SDL_Vulkan_GetDrawableSize(sdl_window, &w, &h);
        native.tag        = kUgxNativeWaylandTag;
        native.wl_display = wmi.info.wl.display;
        native.wl_surface = wmi.info.wl.surface;
        native.width      = static_cast<uint32_t>(w);
        native.height     = static_cast<uint32_t>(h);
        std::printf("FilamentBackend: native window = Wayland (%dx%d)\n", w, h);
        return &native;
    }
    #endif
    std::fprintf(stderr, "FilamentBackend: unsupported SDL subsystem %d\n",
                 static_cast<int>(wmi.subsystem));
    return nullptr;
#elifdef _WIN32
    return reinterpret_cast<void*>(wmi.info.win.window);
#else
    return nullptr;
#endif
#endif
}

// ── GPU / render-API info  ──────────────────────

namespace {

std::pair<DriverFamily, DriverVersionEncoding> vulkan_driver_identity(VkDriverId id) {
    using enum DriverFamily;
    using Encoding = DriverVersionEncoding;
    switch (id) {
        case VK_DRIVER_ID_NVIDIA_PROPRIETARY: return {Nvidia, Encoding::Nvidia};
        case VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS: return {Intel, Encoding::IntelWindows};
        case VK_DRIVER_ID_MESA_NVK: return {MesaNvk, Encoding::Mesa};
        case VK_DRIVER_ID_MESA_LLVMPIPE: return {Software, Encoding::Mesa};
        case VK_DRIVER_ID_GOOGLE_SWIFTSHADER: return {Software, Encoding::Unknown};
        case VK_DRIVER_ID_AMD_PROPRIETARY:
        case VK_DRIVER_ID_AMD_OPEN_SOURCE: return {Amd, Encoding::Unknown};
        case VK_DRIVER_ID_MESA_RADV:
        case VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA:
        case VK_DRIVER_ID_MESA_TURNIP:
        case VK_DRIVER_ID_MESA_V3DV:
        case VK_DRIVER_ID_MESA_PANVK:
        case VK_DRIVER_ID_MESA_VENUS:
        case VK_DRIVER_ID_MESA_DOZEN:
        case VK_DRIVER_ID_IMAGINATION_OPEN_SOURCE_MESA:
        case VK_DRIVER_ID_MESA_HONEYKRISP: return {Mesa, Encoding::Mesa};
        default: return {Unknown, Encoding::Unknown};
    }
}

bool supports_device_extension(VkPhysicalDevice device,
                               const char* extension_name) {
    using namespace bluevk;
    uint32_t count = 0;
    if (vkEnumerateDeviceExtensionProperties(device, nullptr, &count, nullptr) !=
            VK_SUCCESS ||
        count == 0) {
        return false;
    }
    std::vector<VkExtensionProperties> extensions(count);
    if (vkEnumerateDeviceExtensionProperties(
            device, nullptr, &count, extensions.data()) != VK_SUCCESS) {
        return false;
    }
    return std::ranges::any_of(extensions, [extension_name](const auto& ext) {
        return std::strcmp(ext.extensionName, extension_name) == 0;
    });
}


} // namespace

// The engine prefers Vulkan and falls back to OpenGL at construction, so
// render_api_name() reads the backend Filament ACTUALLY created
// (engine_->getBackend()) — the live driver path — rather than the fixed
// api() family string ("Filament"). This is what the Result_Report needs
// so the reported API matches the run.

std::string FilamentBackend::render_api_name() const {
    if (!engine_) return {};
    return engine_->getBackend() == filament::Engine::Backend::VULKAN
               ? "Vulkan"
               : "OpenGL";
}

// gpu_info() is the ONE place GPU-API specifics are read (AGENTS.md).
// On the Vulkan path it pulls the selected VkPhysicalDevice from Filament's
// VulkanPlatform and reads the selected device's model name and summed
// DEVICE_LOCAL memory-heap sizes (→ MB). On the OpenGL fallback it queries the
// cached GL vendor/renderer/version strings and leaves VRAM undetermined. Any datum
// the driver does not expose is left at its neutral default so the pure RunInfo
// formatter substitutes the Unknown_Value_Placeholder; the query never aborts.
IRhiBackend::GpuInfoRaw FilamentBackend::gpu_info() const {
    GpuInfoRaw info;  // neutral: empty model, vram_mb = -1
    if (!engine_) return info;

    if (engine_->getBackend() == filament::Engine::Backend::VULKAN) {
        using namespace bluevk;

        // Filament creates a VulkanPlatform for the Vulkan backend;
        // getPlatform() hands it back as the Platform base. We only reach
        // here when getBackend() == VULKAN, so the static_cast is safe and
        // we avoid depending on RTTI (Filament is built with -fno-rtti).
        auto* platform =
            static_cast<filament::backend::VulkanPlatform*>(engine_->getPlatform());
        if (!platform) return info;

        VkPhysicalDevice physical_device = platform->getPhysicalDevice();
        if (physical_device != VK_NULL_HANDLE) {
            VkPhysicalDeviceProperties props{};
            vkGetPhysicalDeviceProperties(physical_device, &props);
            info.model_name = props.deviceName;
            info.vendor_id = props.vendorID;
            info.device_id = props.deviceID;
            // apiVersion is already uint32_t. Decode the same fields as the
            // Vulkan C macros without their old-style casts.
            info.api_version = std::format(
                "{}.{}.{}", props.apiVersion >> 22U,
                (props.apiVersion >> 12U) & 0x3FFU,
                props.apiVersion & 0xFFFU);

            const bool has_driver_properties =
                props.apiVersion >= ((1U << 22U) | (2U << 12U)) ||
                supports_device_extension(
                    physical_device, VK_KHR_DRIVER_PROPERTIES_EXTENSION_NAME);
            const bool has_pci_bus_info = supports_device_extension(
                physical_device, VK_EXT_PCI_BUS_INFO_EXTENSION_NAME);

            VkPhysicalDeviceDriverProperties driver_props{
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
            VkPhysicalDevicePCIBusInfoPropertiesEXT pci_props{
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT};
            void* property_chain = nullptr;
            if (has_pci_bus_info) {
                pci_props.pNext = property_chain;
                property_chain = &pci_props;
            }
            if (has_driver_properties) {
                driver_props.pNext = property_chain;
                property_chain = &driver_props;
            }
            if (property_chain) {
                VkPhysicalDeviceProperties2 props2{
                    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
                props2.pNext = property_chain;
                vkGetPhysicalDeviceProperties2(physical_device, &props2);
            }
            if (has_driver_properties) {
                info.driver_name = driver_props.driverName;
                info.driver_info = driver_props.driverInfo;
                const auto [family, encoding] =
                    vulkan_driver_identity(driver_props.driverID);
                info.driver_family = family;
                info.driver_version = decode_driver_version(
                    encoding, props.driverVersion, info.driver_info);
            }
            if (info.driver_family == DriverFamily::Unknown) {
                info.driver_family = classify_driver_text(
                    info.driver_name, info.driver_info, info.model_name);
            }
            if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) {
                info.driver_family = DriverFamily::Software;
            }
            if (has_pci_bus_info) {
                info.pci_domain = static_cast<int>(pci_props.pciDomain);
                info.pci_bus = static_cast<int>(pci_props.pciBus);
                info.pci_device = static_cast<int>(pci_props.pciDevice);
                info.pci_function = static_cast<int>(pci_props.pciFunction);
            }

#ifndef __APPLE__
            // VRAM ≈ the sum of every DEVICE_LOCAL memory heap, bytes → MB.
            VkPhysicalDeviceMemoryProperties mem_props{};
            vkGetPhysicalDeviceMemoryProperties(physical_device, &mem_props);
            VkDeviceSize device_local_bytes = 0;
            for (uint32_t i = 0; i < mem_props.memoryHeapCount; ++i) {
                if (mem_props.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
                    device_local_bytes += mem_props.memoryHeaps[i].size;
                }
            }
            info.vram_mb = static_cast<long>(device_local_bytes / (VkDeviceSize{1024} * 1024));
#endif
            // Apple Silicon's device-local heaps use unified memory. Keep the
            // dedicated VRAM field unavailable instead of reporting system RAM.
        }

        return info;
    }

    // Filament caches these strings from its active GL context. Querying them
    // through Platform needs no context switch and cannot pick another adapter.
    // GL exposes no portable VRAM or PCI identity, so those stay undetermined.
    if (auto* platform = engine_->getPlatform()) {
        using InfoType = filament::backend::Platform::DeviceInfoType;
        auto* const driver =
            const_cast<filament::backend::Driver*>(engine_->getDriver());
        const utils::CString renderer = platform->getDeviceInfo(
            InfoType::OPENGL_RENDERER, driver);
        const utils::CString vendor = platform->getDeviceInfo(
            InfoType::OPENGL_VENDOR, driver);
        const utils::CString version = platform->getDeviceInfo(
            InfoType::OPENGL_VERSION, driver);
        if (!renderer.empty()) {
            info.model_name = renderer.c_str();
        }
        if (!vendor.empty()) info.driver_name = vendor.c_str();
        if (!version.empty()) info.driver_info = version.c_str();
        const auto details = describe_opengl_driver(
            info.driver_name, info.model_name, info.driver_info);
        info.driver_family = details.family;
        info.driver_version = details.driver_version;
        info.api_version = details.api_version;
    }
    return info;
}

IRhiBackend::GpuTelemetry FilamentBackend::gpu_telemetry() const {
    GpuTelemetry telemetry;
    if (!engine_) return telemetry;

    const GpuInfoRaw info = gpu_info();
    if (!gpu_sensor_telemetry_) {
        gpu_sensor_telemetry_ = std::make_unique<profile::GpuSensorTelemetry>(profile::PciIdentity{
            info.vendor_id, info.device_id, info.pci_domain, info.pci_bus,
            info.pci_device, info.pci_function});
    }
    static_cast<profile::GpuSensorReading&>(telemetry) = gpu_sensor_telemetry_->latest();
    if (telemetry.device_vram_total_mb < 0.0 && info.vram_mb >= 0) {
        telemetry.device_vram_total_mb = static_cast<double>(info.vram_mb);
    }

    if (engine_->getBackend() == filament::Engine::Backend::VULKAN) {
        using namespace bluevk;
        auto* platform = static_cast<filament::backend::VulkanPlatform*>(
            engine_->getPlatform());
        auto* const physical_device =
            platform ? platform->getPhysicalDevice() : VK_NULL_HANDLE;
        if (physical_device != VK_NULL_HANDLE && supports_device_extension(
                physical_device, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME)) {
            VkPhysicalDeviceMemoryBudgetPropertiesEXT budget{
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
            VkPhysicalDeviceMemoryProperties2 memory{
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2};
            memory.pNext = &budget;
            vkGetPhysicalDeviceMemoryProperties2(physical_device, &memory);

            VkDeviceSize usage_bytes = 0;
            VkDeviceSize budget_bytes = 0;
            for (uint32_t i = 0; i < memory.memoryProperties.memoryHeapCount; ++i) {
                if (memory.memoryProperties.memoryHeaps[i].flags &
                    VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
                    usage_bytes += budget.heapUsage[i];
                    budget_bytes += budget.heapBudget[i];
                }
            }
            telemetry.process_vram_used_mb =
                static_cast<double>(usage_bytes) / (1024.0 * 1024.0);
            telemetry.process_vram_budget_mb =
                static_cast<double>(budget_bytes) / (1024.0 * 1024.0);
        }
    }

    return telemetry;
}

} // namespace heaven
