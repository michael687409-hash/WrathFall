#pragma once

#include <cstddef>
#include <filesystem>

struct Image;

namespace wrathfall::xenon {

struct SwitchScanSummary {
  size_t switches = 0;
  size_t unbounded_inline_switches = 0;
  size_t byte_dispatches = 0;
  size_t indexed_callbacks = 0;
  size_t register_callbacks = 0;
  size_t fixed_offset = 0;
  size_t direct_targets = 0;
  size_t unresolved = 0;
};

SwitchScanSummary ClassifyCounterBranches(const Image& image, const std::filesystem::path& directory);

}  // namespace wrathfall::xenon
