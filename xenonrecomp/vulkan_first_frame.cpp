#include "vulkan_first_frame.h"

#include <windows.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <fstream>
#include <format>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <vector>

namespace wrathfall::xenon {
namespace {

// Pinned Xenia's BSD-licensed Xenos conversion shaders. Their source is under
// src/xenia/gpu/shaders in the checkout supplied to CMake.
#include "resolve_fast_32bpp_1x2xmsaa_cs.h"
#include "texture_load_32bpb_cs.h"
#include "guest_output_bilinear_ps.h"
#include "guest_output_triangle_strip_rect_vs.h"

constexpr uint32_t kTileWidth = 80, kTileHeight = 16, kEdramTiles = 2048;
constexpr uint32_t kWordsPerTile = kTileWidth * kTileHeight;
constexpr uint32_t kTextureTile = 32;
constexpr auto kDepthFormat = VK_FORMAT_D24_UNORM_S8_UINT;
constexpr auto kDepthAspects = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
constexpr auto kDepthStages = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                              VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;

void Require(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}

void Check(VkResult result, const char* action) {
  if (result != VK_SUCCESS)
    throw std::runtime_error(std::string(action) + " returned " + std::to_string(result));
}

template <typename T>
T Proc(PFN_vkVoidFunction function, const char* name) {
  if (!function) throw std::runtime_error(std::string("Missing Vulkan function ") + name);
  return reinterpret_cast<T>(function);
}

uint32_t CeilDiv(uint32_t value, uint32_t divisor) { return (value + divisor - 1) / divisor; }

uint32_t ReadBigWord(std::span<const uint8_t> bytes, size_t index) {
  uint32_t little;
  std::memcpy(&little, bytes.data() + index * sizeof(little), sizeof(little));
  return __builtin_bswap32(little);
}

template <typename T>
std::vector<T> ReadBinary(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary | std::ios::ate);
  input.exceptions(std::ios::failbit | std::ios::badbit);
  const auto size = input.tellg();
  Require(size > 0 && size <= 1024 * 1024 && size % sizeof(T) == 0, "Invalid private shader file size.");
  input.seekg(0);
  std::vector<T> result(size / sizeof(T));
  input.read(reinterpret_cast<char*>(result.data()), size);
  return result;
}

std::vector<uint32_t> ReadGuestShader(const std::filesystem::path& path) {
  auto words = ReadBinary<uint32_t>(path);
  for (auto& word : words) word = __builtin_bswap32(word);
  return words;
}

uint32_t SwapEndian(uint32_t value, uint32_t mode) {
  switch (mode) {
    case 1: return ((value << 8) & 0xFF00FF00) | ((value >> 8) & 0x00FF00FF);
    case 2: return __builtin_bswap32(value);
    case 3: return std::rotl(value, 16);
    default: return value;
  }
}

uint32_t SwapRedBlue(uint32_t value) {
  return (value & 0xFF00FF00) | ((value & 0xFF) << 16) | ((value >> 16) & 0xFF);
}

uint32_t EdramOffset(uint32_t base, uint32_t pitch, uint32_t x, uint32_t y, bool depth) {
  const auto tile = (base + y / kTileHeight * pitch + x / kTileWidth) % kEdramTiles;
  const auto localX = (x + (depth ? kTileWidth / 2 : 0)) % kTileWidth;
  return tile * kWordsPerTile + y % kTileHeight * kTileWidth + localX;
}

// 32-bit Xenos 2D macro-tile addressing, including pipe and bank selection.
uint32_t TiledOffset(uint32_t pitch, uint32_t x, uint32_t y) {
  const auto macro = (y / kTextureTile) * (pitch / kTextureTile) + x / kTextureTile;
  const auto offset = (macro * 64 + ((y >> 1) & 7) * 8 + (x & 7)) * 4;
  const auto pipe = ((x >> 3) & 3) ^ ((y >> 2) & 2);
  return (offset & 15) | ((y & 1) << 4) | ((offset & 16) << 1) |
         (pipe << 6) | ((offset & 224) << 3) | ((y & 16) << 7) | ((offset >> 8) << 12);
}

VkComponentMapping FrontBufferMapping(uint32_t mapping) {
  constexpr std::array selectors{VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G,
      VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_A, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ONE};
  std::array<VkComponentSwizzle, 4> components{};
  for (uint32_t channel = 0; channel < components.size(); ++channel) {
    const auto selector = (mapping >> (channel * 3)) & 7;
    Require(selector < selectors.size(), "Unsupported Xenos front-buffer component selector.");
    components[channel] = selectors[selector];
  }
  return {components[0], components[1], components[2], components[3]};
}

uint32_t Swizzle(uint32_t pixel, VkComponentMapping mapping) {
  const std::array components{mapping.r, mapping.g, mapping.b, mapping.a};
  uint32_t result = 0;
  for (uint32_t channel = 0; channel < components.size(); ++channel) {
    const auto component = components[channel];
    const auto value = component >= VK_COMPONENT_SWIZZLE_R ?
        (pixel >> ((component - VK_COMPONENT_SWIZZLE_R) * 8)) & 255 :
        component == VK_COMPONENT_SWIZZLE_ONE ? 255 : 0;
    result |= value << (channel * 8);
  }
  return result;
}

class Resources {
 public:
  ~Resources() {
    for (auto i = cleanup_.rbegin(); i != cleanup_.rend(); ++i) (*i)();
  }
  template <typename T> void Own(T cleanup) { cleanup_.emplace_back(std::move(cleanup)); }
  Resources() = default;
  Resources(const Resources&) = delete;
  Resources& operator=(const Resources&) = delete;
 private:
  std::vector<std::function<void()>> cleanup_;
};

struct Buffer {
  VkBuffer handle;
  uint8_t* mapped;
  VkDeviceSize size;
};
struct Image {
  VkImage handle;
  VkImageView view;
};

class PresentationWindow {
 public:
  void Create(bool visible) {
    const auto process = GetModuleHandleW(nullptr);
    const WNDCLASSW windowClass{0, WindowProc, 0, 0, process, nullptr, nullptr, nullptr, nullptr, ClassName};
    registered_ = RegisterClassW(&windowClass) != 0;
    Require(registered_, "Could not register the Vulkan presentation window class.");
    constexpr auto style = WS_OVERLAPPEDWINDOW;
    RECT rect{0, 0, 1280, 720};
    Require(AdjustWindowRect(&rect, style, FALSE) != 0, "Could not size the Vulkan presentation window.");
    handle = CreateWindowExW(0, ClassName, L"WrathFall", style, CW_USEDEFAULT, CW_USEDEFAULT,
        rect.right - rect.left, rect.bottom - rect.top, nullptr, nullptr, process, this);
    Require(handle != nullptr, "Could not create the Vulkan presentation window.");
    if (visible) ShowWindow(handle, SW_SHOW);
  }
  ~PresentationWindow() {
    if (handle) DestroyWindow(handle);
    if (registered_) UnregisterClassW(ClassName, GetModuleHandleW(nullptr));
  }
  bool Pump() {
    if (!handle) return true;
    MSG message;
    while (PeekMessageW(&message, handle, 0, 0, PM_REMOVE)) {
      TranslateMessage(&message);
      DispatchMessageW(&message);
    }
    return !closed_;
  }
  HWND handle = nullptr;
 private:
  static LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_NCCREATE) {
      const auto* data = reinterpret_cast<const CREATESTRUCTW*>(lparam);
      SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(data->lpCreateParams));
    } else if (message == WM_CLOSE) {
      auto* window = reinterpret_cast<PresentationWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
      if (window) window->closed_ = true;
      ShowWindow(hwnd, SW_HIDE);
      return 0;
    }
    return DefWindowProcW(hwnd, message, wparam, lparam);
  }
  static constexpr wchar_t ClassName[] = L"WrathFallVulkanPresentation";
  bool registered_ = false, closed_ = false;
};

enum class Display { None, Hidden, Visible };

class Vulkan {
 public:
  ~Vulkan() {
    if (device) {
      if (pool) Device<PFN_vkDestroyCommandPool>("vkDestroyCommandPool")(device, pool, nullptr);
      Device<PFN_vkDestroyDevice>("vkDestroyDevice")(device, nullptr);
    }
    if (surface) Instance<PFN_vkDestroySurfaceKHR>("vkDestroySurfaceKHR")(instance, surface, nullptr);
    if (instance) Instance<PFN_vkDestroyInstance>("vkDestroyInstance")(instance, nullptr);
    if (library) FreeLibrary(library);
  }
  void Init(Display display = Display::None);
  template <typename T> T Instance(const char* name) { return Proc<T>(get_instance(instance, name), name); }
  template <typename T> T Device(const char* name) { return Proc<T>(get_device(device, name), name); }
  VkDeviceMemory Allocate(const VkMemoryRequirements& requirements, VkMemoryPropertyFlags flags);
  Buffer CreateBuffer(Resources& resources, VkDeviceSize size, VkBufferUsageFlags usage);
  Image CreateImage(Resources& resources, uint32_t width, uint32_t height, VkFormat format,
                    VkSampleCountFlagBits samples, VkImageAspectFlags aspects, VkImageUsageFlags usage,
                    VkComponentMapping components = {}, VkImageViewType viewType = VK_IMAGE_VIEW_TYPE_2D);
  VkShaderModule Module(Resources& resources, std::span<const uint32_t> code);
  VkDescriptorSetLayout SetLayout(Resources& resources, std::span<const VkDescriptorSetLayoutBinding> bindings);
  VkPipelineLayout PipelineLayout(Resources& resources, std::span<const VkDescriptorSetLayout> sets,
                                  uint32_t pushSize = 0);
  std::vector<VkDescriptorSet> BindBuffers(Resources& resources, std::span<const VkDescriptorSetLayout> layouts,
      std::span<const VkDescriptorType> types, std::span<const uint32_t> setIndices,
      std::span<const uint32_t> bindings, std::span<const Buffer> buffers,
      std::span<const VkDescriptorImageInfo> images = {});
  void Run(const std::function<void(VkCommandBuffer)>& record, VkSemaphore signal = VK_NULL_HANDLE);
  void ImageBarrier(VkCommandBuffer command, VkImage image, VkImageAspectFlags aspects,
                    VkImageLayout oldLayout, VkImageLayout newLayout, VkPipelineStageFlags sourceStage,
                    VkPipelineStageFlags destStage, VkAccessFlags sourceAccess, VkAccessFlags destAccess);
  void HostReadBarrier(VkCommandBuffer command, VkPipelineStageFlags stage, VkAccessFlags access);

  HMODULE library = nullptr;
  PFN_vkGetInstanceProcAddr get_instance = nullptr;
  PFN_vkGetDeviceProcAddr get_device = nullptr;
  VkInstance instance = VK_NULL_HANDLE;
  VkPhysicalDevice physical = VK_NULL_HANDLE;
  PresentationWindow window;
  VkSurfaceKHR surface = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  VkQueue queue = VK_NULL_HANDLE;
  VkCommandPool pool = VK_NULL_HANDLE;
  VkCommandBuffer command = VK_NULL_HANDLE;
  VkPhysicalDeviceProperties properties{};
  VkPhysicalDeviceMemoryProperties memory{};
};

#define INSTANCE_FN(name) const auto name = Instance<PFN_##name>(#name)
#define DEVICE_FN(name) const auto name = Device<PFN_##name>(#name)

