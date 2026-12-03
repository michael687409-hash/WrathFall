#include <windows.h>
#include <vulkan/vulkan.h>

#include <array>
#include <bit>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
void Check(VkResult result, const char* action) {
  if (result != VK_SUCCESS) throw std::runtime_error(std::string(action) + " returned " + std::to_string(result));
}

template <typename Proc>
Proc LoadProc(PFN_vkVoidFunction function, const char* name) {
  if (!function) throw std::runtime_error(std::string("Missing Vulkan function ") + name);
  return reinterpret_cast<Proc>(function);
}

std::vector<uint32_t> ReadSpirv(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary | std::ios::ate);
  input.exceptions(std::ios::failbit | std::ios::badbit);
  const auto size = input.tellg();
  if (size < 20 || size % 4 || size > 1024 * 1024) throw std::runtime_error("Invalid private SPIR-V file size.");
  input.seekg(0);
  std::vector<uint32_t> words(size / 4);
  input.read(reinterpret_cast<char*>(words.data()), size);
  if (words.front() != 0x07230203) throw std::runtime_error("Invalid SPIR-V header.");
  return words;
}

struct VulkanContext {
  HMODULE library = LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  PFN_vkGetInstanceProcAddr getInstanceProc = nullptr;
  PFN_vkGetDeviceProcAddr getDeviceProc = nullptr;
  VkInstance instance = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  VkShaderModule vertex = VK_NULL_HANDLE, pixel = VK_NULL_HANDLE;
  std::array<VkDescriptorSetLayout, 2> sets{};
  VkPipelineLayout layout = VK_NULL_HANDLE;
  VkPipeline pipeline = VK_NULL_HANDLE;
  std::array<VkBuffer, 4> buffers{};
  std::array<VkDeviceMemory, 4> bufferMemory{};
  std::array<VkImage, 2> images{};
  std::array<VkImageView, 2> views{};
  std::array<VkDeviceMemory, 2> imageMemory{};
  VkDescriptorPool descriptors = VK_NULL_HANDLE;
  VkCommandPool commands = VK_NULL_HANDLE;

  ~VulkanContext() {
    if (device) {
      if (commands) reinterpret_cast<PFN_vkDestroyCommandPool>(getDeviceProc(device, "vkDestroyCommandPool"))(device, commands, nullptr);
      if (descriptors) reinterpret_cast<PFN_vkDestroyDescriptorPool>(getDeviceProc(device, "vkDestroyDescriptorPool"))(device, descriptors, nullptr);
      const auto destroyBuffer = reinterpret_cast<PFN_vkDestroyBuffer>(getDeviceProc(device, "vkDestroyBuffer"));
      const auto destroyImage = reinterpret_cast<PFN_vkDestroyImage>(getDeviceProc(device, "vkDestroyImage"));
      const auto destroyView = reinterpret_cast<PFN_vkDestroyImageView>(getDeviceProc(device, "vkDestroyImageView"));
      const auto freeMemory = reinterpret_cast<PFN_vkFreeMemory>(getDeviceProc(device, "vkFreeMemory"));
      for (size_t i = 0; i < buffers.size(); ++i) {
        if (buffers[i]) destroyBuffer(device, buffers[i], nullptr);
        if (bufferMemory[i]) freeMemory(device, bufferMemory[i], nullptr);
      }
      for (size_t i = 0; i < images.size(); ++i) {
        if (views[i]) destroyView(device, views[i], nullptr);
        if (images[i]) destroyImage(device, images[i], nullptr);
        if (imageMemory[i]) freeMemory(device, imageMemory[i], nullptr);
      }
      if (pipeline) reinterpret_cast<PFN_vkDestroyPipeline>(getDeviceProc(device, "vkDestroyPipeline"))(device, pipeline, nullptr);
      if (layout) reinterpret_cast<PFN_vkDestroyPipelineLayout>(getDeviceProc(device, "vkDestroyPipelineLayout"))(device, layout, nullptr);
      const auto destroySet = reinterpret_cast<PFN_vkDestroyDescriptorSetLayout>(getDeviceProc(device, "vkDestroyDescriptorSetLayout"));
      for (auto set : sets) if (set) destroySet(device, set, nullptr);
      const auto destroyModule = reinterpret_cast<PFN_vkDestroyShaderModule>(getDeviceProc(device, "vkDestroyShaderModule"));
      if (pixel) destroyModule(device, pixel, nullptr);
      if (vertex) destroyModule(device, vertex, nullptr);
      reinterpret_cast<PFN_vkDestroyDevice>(getDeviceProc(device, "vkDestroyDevice"))(device, nullptr);
    }
    if (instance) reinterpret_cast<PFN_vkDestroyInstance>(getInstanceProc(instance, "vkDestroyInstance"))(instance, nullptr);
    if (library) FreeLibrary(library);
  }
};
}

