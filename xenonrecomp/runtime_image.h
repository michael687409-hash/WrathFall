#pragma once

#include "image.h"
#include "guest_memory.h"

#include <filesystem>
#include <optional>
#include <string_view>
#include <vector>

namespace wrathfall::xenon {

struct Tu1Image {
  struct Resource { uint32_t address, size; };
  struct Import {
    uint32_t slot;
    uint32_t thunk;
    uint16_t ordinal;
    bool kernel;
  };

  explicit Tu1Image(const std::filesystem::path& path);
  uint32_t HeaderField(uint32_t key, uint32_t guest_header) const;
  std::span<const uint8_t> Header() const;
  std::span<const uint8_t> TlsData() const;
  std::optional<Resource> FindXexResource(std::string_view name) const;

  std::vector<uint8_t> xex;
  Image image;
  std::vector<Import> imports;
  uint32_t tls_slots = 0;
  uint32_t tls_static_size = 0;
  uint32_t stack_size = 0;
  uint32_t xam_version = 0;
  uint32_t kernel_version = 0, kernel_min_version = 0;
};

uint32_t ReadBe32(std::span<const uint8_t> bytes, size_t offset = 0);
void WriteBe32(std::span<uint8_t> bytes, uint32_t value, size_t offset = 0);

}  // namespace wrathfall::xenon