void Vulkan::Init(Display display) {
  library = LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  Require(library != nullptr, "The Vulkan loader was not found.");
  get_instance = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(library, "vkGetInstanceProcAddr"));
  Require(get_instance != nullptr, "The Vulkan loader has no entry point.");
  INSTANCE_FN(vkCreateInstance);
  VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  app.pApplicationName = "WrathFall XenonRecomp offline";
  app.apiVersion = VK_API_VERSION_1_3;
  VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  info.pApplicationInfo = &app;
  constexpr std::array surfaceExtensions{VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME};
  if (display != Display::None) {
    info.enabledExtensionCount = uint32_t(surfaceExtensions.size());
    info.ppEnabledExtensionNames = surfaceExtensions.data();
  }
  Check(vkCreateInstance(&info, nullptr, &instance), "vkCreateInstance");
  if (display != Display::None) {
    window.Create(display == Display::Visible);
    INSTANCE_FN(vkCreateWin32SurfaceKHR);
    const VkWin32SurfaceCreateInfoKHR windowsSurface{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR,
        nullptr, 0, GetModuleHandleW(nullptr), window.handle};
    Check(vkCreateWin32SurfaceKHR(instance, &windowsSurface, nullptr, &surface), "vkCreateWin32SurfaceKHR");
  }

  INSTANCE_FN(vkEnumeratePhysicalDevices);
  INSTANCE_FN(vkGetPhysicalDeviceProperties2);
  INSTANCE_FN(vkGetPhysicalDeviceFeatures2);
  INSTANCE_FN(vkGetPhysicalDeviceMemoryProperties);
  INSTANCE_FN(vkGetPhysicalDeviceQueueFamilyProperties);
  INSTANCE_FN(vkGetPhysicalDeviceImageFormatProperties);
  INSTANCE_FN(vkCreateDevice);
  INSTANCE_FN(vkGetDeviceProcAddr);
  get_device = vkGetDeviceProcAddr;
  uint32_t count = 0;
  Check(vkEnumeratePhysicalDevices(instance, &count, nullptr), "Enumerate Vulkan adapters");
  std::vector<VkPhysicalDevice> adapters(count);
  Check(vkEnumeratePhysicalDevices(instance, &count, adapters.data()), "Read Vulkan adapters");
  uint32_t family = 0;
  for (auto adapter : adapters) {
    VkPhysicalDeviceDepthStencilResolveProperties resolve{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_STENCIL_RESOLVE_PROPERTIES};
    VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &resolve};
    vkGetPhysicalDeviceProperties2(adapter, &props);
    if (props.properties.apiVersion < VK_API_VERSION_1_3 || !props.properties.limits.standardSampleLocations ||
        !(resolve.supportedDepthResolveModes & VK_RESOLVE_MODE_SAMPLE_ZERO_BIT) ||
        !(resolve.supportedStencilResolveModes & VK_RESOLVE_MODE_SAMPLE_ZERO_BIT)) continue;

    VkPhysicalDeviceDynamicRenderingFeatures rendering{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES};
    VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &rendering};
    vkGetPhysicalDeviceFeatures2(adapter, &features);
    if (!rendering.dynamicRendering || !features.features.depthClamp) continue;
    VkImageFormatProperties depthInfo;
    const auto depthStatus = vkGetPhysicalDeviceImageFormatProperties(adapter, kDepthFormat, VK_IMAGE_TYPE_2D,
        VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        0, &depthInfo);
    if (depthStatus != VK_SUCCESS || !(depthInfo.sampleCounts & VK_SAMPLE_COUNT_4_BIT)) continue;

    uint32_t families = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(adapter, &families, nullptr);
    std::vector<VkQueueFamilyProperties> queues(families);
    vkGetPhysicalDeviceQueueFamilyProperties(adapter, &families, queues.data());
    constexpr auto needed = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
    for (family = 0; family < families; ++family) {
      if ((queues[family].queueFlags & needed) != needed || !queues[family].queueCount) continue;
      if (surface) {
        VkBool32 supported = VK_FALSE;
        INSTANCE_FN(vkGetPhysicalDeviceSurfaceSupportKHR);
        Check(vkGetPhysicalDeviceSurfaceSupportKHR(adapter, family, surface, &supported), "Query Vulkan presentation support");
        if (!supported) continue;
      }
      break;
    }
    if (family == families) continue;

    const float priority = 1;
    VkDeviceQueueCreateInfo queueInfo{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, family, 1, &priority};
    VkDeviceCreateInfo deviceInfo{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &rendering, 0, 1, &queueInfo};
    deviceInfo.pEnabledFeatures = &features.features;
    const char* swapchain = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    if (surface) {
      deviceInfo.enabledExtensionCount = 1;
      deviceInfo.ppEnabledExtensionNames = &swapchain;
    }
    Check(vkCreateDevice(adapter, &deviceInfo, nullptr, &device), "vkCreateDevice");
    physical = adapter;
    properties = props.properties;
    vkGetPhysicalDeviceMemoryProperties(adapter, &memory);
    break;
  }
  Require(device != VK_NULL_HANDLE, "No Vulkan 1.3 adapter supports the required D24S8, 4x MSAA and stencil resolve.");
  DEVICE_FN(vkGetDeviceQueue);
  DEVICE_FN(vkCreateCommandPool);
  DEVICE_FN(vkAllocateCommandBuffers);
  vkGetDeviceQueue(device, family, 0, &queue);
  const VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, 0, family};
  Check(vkCreateCommandPool(device, &poolInfo, nullptr, &pool), "vkCreateCommandPool");
  const VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr,
      pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
  Check(vkAllocateCommandBuffers(device, &alloc, &command), "vkAllocateCommandBuffers");
}

VkDeviceMemory Vulkan::Allocate(const VkMemoryRequirements& requirements, VkMemoryPropertyFlags flags) {
  DEVICE_FN(vkAllocateMemory);
  for (uint32_t i = 0; i < memory.memoryTypeCount; ++i) {
    if (!(requirements.memoryTypeBits & (1u << i)) || (memory.memoryTypes[i].propertyFlags & flags) != flags) continue;
    const VkMemoryAllocateInfo info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, requirements.size, i};
    VkDeviceMemory allocation = VK_NULL_HANDLE;
    Check(vkAllocateMemory(device, &info, nullptr, &allocation), "vkAllocateMemory");
    return allocation;
  }
  throw std::runtime_error("No Vulkan memory type matches the required properties.");
}

Buffer Vulkan::CreateBuffer(Resources& resources, VkDeviceSize size, VkBufferUsageFlags usage) {
  DEVICE_FN(vkCreateBuffer);
  DEVICE_FN(vkDestroyBuffer);
  DEVICE_FN(vkGetBufferMemoryRequirements);
  DEVICE_FN(vkBindBufferMemory);
  DEVICE_FN(vkFreeMemory);
  DEVICE_FN(vkMapMemory);
  DEVICE_FN(vkUnmapMemory);
  struct Allocation {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void* mapping = nullptr;
  };
  auto allocation = std::make_shared<Allocation>();
  resources.Own([=, this] {
    if (allocation->mapping) vkUnmapMemory(device, allocation->memory);
    if (allocation->buffer) vkDestroyBuffer(device, allocation->buffer, nullptr);
    if (allocation->memory) vkFreeMemory(device, allocation->memory, nullptr);
  });
  VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, size, usage};
  Check(vkCreateBuffer(device, &info, nullptr, &allocation->buffer), "vkCreateBuffer");
  VkMemoryRequirements requirements;
  vkGetBufferMemoryRequirements(device, allocation->buffer, &requirements);
  allocation->memory = Allocate(requirements, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  Check(vkBindBufferMemory(device, allocation->buffer, allocation->memory, 0), "vkBindBufferMemory");
  Check(vkMapMemory(device, allocation->memory, 0, size, 0, &allocation->mapping), "vkMapMemory");
  return {allocation->buffer, static_cast<uint8_t*>(allocation->mapping), size};
}

Image Vulkan::CreateImage(Resources& resources, uint32_t width, uint32_t height, VkFormat format,
                          VkSampleCountFlagBits samples, VkImageAspectFlags aspects, VkImageUsageFlags usage,
                          VkComponentMapping components, VkImageViewType viewType) {
  DEVICE_FN(vkCreateImage);
  DEVICE_FN(vkDestroyImage);
  DEVICE_FN(vkGetImageMemoryRequirements);
  DEVICE_FN(vkBindImageMemory);
  DEVICE_FN(vkFreeMemory);
  DEVICE_FN(vkCreateImageView);
  DEVICE_FN(vkDestroyImageView);
  struct Allocation {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
  };
  auto allocation = std::make_shared<Allocation>();
  resources.Own([=, this] {
    if (allocation->view) vkDestroyImageView(device, allocation->view, nullptr);
    if (allocation->image) vkDestroyImage(device, allocation->image, nullptr);
    if (allocation->memory) vkFreeMemory(device, allocation->memory, nullptr);
  });
  VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, nullptr, 0, VK_IMAGE_TYPE_2D, format,
      {width, height, 1}, 1, 1, samples, VK_IMAGE_TILING_OPTIMAL, usage};
  Check(vkCreateImage(device, &info, nullptr, &allocation->image), "vkCreateImage");
  VkMemoryRequirements requirements;
  vkGetImageMemoryRequirements(device, allocation->image, &requirements);
  allocation->memory = Allocate(requirements, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  Check(vkBindImageMemory(device, allocation->image, allocation->memory, 0), "vkBindImageMemory");
  const VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0, allocation->image,
      viewType, format, components, {aspects, 0, 1, 0, 1}};
  Check(vkCreateImageView(device, &view, nullptr, &allocation->view), "vkCreateImageView");
  return {allocation->image, allocation->view};
}

VkShaderModule Vulkan::Module(Resources& resources, std::span<const uint32_t> code) {
  Require(code.size() >= 5 && code.front() == 0x07230203, "Invalid SPIR-V shader header.");
  DEVICE_FN(vkCreateShaderModule);
  DEVICE_FN(vkDestroyShaderModule);
  const VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0,
      code.size_bytes(), code.data()};
  VkShaderModule shader = VK_NULL_HANDLE;
  Check(vkCreateShaderModule(device, &info, nullptr, &shader), "vkCreateShaderModule");
  resources.Own([=, this] { vkDestroyShaderModule(device, shader, nullptr); });
  return shader;
}

VkDescriptorSetLayout Vulkan::SetLayout(Resources& resources, std::span<const VkDescriptorSetLayoutBinding> bindings) {
  DEVICE_FN(vkCreateDescriptorSetLayout);
  DEVICE_FN(vkDestroyDescriptorSetLayout);
  const VkDescriptorSetLayoutCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0,
      uint32_t(bindings.size()), bindings.data()};
  VkDescriptorSetLayout layout = VK_NULL_HANDLE;
  Check(vkCreateDescriptorSetLayout(device, &info, nullptr, &layout), "vkCreateDescriptorSetLayout");
  resources.Own([=, this] { vkDestroyDescriptorSetLayout(device, layout, nullptr); });
  return layout;
}

VkPipelineLayout Vulkan::PipelineLayout(Resources& resources, std::span<const VkDescriptorSetLayout> sets, uint32_t pushSize) {
  DEVICE_FN(vkCreatePipelineLayout);
  DEVICE_FN(vkDestroyPipelineLayout);
  const VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, pushSize};
  const VkPipelineLayoutCreateInfo info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0,
      uint32_t(sets.size()), sets.data(), pushSize ? 1u : 0u, pushSize ? &range : nullptr};
  VkPipelineLayout layout = VK_NULL_HANDLE;
  Check(vkCreatePipelineLayout(device, &info, nullptr, &layout), "vkCreatePipelineLayout");
  resources.Own([=, this] { vkDestroyPipelineLayout(device, layout, nullptr); });
  return layout;
}

std::vector<VkDescriptorSet> Vulkan::BindBuffers(Resources& resources, std::span<const VkDescriptorSetLayout> layouts,
    std::span<const VkDescriptorType> types, std::span<const uint32_t> setIndices,
    std::span<const uint32_t> bindings, std::span<const Buffer> buffers,
    std::span<const VkDescriptorImageInfo> images) {
  DEVICE_FN(vkCreateDescriptorPool);
  DEVICE_FN(vkDestroyDescriptorPool);
  DEVICE_FN(vkAllocateDescriptorSets);
  DEVICE_FN(vkUpdateDescriptorSets);
  std::vector<VkDescriptorPoolSize> sizes;
  for (auto type : types) {
    auto entry = std::ranges::find(sizes, type, &VkDescriptorPoolSize::type);
    if (entry == sizes.end()) sizes.push_back({type, 1});
    else ++entry->descriptorCount;
  }
  const VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0,
      uint32_t(layouts.size()), uint32_t(sizes.size()), sizes.data()};
  VkDescriptorPool descriptorPool = VK_NULL_HANDLE;
  Check(vkCreateDescriptorPool(device, &poolInfo, nullptr, &descriptorPool), "vkCreateDescriptorPool");
  resources.Own([=, this] { vkDestroyDescriptorPool(device, descriptorPool, nullptr); });
  const VkDescriptorSetAllocateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, descriptorPool,
      uint32_t(layouts.size()), layouts.data()};
  std::vector<VkDescriptorSet> sets(layouts.size());
  Check(vkAllocateDescriptorSets(device, &info, sets.data()), "vkAllocateDescriptorSets");
  std::vector<VkDescriptorBufferInfo> bufferInfo(buffers.size());
  std::vector<VkWriteDescriptorSet> writes(types.size());
  for (size_t i = 0; i < buffers.size(); ++i) {
    bufferInfo[i] = {buffers[i].handle, 0, buffers[i].size};
    writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[setIndices[i]], bindings[i],
        0, 1, types[i], nullptr, &bufferInfo[i]};
  }
  for (size_t i = 0; i < images.size(); ++i) {
    const size_t j = buffers.size() + i;
    writes[j] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[setIndices[j]], bindings[j],
        0, 1, types[j], &images[i]};
  }
  vkUpdateDescriptorSets(device, uint32_t(writes.size()), writes.data(), 0, nullptr);
  return sets;
}