int wmain(int argc, wchar_t** argv) {
  try {
    if (argc != 4) throw std::runtime_error("Usage: pipeline-probe <vertex SPIR-V> <pixel SPIR-V> <vertex capture>");
    const auto vertex = ReadSpirv(argv[1]);
    const auto pixel = ReadSpirv(argv[2]);
    VulkanContext vk;
    if (!vk.library) throw std::runtime_error("Windows Vulkan loader unavailable.");
    vk.getInstanceProc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(vk.library, "vkGetInstanceProcAddr"));
    if (!vk.getInstanceProc) throw std::runtime_error("Windows Vulkan loader has no entry point.");
#define INSTANCE_PROC(name) const auto name = LoadProc<PFN_##name>(vk.getInstanceProc(vk.instance, #name), #name)
#define DEVICE_PROC(name) const auto name = LoadProc<PFN_##name>(vk.getDeviceProc(vk.device, #name), #name)
    INSTANCE_PROC(vkCreateInstance);
    VkApplicationInfo application{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    application.pApplicationName = "WrathFall offline pipeline probe";
    application.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo instanceInfo{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    instanceInfo.pApplicationInfo = &application;
    Check(vkCreateInstance(&instanceInfo, nullptr, &vk.instance), "vkCreateInstance");
    INSTANCE_PROC(vkEnumeratePhysicalDevices);
    INSTANCE_PROC(vkGetPhysicalDeviceProperties);
    INSTANCE_PROC(vkGetPhysicalDeviceFeatures2);
    INSTANCE_PROC(vkGetPhysicalDeviceMemoryProperties);
    INSTANCE_PROC(vkGetPhysicalDeviceQueueFamilyProperties);
    INSTANCE_PROC(vkCreateDevice);
    INSTANCE_PROC(vkGetDeviceProcAddr);
    vk.getDeviceProc = vkGetDeviceProcAddr;
    uint32_t adapterCount = 0;
    Check(vkEnumeratePhysicalDevices(vk.instance, &adapterCount, nullptr), "vkEnumeratePhysicalDevices");
    std::vector<VkPhysicalDevice> adapters(adapterCount);
    Check(vkEnumeratePhysicalDevices(vk.instance, &adapterCount, adapters.data()), "vkEnumeratePhysicalDevices");
    if (adapters.empty()) throw std::runtime_error("No Vulkan adapter.");
    const auto adapter = adapters.front();
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(adapter, &properties);
    VkPhysicalDeviceDynamicRenderingFeatures dynamic{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES};
    VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &dynamic};
    vkGetPhysicalDeviceFeatures2(adapter, &features);
    if (!dynamic.dynamicRendering || !features.features.depthClamp ||
        !(properties.limits.framebufferDepthSampleCounts & VK_SAMPLE_COUNT_4_BIT))
      throw std::runtime_error("The adapter lacks 4x depth rendering.");
    uint32_t queueCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(adapter, &queueCount, nullptr);
    std::vector<VkQueueFamilyProperties> queues(queueCount);
    vkGetPhysicalDeviceQueueFamilyProperties(adapter, &queueCount, queues.data());
    uint32_t graphicsQueue = 0;
    while (graphicsQueue < queueCount && !(queues[graphicsQueue].queueFlags & VK_QUEUE_GRAPHICS_BIT)) ++graphicsQueue;
    if (graphicsQueue == queueCount) throw std::runtime_error("No Vulkan graphics queue.");

    constexpr float priority = 1.0f;
    VkDeviceQueueCreateInfo queue{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, graphicsQueue, 1, &priority};
    VkDeviceCreateInfo device{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &dynamic, 0, 1, &queue};
    device.pEnabledFeatures = &features.features;
    Check(vkCreateDevice(adapter, &device, nullptr, &vk.device), "vkCreateDevice");
    DEVICE_PROC(vkCreateShaderModule);
    DEVICE_PROC(vkCreateDescriptorSetLayout);
    DEVICE_PROC(vkCreatePipelineLayout);
    DEVICE_PROC(vkCreateGraphicsPipelines);

    const auto module = [&](const std::vector<uint32_t>& words, VkShaderModule& result) {
      const VkShaderModuleCreateInfo shader{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0,
                                          words.size() * sizeof(uint32_t), words.data()};
      Check(vkCreateShaderModule(vk.device, &shader, nullptr, &result), "vkCreateShaderModule");
    };
    module(vertex, vk.vertex);
    module(pixel, vk.pixel);

    constexpr VkShaderStageFlags bothStages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    constexpr VkDescriptorSetLayoutBinding physicalMemory{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, bothStages, nullptr};
    constexpr std::array constants{
        VkDescriptorSetLayoutBinding{0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, bothStages, nullptr},
        VkDescriptorSetLayoutBinding{4, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, bothStages, nullptr},
    };
    const VkDescriptorSetLayoutCreateInfo memorySet{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 1, &physicalMemory};
    const VkDescriptorSetLayoutCreateInfo constantsSet{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, uint32_t(constants.size()), constants.data()};
    Check(vkCreateDescriptorSetLayout(vk.device, &memorySet, nullptr, &vk.sets[0]), "Create shared-memory layout");
    Check(vkCreateDescriptorSetLayout(vk.device, &constantsSet, nullptr, &vk.sets[1]), "Create shader-constant layout");
    const VkPipelineLayoutCreateInfo pipelineLayout{
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, uint32_t(vk.sets.size()), vk.sets.data()};
    Check(vkCreatePipelineLayout(vk.device, &pipelineLayout, nullptr, &vk.layout), "vkCreatePipelineLayout");

    const VkPipelineShaderStageCreateInfo stage{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
        VK_SHADER_STAGE_VERTEX_BIT, vk.vertex, "main"};
    const VkPipelineVertexInputStateCreateInfo vertexInput{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    const VkPipelineInputAssemblyStateCreateInfo primitive{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        nullptr, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, VK_FALSE};
    constexpr VkViewport viewport{0, 0, 640, 360, 0.0f, 1.0f};
    constexpr VkRect2D scissor{{0, 0}, {640, 360}};
    const VkPipelineViewportStateCreateInfo view{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        nullptr, 0, 1, &viewport, 1, &scissor};
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.depthClampEnable = VK_TRUE;
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_4_BIT;
    VkPipelineDepthStencilStateCreateInfo depth{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    depth.depthTestEnable = VK_TRUE;
    depth.depthWriteEnable = VK_TRUE;
    depth.depthCompareOp = VK_COMPARE_OP_ALWAYS;
    VkPipelineRenderingCreateInfo targets{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    constexpr auto depthFormat = VK_FORMAT_D32_SFLOAT;
    targets.depthAttachmentFormat = depthFormat;
    VkGraphicsPipelineCreateInfo pipeline{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &targets};
    pipeline.stageCount = 1;
    pipeline.pStages = &stage;
    pipeline.pVertexInputState = &vertexInput;
    pipeline.pInputAssemblyState = &primitive;
    pipeline.pViewportState = &view;
    pipeline.pRasterizationState = &raster;
    pipeline.pMultisampleState = &multisample;
    pipeline.pDepthStencilState = &depth;
    pipeline.layout = vk.layout;
    Check(vkCreateGraphicsPipelines(vk.device, VK_NULL_HANDLE, 1, &pipeline, nullptr, &vk.pipeline),
          "Create 4x depth-only pipeline");

    DEVICE_PROC(vkCreateBuffer);
    DEVICE_PROC(vkGetBufferMemoryRequirements);
    DEVICE_PROC(vkAllocateMemory);
    DEVICE_PROC(vkBindBufferMemory);
    DEVICE_PROC(vkMapMemory);
    DEVICE_PROC(vkUnmapMemory);
    DEVICE_PROC(vkCreateImage);
    DEVICE_PROC(vkGetImageMemoryRequirements);
    DEVICE_PROC(vkBindImageMemory);
    DEVICE_PROC(vkCreateImageView);
    DEVICE_PROC(vkCreateDescriptorPool);
    DEVICE_PROC(vkAllocateDescriptorSets);
    DEVICE_PROC(vkUpdateDescriptorSets);
    DEVICE_PROC(vkCreateCommandPool);
    DEVICE_PROC(vkAllocateCommandBuffers);
    DEVICE_PROC(vkBeginCommandBuffer);
    DEVICE_PROC(vkEndCommandBuffer);
    DEVICE_PROC(vkCmdPipelineBarrier);
    DEVICE_PROC(vkCmdBeginRendering);
    DEVICE_PROC(vkCmdEndRendering);
    DEVICE_PROC(vkCmdBindPipeline);
    DEVICE_PROC(vkCmdBindDescriptorSets);
    DEVICE_PROC(vkCmdDraw);
    DEVICE_PROC(vkCmdCopyImageToBuffer);
    DEVICE_PROC(vkGetDeviceQueue);
    DEVICE_PROC(vkQueueSubmit);
    DEVICE_PROC(vkQueueWaitIdle);

    VkPhysicalDeviceMemoryProperties memory{};
    vkGetPhysicalDeviceMemoryProperties(adapter, &memory);
    const auto allocate = [&](const VkMemoryRequirements& req, VkMemoryPropertyFlags flags, VkDeviceMemory& result) {
      for (uint32_t i = 0; i < memory.memoryTypeCount; ++i) {
        if (!(req.memoryTypeBits & (1u << i)) || (memory.memoryTypes[i].propertyFlags & flags) != flags) continue;
        const VkMemoryAllocateInfo info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, req.size, i};
        Check(vkAllocateMemory(vk.device, &info, nullptr, &result), "vkAllocateMemory");
        return;
      }
      throw std::runtime_error("No compatible Vulkan memory type.");
    };
    constexpr auto cpuMemory = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    const auto createBuffer = [&](unsigned slot, size_t size, VkBufferUsageFlags usage, const void* initial = nullptr) {
      const VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, size, usage};
      Check(vkCreateBuffer(vk.device, &info, nullptr, &vk.buffers[slot]), "vkCreateBuffer");
      VkMemoryRequirements req;
      vkGetBufferMemoryRequirements(vk.device, vk.buffers[slot], &req);
      allocate(req, cpuMemory, vk.bufferMemory[slot]);
      Check(vkBindBufferMemory(vk.device, vk.buffers[slot], vk.bufferMemory[slot], 0), "vkBindBufferMemory");
      if (initial) {
        void* target = nullptr;
        Check(vkMapMemory(vk.device, vk.bufferMemory[slot], 0, size, 0, &target), "vkMapMemory upload");
        std::memcpy(target, initial, size);
        vkUnmapMemory(vk.device, vk.bufferMemory[slot]);
      }
    };
    // The captured guest draw uses three vertices with constant Z and four zero
    // interpolants. Move the last vertex and add the fourth corner for a strip.
    constexpr unsigned stride = 7;
    std::array<uint32_t, stride * 4> vertices{};
    std::ifstream stream(std::filesystem::path(argv[3]), std::ios::binary);
    stream.exceptions(std::ios::badbit | std::ios::failbit);
    stream.read(reinterpret_cast<char*>(vertices.data()), stride * 3 * sizeof(uint32_t));
    vertices[stride * 3] = vertices[stride * 2];
    vertices[stride * 3 + 1] = vertices[stride * 2 + 1];
    vertices[stride * 3 + 2] = vertices[stride * 2 + 2];
    vertices[stride * 2] = vertices[0];
    createBuffer(0, sizeof(vertices), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, vertices.data());
    std::array<uint32_t, 256> system{};
    const auto putFloat = [&](unsigned index, float value) { system[index] = std::bit_cast<uint32_t>(value); };
    putFloat(4, 2.0f / 640); putFloat(5, 2.0f / 360); putFloat(6, 1);
    putFloat(8, 1.0f / 640 - 1); putFloat(9, 1.0f / 360 - 1);
    createBuffer(1, sizeof(system), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, system.data());
    std::array<uint32_t, 192> fetch{};
    fetch[0] = 3;
    fetch[1] = uint32_t(vertices.size() << 2) | 2u;  // 8-in-32, preserve the guest byte order.
    createBuffer(2, sizeof(fetch), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, fetch.data());
    constexpr VkDeviceSize readbackSize = 640 * 360 * sizeof(float);
    createBuffer(3, readbackSize, VK_BUFFER_USAGE_TRANSFER_DST_BIT);

    constexpr std::array poolSizes{VkDescriptorPoolSize{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1},
                                  VkDescriptorPoolSize{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2}};
    const VkDescriptorPoolCreateInfo pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        nullptr, 0, 2, uint32_t(poolSizes.size()), poolSizes.data()};
    Check(vkCreateDescriptorPool(vk.device, &pool, nullptr, &vk.descriptors), "vkCreateDescriptorPool");
    const VkDescriptorSetAllocateInfo setAllocation{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        nullptr, vk.descriptors, uint32_t(vk.sets.size()), vk.sets.data()};
    std::array<VkDescriptorSet, 2> setHandles{};
    Check(vkAllocateDescriptorSets(vk.device, &setAllocation, setHandles.data()), "vkAllocateDescriptorSets");
    const std::array bound{VkDescriptorBufferInfo{vk.buffers[0], 0, sizeof(vertices)},
                           VkDescriptorBufferInfo{vk.buffers[1], 0, sizeof(system)},
                           VkDescriptorBufferInfo{vk.buffers[2], 0, sizeof(fetch)}};
    const std::array writes{
        VkWriteDescriptorSet{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, setHandles[0], 0, 0, 1,
            VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &bound[0]},
        VkWriteDescriptorSet{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, setHandles[1], 0, 0, 1,
            VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &bound[1]},
        VkWriteDescriptorSet{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, setHandles[1], 4, 0, 1,
            VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &bound[2]},
    };
    vkUpdateDescriptorSets(vk.device, uint32_t(writes.size()), writes.data(), 0, nullptr);

    const VkImageSubresourceRange depthRange{VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
    for (unsigned slot = 0; slot < vk.images.size(); ++slot) {
      VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, nullptr, 0, VK_IMAGE_TYPE_2D,
          depthFormat, {640, 360, 1}, 1, 1, slot ? VK_SAMPLE_COUNT_1_BIT : VK_SAMPLE_COUNT_4_BIT,
          VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
      Check(vkCreateImage(vk.device, &image, nullptr, &vk.images[slot]), "vkCreateImage depth");
      VkMemoryRequirements req;
      vkGetImageMemoryRequirements(vk.device, vk.images[slot], &req);
      allocate(req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, vk.imageMemory[slot]);
      Check(vkBindImageMemory(vk.device, vk.images[slot], vk.imageMemory[slot], 0), "vkBindImageMemory");
      const VkImageViewCreateInfo imageView{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0, vk.images[slot],
          VK_IMAGE_VIEW_TYPE_2D, depthFormat, {}, depthRange};
      Check(vkCreateImageView(vk.device, &imageView, nullptr, &vk.views[slot]), "vkCreateImageView");
    }
    const VkCommandPoolCreateInfo commandPool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, 0, graphicsQueue};
    Check(vkCreateCommandPool(vk.device, &commandPool, nullptr, &vk.commands), "vkCreateCommandPool");
    const VkCommandBufferAllocateInfo commandAllocation{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr,
        vk.commands, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer command = VK_NULL_HANDLE;
    Check(vkAllocateCommandBuffers(vk.device, &commandAllocation, &command), "vkAllocateCommandBuffers");
    const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
        VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    Check(vkBeginCommandBuffer(command, &begin), "vkBeginCommandBuffer");
    constexpr auto depthLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    for (auto image : vk.images) {
      const VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0,
          VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, depthLayout,
          VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, image, depthRange};
      vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
          VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    }
    VkRenderingAttachmentInfo attachment{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, nullptr,
        vk.views[0], depthLayout, VK_RESOLVE_MODE_SAMPLE_ZERO_BIT, vk.views[1], depthLayout,
        VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE};
    attachment.clearValue.depthStencil.depth = 1;
    VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO, nullptr, 0, scissor, 1};
    rendering.pDepthAttachment = &attachment;
    vkCmdBeginRendering(command, &rendering);
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.pipeline);
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.layout, 0,
                            uint32_t(setHandles.size()), setHandles.data(), 0, nullptr);
    vkCmdDraw(command, 4, 1, 0, 0);
    vkCmdEndRendering(command);
    const VkImageMemoryBarrier ready{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr,
        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, depthLayout,
        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, vk.images[1], depthRange};
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
        0, 0, nullptr, 0, nullptr, 1, &ready);
    const VkBufferImageCopy copy{0, 0, 0, {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1}, {}, {640, 360, 1}};
    vkCmdCopyImageToBuffer(command, vk.images[1], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, vk.buffers[3], 1, &copy);
    const VkMemoryBarrier hostReady{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr,
        VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
        0, 1, &hostReady, 0, nullptr, 0, nullptr);
    Check(vkEndCommandBuffer(command), "vkEndCommandBuffer");
    VkQueue graphics = VK_NULL_HANDLE;
    vkGetDeviceQueue(vk.device, graphicsQueue, 0, &graphics);
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &command;
    Check(vkQueueSubmit(graphics, 1, &submit, VK_NULL_HANDLE), "vkQueueSubmit");
    Check(vkQueueWaitIdle(graphics), "vkQueueWaitIdle");
    void* readable = nullptr;
    Check(vkMapMemory(vk.device, vk.bufferMemory[3], 0, readbackSize, 0, &readable), "vkMapMemory readback");
    const auto* depthValues = static_cast<const float*>(readable);
    unsigned drawn = 0;
    for (size_t i = 0; i < readbackSize / sizeof(float); ++i)
      if (depthValues[i] == 0.0f) ++drawn;
    vkUnmapMemory(vk.device, vk.bufferMemory[3]);
    if (drawn != 640 * 360)
      throw std::runtime_error("Unexpected depth coverage: " + std::to_string(drawn) + " pixels at depth zero.");
    std::cout << "Vulkan executed the captured vertex shader on " << properties.deviceName
              << " and verified all " << drawn << " pixels in a 640x360 offscreen depth readback.\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
