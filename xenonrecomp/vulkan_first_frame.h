#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>

namespace wrathfall::xenon {

struct StartupDepthDraw {
  uint32_t width, height, pitch, base_tile, stencil_reference;
  std::span<const uint8_t> vertices;
  std::span<const uint32_t> vertex_program;
};

struct StartupResolve {
  uint32_t width, height, pitch, base_tile, destination_info;
};

struct VideoDraw {
  struct Plane {
    uint32_t width, height, pitch;
    std::span<const uint8_t> bytes;
  };
  uint32_t width, height, base_tile;
  std::array<Plane, 3> planes;
  std::span<const uint8_t> vertices;
  std::span<const uint32_t> vertex_program, pixel_program;
  std::array<uint32_t, 16> pixel_constants;
};

// Synchronous Vulkan backend for the supported TU1 startup batches.
class VulkanFirstFrame {
 public:
  explicit VulkanFirstFrame(const std::filesystem::path& shaders, bool live = false);
  ~VulkanFirstFrame();

  void DrawDepth(const StartupDepthDraw& draw);
  void DrawVideo(const VideoDraw& draw);
  bool ClearZeroColorRectangles(uint32_t pitch, uint32_t baseTile, uint32_t msaaMode, bool wideColor,
                                std::span<const uint8_t> vertices, std::span<const uint32_t> vertexProgram,
                                std::span<const uint32_t> pixelProgram);
  void Resolve(const StartupResolve& resolve, std::span<uint8_t> tiled);
  void Present(std::span<const uint8_t> tiled, uint32_t width, uint32_t height,
               uint32_t pitch, uint32_t endian, uint32_t swizzle);
  void WriteFrame(const std::filesystem::path& output) const;
  bool PumpWindow();
  static void VerifyHiddenPresentation();
  static void VerifyVideoColor(const std::filesystem::path& shaders);
  static void VerifyColorClear(const std::filesystem::path& shaders);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace wrathfall::xenon