void Vulkan::Run(const std::function<void(VkCommandBuffer)>& record, VkSemaphore signal) {
  DEVICE_FN(vkResetCommandPool);
  DEVICE_FN(vkBeginCommandBuffer);
  DEVICE_FN(vkEndCommandBuffer);
  DEVICE_FN(vkQueueSubmit);
  DEVICE_FN(vkQueueWaitIdle);
  Check(vkResetCommandPool(device, pool, 0), "vkResetCommandPool");
  const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
      VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
  Check(vkBeginCommandBuffer(command, &begin), "vkBeginCommandBuffer");
  record(command);
  Check(vkEndCommandBuffer(command), "vkEndCommandBuffer");
  VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  submit.commandBufferCount = 1;
  submit.pCommandBuffers = &command;
  if (signal) {
    submit.signalSemaphoreCount = 1;
    submit.pSignalSemaphores = &signal;
  }
  Check(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE), "vkQueueSubmit");
  Check(vkQueueWaitIdle(queue), "vkQueueWaitIdle");
}

void Vulkan::ImageBarrier(VkCommandBuffer command, VkImage image, VkImageAspectFlags aspects,
                          VkImageLayout oldLayout, VkImageLayout newLayout, VkPipelineStageFlags sourceStage,
                          VkPipelineStageFlags destStage, VkAccessFlags sourceAccess, VkAccessFlags destAccess) {
  DEVICE_FN(vkCmdPipelineBarrier);
  const VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, sourceAccess, destAccess,
      oldLayout, newLayout, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, image, {aspects, 0, 1, 0, 1}};
  vkCmdPipelineBarrier(command, sourceStage, destStage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
}

void Vulkan::HostReadBarrier(VkCommandBuffer command, VkPipelineStageFlags stage, VkAccessFlags access) {
  DEVICE_FN(vkCmdPipelineBarrier);
  const VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, access, VK_ACCESS_HOST_READ_BIT};
  vkCmdPipelineBarrier(command, stage, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
}

class FrontBufferComposite {
 public:
  FrontBufferComposite(Vulkan& gpu, VkFormat outputFormat) : gpu_(gpu) {
    constexpr auto fragment = VK_SHADER_STAGE_FRAGMENT_BIT;
    constexpr std::array bindings{
        VkDescriptorSetLayoutBinding{0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, fragment, nullptr},
        VkDescriptorSetLayoutBinding{1, VK_DESCRIPTOR_TYPE_SAMPLER, 1, fragment, nullptr}};
    const auto setLayout = gpu.SetLayout(resources_, bindings);
    constexpr std::array ranges{
        VkPushConstantRange{VK_SHADER_STAGE_VERTEX_BIT, 0, 16},
        VkPushConstantRange{VK_SHADER_STAGE_FRAGMENT_BIT, 16, 16}};
    const VkPipelineLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0,
        1, &setLayout, uint32_t(ranges.size()), ranges.data()};
    Check(gpu.Device<PFN_vkCreatePipelineLayout>("vkCreatePipelineLayout")(gpu.device, &layoutInfo, nullptr, &layout_),
        "Create front-buffer pipeline layout");
    const auto destroyLayout = gpu.Device<PFN_vkDestroyPipelineLayout>("vkDestroyPipelineLayout");
    resources_.Own([device = gpu.device, layout = layout_, destroyLayout] { destroyLayout(device, layout, nullptr); });

    const VkSamplerCreateInfo samplerInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, nullptr, 0,
        VK_FILTER_LINEAR, VK_FILTER_LINEAR, VK_SAMPLER_MIPMAP_MODE_NEAREST,
        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
    Check(gpu.Device<PFN_vkCreateSampler>("vkCreateSampler")(gpu.device, &samplerInfo, nullptr, &sampler_),
        "Create front-buffer sampler");
    const auto destroySampler = gpu.Device<PFN_vkDestroySampler>("vkDestroySampler");
    resources_.Own([device = gpu.device, sampler = sampler_, destroySampler] { destroySampler(device, sampler, nullptr); });

    constexpr std::array sizes{VkDescriptorPoolSize{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1},
        VkDescriptorPoolSize{VK_DESCRIPTOR_TYPE_SAMPLER, 1}};
    const VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0,
        1, uint32_t(sizes.size()), sizes.data()};
    VkDescriptorPool pool;
    Check(gpu.Device<PFN_vkCreateDescriptorPool>("vkCreateDescriptorPool")(gpu.device, &poolInfo, nullptr, &pool),
        "Create front-buffer descriptors");
    const auto destroyPool = gpu.Device<PFN_vkDestroyDescriptorPool>("vkDestroyDescriptorPool");
    resources_.Own([device = gpu.device, pool, destroyPool] { destroyPool(device, pool, nullptr); });
    const VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, pool, 1, &setLayout};
    Check(gpu.Device<PFN_vkAllocateDescriptorSets>("vkAllocateDescriptorSets")(gpu.device, &allocate, &set_),
        "Allocate front-buffer descriptors");

    Resources modules;
    const std::array shaders{
        VkPipelineShaderStageCreateInfo{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
            VK_SHADER_STAGE_VERTEX_BIT, gpu.Module(modules, guest_output_triangle_strip_rect_vs), "main"},
        VkPipelineShaderStageCreateInfo{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
            fragment, gpu.Module(modules, guest_output_bilinear_ps), "main"}};
    const VkPipelineVertexInputStateCreateInfo vertices{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    const VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        nullptr, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP};
    const VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        nullptr, 0, 1, nullptr, 1, nullptr};
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.lineWidth = 1.0f;
    const VkPipelineMultisampleStateCreateInfo samples{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        nullptr, 0, VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState color{};
    color.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                          VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend.attachmentCount = 1;
    blend.pAttachments = &color;
    constexpr std::array dynamicStates{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    const VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        nullptr, 0, uint32_t(dynamicStates.size()), dynamicStates.data()};
    const VkPipelineRenderingCreateInfo target{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, nullptr,
        0, 1, &outputFormat};
    VkGraphicsPipelineCreateInfo pipe{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &target};
    pipe.stageCount = uint32_t(shaders.size());
    pipe.pStages = shaders.data();
    pipe.pVertexInputState = &vertices;
    pipe.pInputAssemblyState = &assembly;
    pipe.pViewportState = &viewport;
    pipe.pRasterizationState = &raster;
    pipe.pMultisampleState = &samples;
    pipe.pColorBlendState = &blend;
    pipe.pDynamicState = &dynamic;
    pipe.layout = layout_;
    Check(gpu.Device<PFN_vkCreateGraphicsPipelines>("vkCreateGraphicsPipelines")(
        gpu.device, VK_NULL_HANDLE, 1, &pipe, nullptr, &pipeline_), "Create front-buffer composition pipeline");
    const auto destroyPipeline = gpu.Device<PFN_vkDestroyPipeline>("vkDestroyPipeline");
    resources_.Own([device = gpu.device, pipeline = pipeline_, destroyPipeline] { destroyPipeline(device, pipeline, nullptr); });
  }

  void Draw(VkCommandBuffer command, VkImageView source, VkExtent2D sourceExtent,
            VkImageView output, VkExtent2D extent) {
    const std::array images{
        VkDescriptorImageInfo{VK_NULL_HANDLE, source, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        VkDescriptorImageInfo{sampler_, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED}};
    const std::array writes{
        VkWriteDescriptorSet{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set_, 0, 0, 1,
            VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &images[0]},
        VkWriteDescriptorSet{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set_, 1, 0, 1,
            VK_DESCRIPTOR_TYPE_SAMPLER, &images[1]}};
    gpu_.Device<PFN_vkUpdateDescriptorSets>("vkUpdateDescriptorSets")(
        gpu_.device, uint32_t(writes.size()), writes.data(), 0, nullptr);
    VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, nullptr, output,
        VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_RESOLVE_MODE_NONE, VK_NULL_HANDLE,
        VK_IMAGE_LAYOUT_UNDEFINED, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE};
    color.clearValue.color.float32[3] = 1;
    VkRenderingInfo target{VK_STRUCTURE_TYPE_RENDERING_INFO, nullptr, 0, {{0, 0}, extent}, 1};
    target.colorAttachmentCount = 1;
    target.pColorAttachments = &color;
    auto inner = extent;
    if (uint64_t(extent.width) * sourceExtent.height > uint64_t(extent.height) * sourceExtent.width)
      inner.width = uint32_t(uint64_t(extent.height) * sourceExtent.width / sourceExtent.height);
    else
      inner.height = uint32_t(uint64_t(extent.width) * sourceExtent.height / sourceExtent.width);
    inner.width = std::max(1u, inner.width);
    inner.height = std::max(1u, inner.height);
    const VkOffset2D offset{int32_t((extent.width - inner.width) / 2), int32_t((extent.height - inner.height) / 2)};
    const VkViewport viewport{float(offset.x), float(offset.y), float(inner.width), float(inner.height), 0, 1};
    const VkRect2D scissor{offset, inner};
    constexpr std::array vertexPush{-1.0f, -1.0f, 2.0f, 2.0f};
    const std::array pixelPush{uint32_t(offset.x), uint32_t(offset.y),
        std::bit_cast<uint32_t>(1.0f / inner.width), std::bit_cast<uint32_t>(1.0f / inner.height)};
    gpu_.Device<PFN_vkCmdBeginRendering>("vkCmdBeginRendering")(command, &target);
    gpu_.Device<PFN_vkCmdBindPipeline>("vkCmdBindPipeline")(command, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_);
    gpu_.Device<PFN_vkCmdBindDescriptorSets>("vkCmdBindDescriptorSets")(
        command, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 0, 1, &set_, 0, nullptr);
    gpu_.Device<PFN_vkCmdSetViewport>("vkCmdSetViewport")(command, 0, 1, &viewport);
    gpu_.Device<PFN_vkCmdSetScissor>("vkCmdSetScissor")(command, 0, 1, &scissor);
    const auto push = gpu_.Device<PFN_vkCmdPushConstants>("vkCmdPushConstants");
    push(command, layout_, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(vertexPush), vertexPush.data());
    push(command, layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 16, sizeof(pixelPush), pixelPush.data());
    gpu_.Device<PFN_vkCmdDraw>("vkCmdDraw")(command, 4, 1, 0, 0);
    gpu_.Device<PFN_vkCmdEndRendering>("vkCmdEndRendering")(command);
  }

 private:
  Vulkan& gpu_;
  Resources resources_;
  VkPipelineLayout layout_ = VK_NULL_HANDLE;
  VkPipeline pipeline_ = VK_NULL_HANDLE;
  VkSampler sampler_ = VK_NULL_HANDLE;
  VkDescriptorSet set_ = VK_NULL_HANDLE;
};

class SwapchainPresenter {
 public:
  explicit SwapchainPresenter(Vulkan& gpu) : gpu_(gpu) {}
  ~SwapchainPresenter() {
    if (swapchain_) {
      (void)gpu_.Device<PFN_vkDeviceWaitIdle>("vkDeviceWaitIdle")(gpu_.device);
      swapchain_.reset();
    }
  }
  bool Present(VkImageView source, VkExtent2D extent);

 private:
  struct Swapchain {
    Resources resources;
    VkSwapchainKHR handle = VK_NULL_HANDLE;
    VkFence acquired = VK_NULL_HANDLE;
    VkExtent2D extent{}, client{};
    std::vector<VkImage> images;
    std::vector<VkImageView> views;
    std::vector<VkSemaphore> ready;
    std::unique_ptr<FrontBufferComposite> composite;
  };

  void Recreate(VkExtent2D client);
  Vulkan& gpu_;
  std::unique_ptr<Swapchain> swapchain_;
  bool dirty_ = false;
};

void SwapchainPresenter::Recreate(VkExtent2D client) {
  if (swapchain_) {
    Check(gpu_.Device<PFN_vkDeviceWaitIdle>("vkDeviceWaitIdle")(gpu_.device), "Retire Vulkan swapchain");
    swapchain_.reset();
  }
  VkSurfaceCapabilitiesKHR capabilities;
  Check(gpu_.Instance<PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR>("vkGetPhysicalDeviceSurfaceCapabilitiesKHR")(
        gpu_.physical, gpu_.surface, &capabilities), "Read Vulkan surface capabilities");
  auto extent = capabilities.currentExtent;
  if (extent.width == UINT32_MAX)
    extent = {std::clamp(client.width, capabilities.minImageExtent.width, capabilities.maxImageExtent.width),
              std::clamp(client.height, capabilities.minImageExtent.height, capabilities.maxImageExtent.height)};
  if (!extent.width || !extent.height) return;
  Require(capabilities.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
      "The Vulkan surface cannot be used as a color attachment.");
  const auto surfaceFormats = gpu_.Instance<PFN_vkGetPhysicalDeviceSurfaceFormatsKHR>("vkGetPhysicalDeviceSurfaceFormatsKHR");
  uint32_t count = 0;
  Check(surfaceFormats(gpu_.physical, gpu_.surface, &count, nullptr), "Enumerate Vulkan surface formats");
  std::vector<VkSurfaceFormatKHR> formats(count);
  Check(surfaceFormats(gpu_.physical, gpu_.surface, &count, formats.data()), "Read Vulkan surface formats");
  const auto format = std::ranges::find_if(formats, [](const VkSurfaceFormatKHR& entry) {
    return entry.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR &&
        (entry.format == VK_FORMAT_B8G8R8A8_UNORM || entry.format == VK_FORMAT_R8G8B8A8_UNORM ||
         entry.format == VK_FORMAT_UNDEFINED);
  });
  Require(format != formats.end(), "The Vulkan surface has no 8-bit SDR format for WrathFall.");
  const auto pixelFormat = format->format == VK_FORMAT_UNDEFINED ? VK_FORMAT_B8G8R8A8_UNORM : format->format;
  const auto alpha = capabilities.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR ?
      VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR :
      VkCompositeAlphaFlagBitsKHR(std::bit_floor(uint32_t(capabilities.supportedCompositeAlpha)));
  uint32_t images = capabilities.minImageCount + 1;
  if (capabilities.maxImageCount) images = std::min(images, capabilities.maxImageCount);
  const VkSwapchainCreateInfoKHR info{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, nullptr, 0,
      gpu_.surface, images, pixelFormat, format->colorSpace, extent, 1, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
      VK_SHARING_MODE_EXCLUSIVE, 0, nullptr, capabilities.currentTransform, alpha, VK_PRESENT_MODE_FIFO_KHR, VK_TRUE};
  auto next = std::make_unique<Swapchain>();
  Check(gpu_.Device<PFN_vkCreateSwapchainKHR>("vkCreateSwapchainKHR")(gpu_.device, &info, nullptr, &next->handle),
      "Create the Vulkan swapchain");
  const auto destroy = gpu_.Device<PFN_vkDestroySwapchainKHR>("vkDestroySwapchainKHR");
  next->resources.Own([device = gpu_.device, chain = next->handle, destroy] { destroy(device, chain, nullptr); });
  next->extent = extent;
  next->client = client;
  const auto getImages = gpu_.Device<PFN_vkGetSwapchainImagesKHR>("vkGetSwapchainImagesKHR");
  Check(getImages(gpu_.device, next->handle, &count, nullptr), "Enumerate Vulkan swapchain images");
  next->images.resize(count);
  Check(getImages(gpu_.device, next->handle, &count, next->images.data()), "Read Vulkan swapchain images");
  const auto createView = gpu_.Device<PFN_vkCreateImageView>("vkCreateImageView");
  const auto destroyView = gpu_.Device<PFN_vkDestroyImageView>("vkDestroyImageView");
  const auto createSemaphore = gpu_.Device<PFN_vkCreateSemaphore>("vkCreateSemaphore");
  const auto destroySemaphore = gpu_.Device<PFN_vkDestroySemaphore>("vkDestroySemaphore");
  constexpr VkSemaphoreCreateInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
  for (auto image : next->images) {
    const VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0, image,
        VK_IMAGE_VIEW_TYPE_2D, pixelFormat, {}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkImageView view;
    Check(createView(gpu_.device, &viewInfo, nullptr, &view), "Create a swapchain image view");
    next->resources.Own([device = gpu_.device, view, destroyView] { destroyView(device, view, nullptr); });
    next->views.push_back(view);
    VkSemaphore ready;
    Check(createSemaphore(gpu_.device, &semaphore, nullptr, &ready), "Create a swapchain image semaphore");
    next->resources.Own([device = gpu_.device, ready, destroySemaphore] { destroySemaphore(device, ready, nullptr); });
    next->ready.push_back(ready);
  }
  constexpr VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  Check(gpu_.Device<PFN_vkCreateFence>("vkCreateFence")(gpu_.device, &fenceInfo, nullptr, &next->acquired),
      "Create the swapchain acquisition fence");
  const auto destroyFence = gpu_.Device<PFN_vkDestroyFence>("vkDestroyFence");
  next->resources.Own([device = gpu_.device, fence = next->acquired, destroyFence] { destroyFence(device, fence, nullptr); });
  next->composite = std::make_unique<FrontBufferComposite>(gpu_, pixelFormat);
  swapchain_ = std::move(next);
  dirty_ = false;
  std::cout << "Vulkan swapchain ready at " << extent.width << 'x' << extent.height << ".\n";
}

bool SwapchainPresenter::Present(VkImageView source, VkExtent2D extent) {
  RECT rect{};
  if (!gpu_.window.Pump() || IsIconic(gpu_.window.handle) || !GetClientRect(gpu_.window.handle, &rect) ||
      rect.right <= 0 || rect.bottom <= 0) return false;
  const VkExtent2D client{uint32_t(rect.right), uint32_t(rect.bottom)};
  if (dirty_ || !swapchain_ || swapchain_->client.width != client.width || swapchain_->client.height != client.height)
    Recreate(client);
  if (!swapchain_) return false;
  auto& chain = *swapchain_;
  uint32_t index;
  constexpr uint64_t acquireTimeout = 2'000'000'000;
  const auto acquired = gpu_.Device<PFN_vkAcquireNextImageKHR>("vkAcquireNextImageKHR")(
      gpu_.device, chain.handle, acquireTimeout, VK_NULL_HANDLE, chain.acquired, &index);
  if (acquired == VK_ERROR_OUT_OF_DATE_KHR) {
    dirty_ = true;
    return false;
  }
  if (acquired == VK_TIMEOUT || acquired == VK_NOT_READY) return false;
  if (acquired != VK_SUBOPTIMAL_KHR) Check(acquired, "Acquire a Vulkan swapchain image");
  Check(gpu_.Device<PFN_vkWaitForFences>("vkWaitForFences")(gpu_.device, 1, &chain.acquired, VK_TRUE, UINT64_MAX),
      "Wait for the Vulkan swapchain image");
  Check(gpu_.Device<PFN_vkResetFences>("vkResetFences")(gpu_.device, 1, &chain.acquired), "Reset the Vulkan acquire fence");
  gpu_.Run([&](VkCommandBuffer command) {
    constexpr auto color = VK_IMAGE_ASPECT_COLOR_BIT;
    constexpr auto output = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    gpu_.ImageBarrier(command, chain.images[index], color, VK_IMAGE_LAYOUT_UNDEFINED, output,
        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0,
        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
    chain.composite->Draw(command, source, extent, chain.views[index], chain.extent);
    gpu_.ImageBarrier(command, chain.images[index], color, output, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 0);
  }, chain.ready[index]);
  const VkPresentInfoKHR present{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, nullptr, 1, &chain.ready[index],
      1, &chain.handle, &index};
  const auto result = gpu_.Device<PFN_vkQueuePresentKHR>("vkQueuePresentKHR")(gpu_.queue, &present);
  dirty_ = result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_SUBOPTIMAL_KHR || acquired == VK_SUBOPTIMAL_KHR;
  if (result == VK_ERROR_OUT_OF_DATE_KHR) return false;
  if (result != VK_SUBOPTIMAL_KHR) Check(result, "Present the Vulkan front buffer");
  return true;
}

}  // namespace

struct VulkanFirstFrame::Impl {
  struct VideoResources {
    Resources owned;
    Buffer vertices{}, pixel_constants{}, result{};
    std::array<Image, 3> textures{};
    std::array<Buffer, 3> staging{};
    Image output{};
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    std::vector<VkDescriptorSet> sets;
  };

  Vulkan gpu;
  std::unique_ptr<SwapchainPresenter> presenter;
  std::vector<uint32_t> edram = std::vector<uint32_t>(kWordsPerTile * kEdramTiles);
  std::vector<uint32_t> shader_words, clear_pixel_words, vertex_spirv, frame;
  std::filesystem::path shader_directory;
  std::array<std::vector<uint32_t>, 2> video_words, video_spirv;
  std::unique_ptr<VideoResources> video;
  StartupResolve resolved{};
  bool depth_drawn = false, color_resolved = false;
  bool validated_video_color = false;
  uint32_t presented_frames = 0;

  VideoResources& GetVideoResources(const VideoDraw& draw);
  void StoreVideoResult(const VideoDraw& draw, const Buffer& result);
  void Compute(VkCommandBuffer command, Resources& resources, std::span<const uint32_t> code,
      std::span<const uint32_t> constants, const std::array<Buffer, 2>& buffers,
      uint32_t groupsX, uint32_t groupsY);
  void ResolveColor(const StartupResolve& state, std::span<const uint32_t> source, std::span<uint8_t> tiled);
  std::vector<uint32_t> ReadImage(std::span<const uint8_t> tiled, uint32_t width, uint32_t height,
                                  uint32_t pitch, uint32_t endian, uint32_t swizzle, bool display = false);
};

VulkanFirstFrame::VulkanFirstFrame(const std::filesystem::path& shaders, bool live) : impl_(std::make_unique<Impl>()) {
  impl_->shader_directory = shaders;
  impl_->shader_words = ReadGuestShader(shaders / "startup.vs");
  impl_->vertex_spirv = ReadBinary<uint32_t>(shaders / "startup-vs.spv");
  impl_->gpu.Init(live ? Display::Visible : Display::None);
  if (live) impl_->presenter = std::make_unique<SwapchainPresenter>(impl_->gpu);
  std::cout << (live ? "Windowed Vulkan adapter: " : "Offline Vulkan adapter: ")
            << impl_->gpu.properties.deviceName << '\n';
}

VulkanFirstFrame::~VulkanFirstFrame() = default;

bool VulkanFirstFrame::PumpWindow() { return impl_->gpu.window.Pump(); }

bool VulkanFirstFrame::ClearZeroColorRectangles(uint32_t pitch, uint32_t baseTile, uint32_t msaaMode, bool wideColor,
                                               std::span<const uint8_t> vertices,
                                               std::span<const uint32_t> vertexProgram,
                                               std::span<const uint32_t> pixelProgram) {
  auto& state = *impl_;
  if (!pitch || pitch > 2048 || baseTile >= kEdramTiles || msaaMode > 2 ||
      !std::ranges::equal(vertexProgram, state.shader_words))
    return false;
  if (state.clear_pixel_words.empty())
    state.clear_pixel_words = ReadGuestShader(state.shader_directory / "startup.ps");
  if (!std::ranges::equal(pixelProgram, state.clear_pixel_words)) return false;

  // The clear shaders pass through XYZ and vertex color. Each rectangle is
  // specified by its upper-left, upper-right, and lower-right guest vertices.
  constexpr size_t kStride = 7, kRectangleBytes = 3 * kStride * sizeof(uint32_t);
  if (vertices.empty() || vertices.size() % kRectangleBytes) return false;
  struct Rectangle { uint32_t left, top, right, bottom; };
  std::vector<Rectangle> rectangles;
  for (size_t start = 0; start < vertices.size(); start += kRectangleBytes) {
    const auto data = vertices.subspan(start, kRectangleBytes);
    const auto coord = [&](size_t vertex, size_t component) {
      return double(std::bit_cast<float>(ReadBigWord(data, vertex * kStride + component))) + 0.5;
    };
    const auto left = coord(0, 0), top = coord(0, 1), right = coord(2, 0), bottom = coord(2, 1);
    if (!(left >= 0 && top >= 0 && left < right && top < bottom && right <= pitch && bottom <= 2048) ||
        std::trunc(left) != left || std::trunc(top) != top || std::trunc(right) != right ||
        std::trunc(bottom) != bottom || coord(1, 0) != right || coord(1, 1) != top)
      return false;
    for (size_t vertex = 0; vertex < 3; ++vertex) {
      if (!std::isfinite(coord(vertex, 2))) return false;
      for (size_t component = 3; component < kStride; ++component) {
        if (ReadBigWord(data, vertex * kStride + component) != 0) return false;
      }
    }
    rectangles.push_back({uint32_t(left), uint32_t(top), uint32_t(right), uint32_t(bottom)});
  }

  // EDRAM resides on the host between Vulkan passes. Each 64-bit sample takes
  // two adjacent words, halving the tile width measured in samples.
  const uint32_t samplesX = msaaMode == 2 ? 2 : 1, samplesY = msaaMode ? 2 : 1;
  const uint32_t wordsPerSample = wideColor ? 2 : 1;
  const auto tilePitch = wordsPerSample * CeilDiv(pitch * samplesX, kTileWidth);
  for (const auto& rect : rectangles) {
    for (uint32_t y = rect.top * samplesY; y < rect.bottom * samplesY; ++y) {
      for (uint32_t x = rect.left * samplesX; x < rect.right * samplesX; ++x) {
        const auto offset = EdramOffset(baseTile, tilePitch, x * wordsPerSample, y, false);
        std::fill_n(state.edram.begin() + offset, wordsPerSample, 0);
      }
    }
  }
  std::cout << std::format("Cleared {} guest {}-bit color rectangles in Xenos EDRAM.\n",
      rectangles.size(), wordsPerSample * 32);
  return true;
}

void VulkanFirstFrame::VerifyColorClear(const std::filesystem::path& shaders) {
  VulkanFirstFrame renderer(shaders);
  auto& state = *renderer.impl_;
  const auto pixelProgram = ReadGuestShader(shaders / "startup.ps");
  constexpr uint32_t kBase = 2046, kPitch = 81, kSentinel = 0xDEADBEEF;
  constexpr std::array positions{
      38.5f, 14.5f, 40.5f, 14.5f, 40.5f, 15.5f,
      -0.5f, 15.5f, 1.5f, 15.5f, 1.5f, 16.5f};
  std::array<uint8_t, 6 * 7 * sizeof(uint32_t)> vertices{};
  for (size_t vertex = 0; vertex < 6; ++vertex) {
    for (size_t axis = 0; axis < 2; ++axis) {
      const auto value = std::bit_cast<uint32_t>(positions[vertex * 2 + axis]);
      const auto offset = (vertex * 7 + axis) * sizeof(uint32_t);
      for (size_t byte = 0; byte < 4; ++byte)
        vertices[offset + byte] = static_cast<uint8_t>(value >> ((3 - byte) * 8));
    }
  }

  std::ranges::fill(state.edram, kSentinel);
  vertices.back() = 1;  // A nonzero component in the final vertex invalidates the batch.
  Require(!renderer.ClearZeroColorRectangles(kPitch, kBase, 0, true, vertices, state.shader_words, pixelProgram) &&
      std::ranges::all_of(state.edram, [](uint32_t word) { return word == kSentinel; }),
      "Invalid rectangle batches must leave EDRAM intact.");
  vertices.back() = 0;
  Require(renderer.ClearZeroColorRectangles(kPitch, kBase, 0, true, vertices, state.shader_words, pixelProgram),
      "The fixed-point rectangle test was rejected.");

  // The first rectangle crosses two adjacent tiles, and the second wraps from
  // the top of EDRAM to tile 2 on the next tile row.
  std::vector<uint32_t> expected(state.edram.size(), kSentinel);
  std::fill_n(expected.begin() + 2046 * kWordsPerTile + 1278, 2, 0);
  std::fill_n(expected.begin() + 2047 * kWordsPerTile + 1200, 2, 0);
  std::fill_n(expected.begin() + 2 * kWordsPerTile, 4, 0);
  Require(state.edram == expected, "Fixed-point rectangle clear wrote unexpected EDRAM words.");
  std::ranges::fill(state.edram, kSentinel);
  std::ranges::fill(expected, kSentinel);
  Require(renderer.ClearZeroColorRectangles(kPitch, kBase, 2, true, vertices, state.shader_words, pixelProgram),
      "The multisampled fixed-point rectangle test was rejected.");
  for (uint32_t row = 0; row < 2; ++row) {
    std::fill_n(expected.begin() + 5 * kWordsPerTile + (14 + row) * 80 + 76, 4, 0);
    std::fill_n(expected.begin() + 6 * kWordsPerTile + (14 + row) * 80, 4, 0);
    std::fill_n(expected.begin() + 10 * kWordsPerTile + row * 80, 8, 0);
  }
  Require(state.edram == expected, "Multisampled rectangle clear wrote unexpected EDRAM words.");
  std::ranges::fill(state.edram, kSentinel);
  std::ranges::fill(expected, kSentinel);
  Require(renderer.ClearZeroColorRectangles(kPitch, kBase, 0, false, vertices, state.shader_words, pixelProgram),
      "The RGBA8 rectangle test was rejected.");
  std::fill_n(expected.begin() + 2046 * kWordsPerTile + 1239, 2, 0);
  std::fill_n(expected.begin(), 2, 0);
  Require(state.edram == expected, "RGBA8 rectangle clear wrote unexpected EDRAM words.");
  std::cout << "Verified 32- and 64-bit color clear boundaries and EDRAM wrap.\n";
}

void VulkanFirstFrame::DrawDepth(const StartupDepthDraw& draw) {
  auto& state = *impl_;
  Require(draw.width && draw.height && draw.width <= draw.pitch && draw.pitch <= 2048 && draw.height <= 2048 &&
      draw.base_tile < kEdramTiles && draw.vertices.size() == 21 * sizeof(uint32_t),
      "Unsupported Vulkan startup depth rectangle.");
  Require(std::ranges::equal(draw.vertex_program, state.shader_words),
      "The private SPIR-V must be generated from this TU1 draw's vertex program.");

  constexpr size_t stride = 7;
  const auto x0 = std::bit_cast<uint32_t>(-0.5f);
  const auto x1 = std::bit_cast<uint32_t>(float(draw.width) - 0.5f);
  const auto y1 = std::bit_cast<uint32_t>(float(draw.height) - 0.5f);
  const auto z = ReadBigWord(draw.vertices, 2);
  const auto depthValue = std::bit_cast<float>(z);
  Require(std::isfinite(depthValue) &&
      ReadBigWord(draw.vertices, 0) == x0 && ReadBigWord(draw.vertices, 1) == x0 &&
      ReadBigWord(draw.vertices, stride) == x1 && ReadBigWord(draw.vertices, stride + 1) == x0 &&
      ReadBigWord(draw.vertices, stride * 2) == x1 && ReadBigWord(draw.vertices, stride * 2 + 1) == y1 &&
      ReadBigWord(draw.vertices, stride + 2) == z && ReadBigWord(draw.vertices, stride * 2 + 2) == z,
      "The depth-only replay requires a full, constant-depth, pixel-aligned guest rectangle.");
  const auto expectedDepth = static_cast<uint32_t>(
      std::lround(std::clamp(double(depthValue), 0.0, 1.0) * 0xFFFFFF));

  auto& gpu = state.gpu;
  Resources resources;
  std::array<uint32_t, stride * 4> vertices{};
  std::memcpy(vertices.data(), draw.vertices.data(), draw.vertices.size());
  std::copy_n(vertices.begin() + stride * 2, stride, vertices.begin() + stride * 3);
  vertices[stride * 2] = vertices[0];
  const auto shared = gpu.CreateBuffer(resources, sizeof(vertices), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
  std::memcpy(shared.mapped, vertices.data(), shared.size);
  // Xenia's translated vertex shader reads the viewport transform and vfetch
  // constants from these uniform slots. The guest buffer is rebased to zero.
  std::array<uint32_t, 256> system{};
  system[4] = std::bit_cast<uint32_t>(2.0f / draw.width);
  system[5] = std::bit_cast<uint32_t>(2.0f / draw.height);
  system[6] = std::bit_cast<uint32_t>(1.0f);
  system[8] = std::bit_cast<uint32_t>(1.0f / draw.width - 1.0f);
  system[9] = std::bit_cast<uint32_t>(1.0f / draw.height - 1.0f);
  std::array<uint32_t, 192> fetch{};
  fetch[0] = 3;
  fetch[1] = uint32_t(vertices.size() << 2) | 2;
  const auto systemBuffer = gpu.CreateBuffer(resources, sizeof(system), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
  const auto fetchBuffer = gpu.CreateBuffer(resources, sizeof(fetch), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
  std::memcpy(systemBuffer.mapped, system.data(), systemBuffer.size);
  std::memcpy(fetchBuffer.mapped, fetch.data(), fetchBuffer.size);

  constexpr std::array memoryBindings{
      VkDescriptorSetLayoutBinding{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr}};
  constexpr std::array constantBindings{
      VkDescriptorSetLayoutBinding{0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr},
      VkDescriptorSetLayoutBinding{4, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr}};
  const std::array layouts{gpu.SetLayout(resources, memoryBindings), gpu.SetLayout(resources, constantBindings)};
  const auto layout = gpu.PipelineLayout(resources, layouts);
  constexpr std::array types{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER};
  constexpr std::array setIndices{0u, 1u, 1u}, bindings{0u, 0u, 4u};
  const std::array buffers{shared, systemBuffer, fetchBuffer};
  const auto sets = gpu.BindBuffers(resources, layouts, types, setIndices, bindings, buffers);

  const VkPipelineShaderStageCreateInfo shader{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
      VK_SHADER_STAGE_VERTEX_BIT, gpu.Module(resources, state.vertex_spirv), "main"};
  const VkPipelineVertexInputStateCreateInfo vertexInput{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
  const VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
      nullptr, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, VK_FALSE};
  const VkViewport viewport{0, 0, float(draw.width), float(draw.height), 0, 1};
  const VkRect2D area{{0, 0}, {draw.width, draw.height}};
  const VkPipelineViewportStateCreateInfo view{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
      nullptr, 0, 1, &viewport, 1, &area};
  VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
  raster.depthClampEnable = VK_TRUE;
  raster.polygonMode = VK_POLYGON_MODE_FILL;
  raster.lineWidth = 1;
  VkPipelineMultisampleStateCreateInfo samples{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
  samples.rasterizationSamples = VK_SAMPLE_COUNT_4_BIT;
  VkPipelineDepthStencilStateCreateInfo depthState{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
  depthState.depthTestEnable = VK_TRUE;
  depthState.depthWriteEnable = VK_TRUE;
  depthState.depthCompareOp = VK_COMPARE_OP_ALWAYS;
  depthState.stencilTestEnable = VK_TRUE;
  depthState.front = {VK_STENCIL_OP_KEEP, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_KEEP,
      VK_COMPARE_OP_ALWAYS, 0, 0xFF, draw.stencil_reference};
  depthState.back = depthState.front;
  VkPipelineRenderingCreateInfo targets{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
  targets.depthAttachmentFormat = kDepthFormat;
  targets.stencilAttachmentFormat = kDepthFormat;
  VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &targets};
  info.stageCount = 1;
  info.pStages = &shader;
  info.pVertexInputState = &vertexInput;
  info.pInputAssemblyState = &assembly;
  info.pViewportState = &view;
  info.pRasterizationState = &raster;
  info.pMultisampleState = &samples;
  info.pDepthStencilState = &depthState;
  info.layout = layout;
  const auto createPipeline = gpu.Device<PFN_vkCreateGraphicsPipelines>("vkCreateGraphicsPipelines");
  const auto destroyPipeline = gpu.Device<PFN_vkDestroyPipeline>("vkDestroyPipeline");
  VkPipeline pipeline = VK_NULL_HANDLE;
  Check(createPipeline(gpu.device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline), "Create startup depth pipeline");
  resources.Own([&gpu, pipeline, destroyPipeline] { destroyPipeline(gpu.device, pipeline, nullptr); });
  const auto image = gpu.CreateImage(resources, draw.width, draw.height, kDepthFormat, VK_SAMPLE_COUNT_4_BIT,
      kDepthAspects, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
  const auto readImage = gpu.CreateImage(resources, draw.width, draw.height, kDepthFormat, VK_SAMPLE_COUNT_1_BIT,
      kDepthAspects, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
  const auto pixels = draw.width * draw.height;
  const auto depth = gpu.CreateBuffer(resources, pixels * sizeof(uint32_t), VK_BUFFER_USAGE_TRANSFER_DST_BIT);
  const auto stencil = gpu.CreateBuffer(resources, pixels, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
  gpu.Run([&](VkCommandBuffer command) {
    const auto beginRendering = gpu.Device<PFN_vkCmdBeginRendering>("vkCmdBeginRendering");
    const auto endRendering = gpu.Device<PFN_vkCmdEndRendering>("vkCmdEndRendering");
    const auto bindPipeline = gpu.Device<PFN_vkCmdBindPipeline>("vkCmdBindPipeline");
    const auto bindSets = gpu.Device<PFN_vkCmdBindDescriptorSets>("vkCmdBindDescriptorSets");
    const auto issueDraw = gpu.Device<PFN_vkCmdDraw>("vkCmdDraw");
    const auto copy = gpu.Device<PFN_vkCmdCopyImageToBuffer>("vkCmdCopyImageToBuffer");
    constexpr auto layoutDepth = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    for (const auto target : {image, readImage})
      gpu.ImageBarrier(command, target.handle, kDepthAspects, VK_IMAGE_LAYOUT_UNDEFINED, layoutDepth,
          VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, kDepthStages, 0, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
    VkRenderingAttachmentInfo attachment{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, nullptr,
        image.view, layoutDepth, VK_RESOLVE_MODE_SAMPLE_ZERO_BIT, readImage.view, layoutDepth,
        VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE};
    attachment.clearValue.depthStencil = {1.0f, draw.stencil_reference ^ 0xFF};
    VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO, nullptr, 0, area, 1};
    rendering.pDepthAttachment = &attachment;
    rendering.pStencilAttachment = &attachment;
    beginRendering(command, &rendering);
    bindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    bindSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, uint32_t(sets.size()), sets.data(), 0, nullptr);
    issueDraw(command, 4, 1, 0, 0);
    endRendering(command);
    gpu.ImageBarrier(command, readImage.handle, kDepthAspects, layoutDepth, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        kDepthStages, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    VkBufferImageCopy region{0, 0, 0, {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1}, {}, {draw.width, draw.height, 1}};
    copy(command, readImage.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, depth.handle, 1, &region);
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
    copy(command, readImage.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, stencil.handle, 1, &region);
    gpu.HostReadBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
  });

  const auto tilePitch = CeilDiv(draw.pitch * 2, kTileWidth);
  const auto* depthValues = reinterpret_cast<const uint32_t*>(depth.mapped);
  // All four sample positions are inside each pixel of this validated rectangle.
  // Depth and stencil use ALWAYS and constant writes, so every sample equals sample zero.
  for (uint32_t y = 0; y < draw.height; ++y) {
    for (uint32_t x = 0; x < draw.width; ++x) {
      const auto index = y * draw.width + x;
      const auto z24 = depthValues[index] & 0xFFFFFF;
      Require(z24 == expectedDepth && stencil.mapped[index] == draw.stencil_reference,
          "Startup depth/stencil readback differs from the guest's constant write.");
      const auto value = (z24 << 8) | stencil.mapped[index];
      for (uint32_t sample = 0; sample < 4; ++sample) {
        const auto offset = EdramOffset(draw.base_tile, tilePitch, x * 2 + (sample >> 1), y * 2 + (sample & 1), true);
        state.edram[offset] = value;
      }
    }
  }
  state.depth_drawn = true;
  std::cout << "Vulkan rendered D24S8 and stored " << pixels * 4 << " startup samples to Xenos EDRAM.\n";
}

void VulkanFirstFrame::DrawVideo(const VideoDraw& draw) {
  auto& state = *impl_;
  constexpr std::array sourceNames{"video.vs", "video.ps"};
  constexpr std::array compiledNames{"video-vs.spv", "video-ps.spv"};
  const std::array programs{draw.vertex_program, draw.pixel_program};
  for (size_t stage = 0; stage < programs.size(); ++stage) {
    if (state.video_spirv[stage].empty()) {
      state.video_words[stage] = ReadGuestShader(state.shader_directory / sourceNames[stage]);
      state.video_spirv[stage] = ReadBinary<uint32_t>(state.shader_directory / compiledNames[stage]);
    }
    Require(std::ranges::equal(programs[stage], state.video_words[stage]),
        "The translated opening video shaders must match the live Xenos programs.");
  }

  // The supplied triangle strip covers the whole render target.
  constexpr std::array<float, 24> quad{-1,1,0,1,0,0, 1,1,0,1,1,0, -1,-1,0,1,0,1, 1,-1,0,1,1,1};
  Require(draw.vertices.size() == sizeof(quad), "Unexpected opening video vertex stride.");
  for (size_t i = 0; i < quad.size(); ++i)
    Require(std::bit_cast<float>(ReadBigWord(draw.vertices, i)) == quad[i], "Unexpected opening video quad.");

  auto& video = state.GetVideoResources(draw);
  std::memcpy(video.vertices.mapped, draw.vertices.data(), draw.vertices.size());
  std::memcpy(video.pixel_constants.mapped, draw.pixel_constants.data(), sizeof(draw.pixel_constants));
  for (size_t i = 0; i < draw.planes.size(); ++i) {
    const auto& plane = draw.planes[i];
    std::memcpy(video.staging[i].mapped, plane.bytes.data(), plane.bytes.size());
  }
  auto& gpu = state.gpu;
  constexpr auto colorAspect = VK_IMAGE_ASPECT_COLOR_BIT;
  constexpr auto sampledLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  const VkRect2D area{{0, 0}, {draw.width, draw.height}};
  gpu.Run([&](VkCommandBuffer command) {
    const auto copyTexture = gpu.Device<PFN_vkCmdCopyBufferToImage>("vkCmdCopyBufferToImage");
    for (size_t i = 0; i < video.textures.size(); ++i) {
      constexpr auto uploadLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
      const auto& plane = draw.planes[i];
      const auto& texture = video.textures[i];
      gpu.ImageBarrier(command, texture.handle, colorAspect, VK_IMAGE_LAYOUT_UNDEFINED, uploadLayout,
          VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
      const VkBufferImageCopy region{0, plane.pitch, 0, {colorAspect, 0, 0, 1}, {}, {plane.width, plane.height, 1}};
      copyTexture(command, video.staging[i].handle, texture.handle, uploadLayout, 1, &region);
      gpu.ImageBarrier(command, texture.handle, colorAspect, uploadLayout, sampledLayout,
          VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
          VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    }
    constexpr auto targetLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    gpu.ImageBarrier(command, video.output.handle, colorAspect, VK_IMAGE_LAYOUT_UNDEFINED, targetLayout,
        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
    const VkRenderingAttachmentInfo colorTarget{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, nullptr,
        video.output.view, targetLayout, VK_RESOLVE_MODE_NONE, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED,
        VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO, nullptr, 0, area, 1};
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachments = &colorTarget;
    gpu.Device<PFN_vkCmdBeginRendering>("vkCmdBeginRendering")(command, &rendering);
    gpu.Device<PFN_vkCmdBindPipeline>("vkCmdBindPipeline")(command, VK_PIPELINE_BIND_POINT_GRAPHICS, video.pipeline);
    gpu.Device<PFN_vkCmdBindDescriptorSets>("vkCmdBindDescriptorSets")(command, VK_PIPELINE_BIND_POINT_GRAPHICS,
        video.layout, 0, uint32_t(video.sets.size()), video.sets.data(), 0, nullptr);
    gpu.Device<PFN_vkCmdDraw>("vkCmdDraw")(command, 4, 1, 0, 0);
    gpu.Device<PFN_vkCmdEndRendering>("vkCmdEndRendering")(command);
    constexpr auto downloadLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    gpu.ImageBarrier(command, video.output.handle, colorAspect, targetLayout, downloadLayout,
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    const VkBufferImageCopy region{0, 0, 0, {colorAspect, 0, 0, 1}, {}, {draw.width, draw.height, 1}};
    gpu.Device<PFN_vkCmdCopyImageToBuffer>("vkCmdCopyImageToBuffer")(command, video.output.handle,
        downloadLayout, video.result.handle, 1, &region);
    gpu.HostReadBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
  });

  state.StoreVideoResult(draw, video.result);
}

VulkanFirstFrame::Impl::VideoResources& VulkanFirstFrame::Impl::GetVideoResources(const VideoDraw& draw) {
  // TU1 uses fixed plane extents for this draw, but actual TV texture row pitches may change.
  if (video && std::ranges::equal(video->staging, draw.planes,
      [](const Buffer& staging, const VideoDraw::Plane& plane) { return staging.size == plane.bytes.size(); }))
    return *video;
  auto allocation = std::make_unique<VideoResources>();
  auto& resources = allocation->owned;
  const auto upload = [&](std::span<const uint8_t> bytes, VkBufferUsageFlags usage) {
    const auto buffer = gpu.CreateBuffer(resources, bytes.size(), usage);
    std::memcpy(buffer.mapped, bytes.data(), bytes.size());
    return buffer;
  };
  const auto uniforms = [&](std::span<const uint32_t> words) {
    return upload({reinterpret_cast<const uint8_t*>(words.data()), words.size_bytes()}, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
  };
  // System, float, bool/loop, and fetch constants use the pinned Xenia SPIR-V ABI.
  constexpr uint32_t kWNotReciprocal = 1 << 5, kPolygon = 1 << 6, kAlphaAlways = 7 << 11;
  std::array<uint32_t, 256> system{};
  system[0] = kWNotReciprocal | kPolygon | kAlphaAlways;
  system[4] = system[6] = std::bit_cast<uint32_t>(1.0f);
  system[5] = std::bit_cast<uint32_t>(-1.0f);
  std::fill_n(system.begin() + 44, 4, std::bit_cast<uint32_t>(1.0f));
  std::array<uint32_t, 64> boolLoop{};
  std::array<uint32_t, 192> fetch{};
  fetch[190] = 3;  // Xenos logical vertex fetch zero occupies hardware slot 95.
  fetch[191] = uint32_t(draw.vertices.size()) | 2;
  for (size_t i = 0; i < draw.planes.size(); ++i) {
    const auto& plane = draw.planes[i];
    fetch[i * 6] = (plane.pitch / 32) << 22 | 0x4802;
    fetch[i * 6 + 1] = 2;
    fetch[i * 6 + 2] = (plane.height - 1) << 13 | (plane.width - 1);
    fetch[i * 6 + 3] = 0x00281400;
    fetch[i * 6 + 4] = 3;
    fetch[i * 6 + 5] = 0xA00;
  }
  allocation->vertices = gpu.CreateBuffer(resources, draw.vertices.size(), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
  allocation->pixel_constants = gpu.CreateBuffer(resources, sizeof(draw.pixel_constants), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
  const std::array buffers{allocation->vertices, uniforms(system), allocation->pixel_constants,
      uniforms(boolLoop), uniforms(fetch)};

  constexpr auto colorAspect = VK_IMAGE_ASPECT_COLOR_BIT;
  constexpr auto rgbaFormat = VK_FORMAT_R8G8B8A8_UNORM;
  constexpr auto sampledLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  constexpr VkComponentMapping planeMapping{VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R,
      VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_ONE};
  auto& textures = allocation->textures;
  for (size_t i = 0; i < textures.size(); ++i) {
    const auto& plane = draw.planes[i];
    textures[i] = gpu.CreateImage(resources, plane.width, plane.height, VK_FORMAT_R8_UNORM, VK_SAMPLE_COUNT_1_BIT,
        colorAspect, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, planeMapping, VK_IMAGE_VIEW_TYPE_2D_ARRAY);
    allocation->staging[i] = gpu.CreateBuffer(resources, plane.bytes.size(), VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
  }
  VkSamplerCreateInfo samplerInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  samplerInfo.magFilter = samplerInfo.minFilter = VK_FILTER_LINEAR;
  samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
  samplerInfo.addressModeU = samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  VkSampler sampler = VK_NULL_HANDLE;
  Check(gpu.Device<PFN_vkCreateSampler>("vkCreateSampler")(gpu.device, &samplerInfo, nullptr, &sampler),
      "Create opening video sampler");
  const auto destroySampler = gpu.Device<PFN_vkDestroySampler>("vkDestroySampler");
  resources.Own([device = gpu.device, sampler, destroySampler] { destroySampler(device, sampler, nullptr); });

  constexpr auto both = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
  constexpr auto storage = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, uniform = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
  constexpr auto sampled = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, samplerType = VK_DESCRIPTOR_TYPE_SAMPLER;
  constexpr std::array memoryBindings{VkDescriptorSetLayoutBinding{0, storage, 1, both, nullptr}};
  constexpr std::array constantBindings{
      VkDescriptorSetLayoutBinding{0, uniform, 1, both, nullptr},
      VkDescriptorSetLayoutBinding{2, uniform, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
      VkDescriptorSetLayoutBinding{3, uniform, 1, both, nullptr},
      VkDescriptorSetLayoutBinding{4, uniform, 1, both, nullptr}};
  std::array<VkDescriptorSetLayoutBinding, 9> imageBindings{};
  std::array<VkDescriptorImageInfo, 9> images{};
  for (uint32_t i = 0; i < imageBindings.size(); ++i) {
    const bool image = i < 6;
    imageBindings[i] = {i, image ? sampled : samplerType, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    images[i] = image ? VkDescriptorImageInfo{VK_NULL_HANDLE, textures[i / 2].view, sampledLayout}
                      : VkDescriptorImageInfo{sampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
  }
  const std::array layouts{gpu.SetLayout(resources, memoryBindings), gpu.SetLayout(resources, constantBindings),
      gpu.SetLayout(resources, {}), gpu.SetLayout(resources, imageBindings)};
  allocation->layout = gpu.PipelineLayout(resources, layouts);
  constexpr std::array types{storage, uniform, uniform, uniform, uniform,
      sampled, sampled, sampled, sampled, sampled, sampled, samplerType, samplerType, samplerType};
  constexpr std::array setsByBinding{0u,1u,1u,1u,1u, 3u,3u,3u,3u,3u,3u,3u,3u,3u};
  constexpr std::array bindingIndices{0u,0u,2u,3u,4u, 0u,1u,2u,3u,4u,5u,6u,7u,8u};
  allocation->sets = gpu.BindBuffers(resources, layouts, types, setsByBinding, bindingIndices, buffers, images);

  const std::array stages{
      VkPipelineShaderStageCreateInfo{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
          VK_SHADER_STAGE_VERTEX_BIT, gpu.Module(resources, video_spirv[0]), "main"},
      VkPipelineShaderStageCreateInfo{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
          VK_SHADER_STAGE_FRAGMENT_BIT, gpu.Module(resources, video_spirv[1]), "main"}};
  const VkPipelineVertexInputStateCreateInfo vertexInput{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
  const VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
      nullptr, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP};
  const VkViewport viewport{0, 0, float(draw.width), float(draw.height), 0, 1};
  const VkRect2D area{{0, 0}, {draw.width, draw.height}};
  const VkPipelineViewportStateCreateInfo view{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
      nullptr, 0, 1, &viewport, 1, &area};
  VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
  raster.polygonMode = VK_POLYGON_MODE_FILL;
  raster.lineWidth = 1;
  VkPipelineMultisampleStateCreateInfo samples{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
  samples.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
  VkPipelineColorBlendAttachmentState color{};
  color.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                         VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
  VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
  blend.attachmentCount = 1;
  blend.pAttachments = &color;
  const VkPipelineRenderingCreateInfo targets{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, nullptr, 0, 1, &rgbaFormat};
  VkGraphicsPipelineCreateInfo pipelineInfo{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &targets};
  pipelineInfo.stageCount = uint32_t(stages.size());
  pipelineInfo.pStages = stages.data();
  pipelineInfo.pVertexInputState = &vertexInput;
  pipelineInfo.pInputAssemblyState = &assembly;
  pipelineInfo.pViewportState = &view;
  pipelineInfo.pRasterizationState = &raster;
  pipelineInfo.pMultisampleState = &samples;
  pipelineInfo.pColorBlendState = &blend;
  pipelineInfo.layout = allocation->layout;
  VkPipeline pipeline = VK_NULL_HANDLE;
  Check(gpu.Device<PFN_vkCreateGraphicsPipelines>("vkCreateGraphicsPipelines")(
      gpu.device, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &pipeline), "Create opening video pipeline");
  const auto destroyPipeline = gpu.Device<PFN_vkDestroyPipeline>("vkDestroyPipeline");
  resources.Own([device = gpu.device, pipeline, destroyPipeline] { destroyPipeline(device, pipeline, nullptr); });
  allocation->pipeline = pipeline;

  allocation->output = gpu.CreateImage(resources, draw.width, draw.height, rgbaFormat, VK_SAMPLE_COUNT_1_BIT, colorAspect,
      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
  allocation->result = gpu.CreateBuffer(resources,
      draw.width * draw.height * sizeof(uint32_t), VK_BUFFER_USAGE_TRANSFER_DST_BIT);
  video = std::move(allocation);
  return *video;
}

void VulkanFirstFrame::Impl::StoreVideoResult(const VideoDraw& draw, const Buffer& result) {
  const auto* pixels = reinterpret_cast<const uint32_t*>(result.mapped);
  if (!validated_video_color) {
    // Cross-check varied picture content against the guest matrix and sampler.
    // The initial fade can be uniform, so keep checking until content appears.
    constexpr uint32_t grid = 8;
    const auto [low, high] = std::minmax_element(pixels, pixels + draw.width * draw.height);
    const auto sample = [](const VideoDraw::Plane& plane, float u, float v) {
      const auto x = std::clamp(u * plane.width - 0.5f, 0.0f, float(plane.width - 1));
      const auto y = std::clamp(v * plane.height - 0.5f, 0.0f, float(plane.height - 1));
      const auto x0 = uint32_t(x), y0 = uint32_t(y);
      const auto x1 = std::min(x0 + 1, plane.width - 1), y1 = std::min(y0 + 1, plane.height - 1);
      const auto top = std::lerp(float(plane.bytes[y0 * plane.pitch + x0]), float(plane.bytes[y0 * plane.pitch + x1]), x - x0);
      const auto bottom = std::lerp(float(plane.bytes[y1 * plane.pitch + x0]), float(plane.bytes[y1 * plane.pitch + x1]), x - x0);
      return std::lerp(top, bottom, y - y0) / 255.0f;
    };
    const auto verify = [&](uint32_t x, uint32_t y) {
      const auto actual = pixels[y * draw.width + x];
      const auto u = (x + 0.5f) / draw.width, v = (y + 0.5f) / draw.height;
      std::array<float, 3> yuv{};
      for (size_t i = 0; i < yuv.size(); ++i) yuv[i] = sample(draw.planes[i], u, v);
      for (size_t channel = 0; channel < 3; ++channel) {
        const auto constant = [&](size_t i) { return std::bit_cast<float>(draw.pixel_constants[channel * 4 + i]); };
        const auto gain = std::bit_cast<float>(draw.pixel_constants[12]);
        const auto rgb = yuv[0] * constant(0) + yuv[1] * constant(1) + yuv[2] * constant(2) + gain * constant(3);
        const auto expected = std::lround(std::clamp(rgb, 0.0f, 1.0f) * 255);
        const auto component = long((actual >> (channel * 8)) & 255);
        if (std::abs(component - expected) > 2)
          throw std::runtime_error(std::format("Opening video color mismatch at {},{} channel {} "
              "(Vulkan {}, reference {}).", x, y, channel, component, expected));
      }
    };
    for (uint32_t row = 0; row < grid; ++row) {
      for (uint32_t col = 0; col < grid; ++col)
        verify((2 * col + 1) * draw.width / (2 * grid), (2 * row + 1) * draw.height / (2 * grid));
    }
    if (*low != *high) {
      for (const auto* edge : {low, high}) {
        const auto offset = uint32_t(edge - pixels);
        verify(offset % draw.width, offset / draw.width);
      }
      validated_video_color = true;
      std::cout << "Verified opening video color against the guest texture samples and conversion matrix.\n";
    }
  }
  const auto pitch = CeilDiv(draw.width, kTileWidth);
  for (uint32_t y = 0; y < draw.height; ++y) {
    for (uint32_t x = 0; x < draw.width; ++x) {
      const auto rgba = pixels[y * draw.width + x];
      Require((rgba >> 24) == 0xFF, "Opening video draw did not cover the color target.");
      edram[EdramOffset(draw.base_tile, pitch, x, y, false)] = rgba;
    }
  }
  std::cout << "Vulkan rendered the opening video at " << draw.width << 'x' << draw.height << " into Xenos EDRAM.\n";
}

void VulkanFirstFrame::Impl::Compute(VkCommandBuffer command, Resources& resources, std::span<const uint32_t> code,
    std::span<const uint32_t> constants, const std::array<Buffer, 2>& buffers,
    uint32_t groupsX, uint32_t groupsY) {
  constexpr std::array bindings{
      VkDescriptorSetLayoutBinding{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
  const auto setLayout = gpu.SetLayout(resources, bindings);
  const std::array layouts{setLayout, setLayout};
  const auto layout = gpu.PipelineLayout(resources, layouts, uint32_t(constants.size_bytes()));
  constexpr std::array types{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER};
  constexpr std::array setIndices{0u, 1u}, slots{0u, 0u};
  const auto sets = gpu.BindBuffers(resources, layouts, types, setIndices, slots, buffers);
  const VkPipelineShaderStageCreateInfo shader{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
      VK_SHADER_STAGE_COMPUTE_BIT, gpu.Module(resources, code), "main"};
  const VkComputePipelineCreateInfo info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, nullptr, 0, shader, layout};
  const auto create = gpu.Device<PFN_vkCreateComputePipelines>("vkCreateComputePipelines");
  const auto destroy = gpu.Device<PFN_vkDestroyPipeline>("vkDestroyPipeline");
  VkPipeline pipeline = VK_NULL_HANDLE;
  Check(create(gpu.device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline), "vkCreateComputePipelines");
  resources.Own([this, pipeline, destroy] { destroy(gpu.device, pipeline, nullptr); });
  gpu.Device<PFN_vkCmdBindPipeline>("vkCmdBindPipeline")(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
  gpu.Device<PFN_vkCmdBindDescriptorSets>("vkCmdBindDescriptorSets")(command, VK_PIPELINE_BIND_POINT_COMPUTE,
      layout, 0, uint32_t(sets.size()), sets.data(), 0, nullptr);
  gpu.Device<PFN_vkCmdPushConstants>("vkCmdPushConstants")(command, layout, VK_SHADER_STAGE_COMPUTE_BIT,
      0, uint32_t(constants.size_bytes()), constants.data());
  gpu.Device<PFN_vkCmdDispatch>("vkCmdDispatch")(command, groupsX, groupsY, 1);
}

void VulkanFirstFrame::Impl::ResolveColor(const StartupResolve& state, std::span<const uint32_t> source,
                                           std::span<uint8_t> tiled) {
  const auto pitchTiles = CeilDiv(state.pitch, kTileWidth);
  const auto heightTiles = CeilDiv(state.height, kTextureTile);
  Resources resources;
  const auto edramBuffer = gpu.CreateBuffer(resources, source.size_bytes(), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
  const auto tiledBuffer = gpu.CreateBuffer(resources, tiled.size(), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
  std::memcpy(edramBuffer.mapped, source.data(), edramBuffer.size);
  std::memcpy(tiledBuffer.mapped, tiled.data(), tiledBuffer.size);
  const std::array constants{
      pitchTiles | (state.base_tile << 13), (state.width / 8) << 5, state.destination_info,
      (state.pitch / kTextureTile) | (heightTiles << 10), 0u};
  gpu.Run([&](VkCommandBuffer command) {
    Compute(command, resources, resolve_fast_32bpp_1x2xmsaa_cs, constants, {edramBuffer, tiledBuffer},
        CeilDiv(state.width, 64), state.height / 8);
    gpu.HostReadBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT);
  });

  for (uint32_t y = 0; y < state.height; ++y) {
    for (uint32_t x = 0; x < state.width; ++x) {
      const auto address = TiledOffset(state.pitch, x, y);
      auto expected = source[EdramOffset(state.base_tile, pitchTiles, x, y, false)];
      if (state.destination_info & (1u << 24)) expected = SwapRedBlue(expected);
      expected = SwapEndian(expected, state.destination_info & 7);
      uint32_t actual;
      std::memcpy(&actual, tiledBuffer.mapped + address, sizeof(actual));
      Require(actual == expected, "Vulkan EDRAM resolve disagrees with the CPU tiled-address check.");
    }
  }
  std::memcpy(tiled.data(), tiledBuffer.mapped, tiled.size());
}

void VulkanFirstFrame::Resolve(const StartupResolve& state, std::span<uint8_t> tiled) {
  Require((impl_->depth_drawn || impl_->presented_frames) && !impl_->color_resolved && state.width && state.height &&
      state.width == state.pitch && !(state.width % kTextureTile) && !(state.height % 8) &&
      state.width <= 2048 && state.height <= 2048 && state.base_tile < kEdramTiles &&
      (state.destination_info & ~0x01000003) == (6u << 7) &&
      tiled.size() == state.pitch * CeilDiv(state.height, kTextureTile) * kTextureTile * sizeof(uint32_t),
      "Unsupported EDRAM resolve format or dimensions.");
  impl_->ResolveColor(state, impl_->edram, tiled);
  impl_->resolved = state;
  impl_->color_resolved = true;
  std::cout << "Vulkan resolved EDRAM RGBA8 into the guest's tiled " << state.width << 'x' << state.height
            << " front buffer.\n";
}

std::vector<uint32_t> VulkanFirstFrame::Impl::ReadImage(std::span<const uint8_t> tiled,
    uint32_t width, uint32_t height, uint32_t pitch, uint32_t endian, uint32_t swizzle, bool display) {
  Resources resources;
  const auto guest = gpu.CreateBuffer(resources, tiled.size(), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
  const auto bytes = width * height * sizeof(uint32_t);
  const auto untiled = gpu.CreateBuffer(resources, bytes,
      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
  const auto readback = gpu.CreateBuffer(resources, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
  std::memcpy(guest.mapped, tiled.data(), tiled.size());
  const auto components = FrontBufferMapping(swizzle);
  const auto image = gpu.CreateImage(resources, width, height, VK_FORMAT_R8G8B8A8_UNORM, VK_SAMPLE_COUNT_1_BIT,
      VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
      components);
  const std::array constants{1u | (endian << 2), 0u, pitch, 0u, width, height, 1u, 0u, width * 4, height};
  gpu.Run([&](VkCommandBuffer command) {
    Compute(command, resources, texture_load_32bpb_cs, constants, {untiled, guest},
        CeilDiv(width, 32), CeilDiv(height, 32));
    const auto barrier = gpu.Device<PFN_vkCmdPipelineBarrier>("vkCmdPipelineBarrier");
    const VkMemoryBarrier untiledReady{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr,
        VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT};
    barrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
        0, 1, &untiledReady, 0, nullptr, 0, nullptr);
    constexpr auto aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    constexpr auto transferDst = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    constexpr auto transferSrc = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    gpu.ImageBarrier(command, image.handle, aspect, VK_IMAGE_LAYOUT_UNDEFINED, transferDst,
        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
    const VkBufferImageCopy region{0, 0, 0, {aspect, 0, 0, 1}, {}, {width, height, 1}};
    gpu.Device<PFN_vkCmdCopyBufferToImage>("vkCmdCopyBufferToImage")(
        command, untiled.handle, image.handle, transferDst, 1, &region);
    gpu.ImageBarrier(command, image.handle, aspect, transferDst, transferSrc,
        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    gpu.Device<PFN_vkCmdCopyImageToBuffer>("vkCmdCopyImageToBuffer")(
        command, image.handle, transferSrc, readback.handle, 1, &region);
    gpu.HostReadBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    if (display) {
      gpu.ImageBarrier(command, image.handle, aspect, transferSrc, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
          VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
          VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    }
  });
  if (display && presenter->Present(image.view, {width, height}))
    std::cout << "Queued the guest front buffer for Vulkan window presentation.\n";

  // Image copies bypass the view, so apply the same component mapping to the readback.
  std::vector<uint32_t> pixels(width * height);
  const auto* rawPixels = reinterpret_cast<const uint32_t*>(readback.mapped);
  for (uint32_t y = 0; y < height; ++y) {
    for (uint32_t x = 0; x < width; ++x) {
      uint32_t expected;
      std::memcpy(&expected, tiled.data() + TiledOffset(pitch, x, y), sizeof(expected));
      const auto index = y * width + x;
      Require(rawPixels[index] == SwapEndian(expected, endian), "Vulkan front buffer disagrees with the CPU untile check.");
      pixels[index] = Swizzle(rawPixels[index], components);
    }
  }
  return pixels;
}

void VulkanFirstFrame::Present(std::span<const uint8_t> tiled, uint32_t width, uint32_t height,
                              uint32_t pitch, uint32_t endian, uint32_t swizzle) {
  auto& state = *impl_;
  Require(state.color_resolved && width == state.resolved.width && height == state.resolved.height &&
      pitch == state.resolved.pitch && (state.resolved.destination_info & 7) == endian,
      "The front-buffer texture does not match the EDRAM resolve.");
  state.frame = state.ReadImage(tiled, width, height, pitch, endian, swizzle, bool(state.presenter));
  state.color_resolved = false;
  state.depth_drawn = false;
  if (state.presented_frames++) return;
  Require(std::ranges::all_of(state.frame, [](uint32_t pixel) { return pixel == 0xFF000000; }),
      "The TU1 startup frame differs from the expected opaque black.");

  // A patterned EDRAM source checks address and component order independently
  // of the real startup frame, whose RGB values are all zero.
  std::vector<uint32_t> pattern(state.edram.size());
  const auto edramPitch = CeilDiv(pitch, kTileWidth);
  const auto expectedPixel = [](uint32_t x, uint32_t y) {
    return (x * 13 & 255) | ((y * 17 & 255) << 8) | (((x ^ y) & 255) << 16) | 0x64000000;
  };
  for (uint32_t y = 0; y < height; ++y)
    for (uint32_t x = 0; x < width; ++x)
      pattern[EdramOffset(state.resolved.base_tile, edramPitch, x, y, false)] = expectedPixel(x, y);
  std::vector<uint8_t> control(tiled.size());
  state.ResolveColor(state.resolved, pattern, control);
  const auto patternFrame = state.ReadImage(control, width, height, pitch, endian, swizzle);
  for (uint32_t y = 0; y < height; ++y)
    for (uint32_t x = 0; x < width; ++x)
      Require(patternFrame[y * width + x] == (expectedPixel(x, y) | 0xFF000000),
          "Patterned Vulkan resolve/front-buffer check failed.");
  std::cout << "Verified startup and patterned Vulkan readbacks across all " << state.frame.size()
            << " pixels at " << width << 'x' << height << ".\n";
}

void VulkanFirstFrame::WriteFrame(const std::filesystem::path& output) const {
  const auto& frame = impl_->frame;
  Require(!frame.empty(), "The Vulkan front buffer is empty.");
  const HANDLE file = CreateFileW(output.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
  Require(file != INVALID_HANDLE_VALUE, "The front-buffer output must be a new writable file.");
  DWORD written;
  const auto size = DWORD(frame.size() * sizeof(uint32_t));
  const auto success = WriteFile(file, frame.data(), size, &written, nullptr);
  CloseHandle(file);
  Require(success && written == size, "Could not write the complete Vulkan frame.");
}

void VulkanFirstFrame::VerifyVideoColor(const std::filesystem::path& shaders) {
  VulkanFirstFrame renderer(shaders);
  constexpr uint32_t width = 1280, height = 720;
  std::array<std::vector<uint8_t>, 3> bytes;
  std::array<VideoDraw::Plane, 3> planes{};
  for (size_t i = 0; i < planes.size(); ++i) {
    const auto w = i ? width / 2 : width, h = i ? height / 2 : height;
    const auto pitch = CeilDiv(w, 256) * 256;
    bytes[i].resize(pitch * h, 0xEE);
    for (uint32_t y = 0; y < h; ++y) {
      for (uint32_t x = 0; x < w; ++x) {
        bytes[i][y * pitch + x] = static_cast<uint8_t>(40 + (x * (i + 2) + y * (5 - i)) % 160);
      }
    }
    planes[i] = {w, h, pitch, bytes[i]};
  }
  constexpr std::array<float, 24> quad{-1,1,0,1,0,0, 1,1,0,1,1,0, -1,-1,0,1,0,1, 1,-1,0,1,1,1};
  std::array<uint32_t, quad.size()> vertices{};
  for (size_t i = 0; i < quad.size(); ++i)
    vertices[i] = __builtin_bswap32(std::bit_cast<uint32_t>(quad[i]));
  constexpr std::array<float, 16> matrix{1.164f,1.596f,0,-0.874f, 1.164f,-0.813f,-0.392f,0.532f,
      1.164f,0,2.017f,-1.086f, 1,0,0,1};
  const auto vs = ReadGuestShader(shaders / "video.vs"), ps = ReadGuestShader(shaders / "video.ps");
  VideoDraw draw{width, height, 0x2D0, planes,
      {reinterpret_cast<const uint8_t*>(vertices.data()), sizeof(vertices)}, vs, ps,
      std::bit_cast<std::array<uint32_t, matrix.size()>>(matrix)};
  for (int frame = 0; frame < 2; ++frame) {
    renderer.impl_->validated_video_color = false;
    renderer.DrawVideo(draw);
    Require(renderer.impl_->validated_video_color, "The patterned video draw produced a flat image.");
    std::ranges::reverse(bytes[0]);
  }
}

void VulkanFirstFrame::VerifyHiddenPresentation() {
  Vulkan gpu;
  gpu.Init(Display::Hidden);
  SwapchainPresenter presenter(gpu);
  Resources images;
  constexpr VkExtent2D extent{32, 16};
  constexpr auto format = VK_FORMAT_R8G8B8A8_UNORM;
  constexpr auto color = VK_IMAGE_ASPECT_COLOR_BIT;
  constexpr auto writeLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  constexpr auto sampleLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  constexpr auto outputLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
  constexpr auto readLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
  const auto source = gpu.CreateImage(images, extent.width, extent.height, format, VK_SAMPLE_COUNT_1_BIT, color,
      VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, FrontBufferMapping(0xA0A));
  const auto output = gpu.CreateImage(images, extent.width, extent.height, format, VK_SAMPLE_COUNT_1_BIT, color,
      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
  constexpr uint32_t pixels = extent.width * extent.height;
  const auto upload = gpu.CreateBuffer(images, pixels * sizeof(uint32_t), VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
  const auto readback = gpu.CreateBuffer(images, pixels * sizeof(uint32_t), VK_BUFFER_USAGE_TRANSFER_DST_BIT);
  auto* pattern = reinterpret_cast<uint32_t*>(upload.mapped);
  for (uint32_t i = 0; i < pixels; ++i) {
    const auto x = i % extent.width, y = i / extent.width;
    pattern[i] = (x * 7) | (y * 15 << 8) | ((x ^ y) * 3 << 16) | 0x94000000;
  }
  FrontBufferComposite composite(gpu, format);
  gpu.Run([&](VkCommandBuffer command) {
    gpu.ImageBarrier(command, source.handle, color, VK_IMAGE_LAYOUT_UNDEFINED, writeLayout,
        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
    const VkBufferImageCopy region{0, 0, 0, {color, 0, 0, 1}, {}, {extent.width, extent.height, 1}};
    gpu.Device<PFN_vkCmdCopyBufferToImage>("vkCmdCopyBufferToImage")(command, upload.handle, source.handle,
        writeLayout, 1, &region);
    gpu.ImageBarrier(command, source.handle, color, writeLayout, sampleLayout,
        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
        VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    gpu.ImageBarrier(command, output.handle, color, VK_IMAGE_LAYOUT_UNDEFINED, outputLayout,
        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0,
        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
    composite.Draw(command, source.view, extent, output.view, extent);
    gpu.ImageBarrier(command, output.handle, color, outputLayout, readLayout,
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    gpu.Device<PFN_vkCmdCopyImageToBuffer>("vkCmdCopyImageToBuffer")(command, output.handle, readLayout,
        readback.handle, 1, &region);
    gpu.HostReadBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
  });
  const auto* result = reinterpret_cast<const uint32_t*>(readback.mapped);
  for (uint32_t i = 0; i < pixels; ++i)
    Require(result[i] == (SwapRedBlue(pattern[i]) | 0xFF000000), "Synthetic Vulkan compositor readback differs.");
  std::cout << "Verified all " << pixels << " synthetic compositor pixels.\n";
  Require(presenter.Present(source.view, extent) && presenter.Present(source.view, extent),
      "The hidden Win32 swapchain could not present two synthetic frames.");
  const auto window = gpu.window.handle;
  Require(SetWindowPos(window, nullptr, 0, 0, 800, 600, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE) != 0,
      "Could not resize the hidden Win32 presentation surface.");
  Require(presenter.Present(source.view, extent), "Could not present after recreating the hidden swapchain.");
  std::cout << "PASS Vulkan presented three synthetic frames to a hidden Win32 swapchain, including after resize.\n";
}

}  // namespace wrathfall::xenon
