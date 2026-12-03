#include "guest_memory.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <stdexcept>
#include <system_error>
#include <vector>

namespace wrathfall::xenon {
namespace {

constexpr uint32_t kPhysicalSize = 0x20000000;
constexpr uint32_t kPhysicalAllocationEnd = kPhysicalSize - 0x10000;
constexpr uint32_t kSmallPage = uint32_t(GuestMemory::PhysicalPage::Small);
struct Window {
  uint32_t guest;
  uint32_t size;
  uint32_t physical;
  bool shared;
};
constexpr Window kLargePageAlias{0xA0000000, kPhysicalSize, 0, true};
constexpr Window kHugePageAlias{0xC0000000, kPhysicalSize, 0, true};
constexpr Window kSmallPageAlias{0xE0000000, 0x1FD00000, 0x1000, true};
constexpr std::array kWindows{
    Window{0, 0x7F000000, 0, false},
    Window{0x7F000000, 0x1000000, 0, true},  // GPU writeback and other low physical memory.
    Window{0x80000000, 0x20000000, 0, false},
    kLargePageAlias,
    kHugePageAlias,
    kSmallPageAlias,  // The 4 KiB alias has a physical bias.
    Window{0xFFD00000, 0x300000, 0, false},
};

bool IsPrivate(uint32_t address, size_t size) {
  return std::ranges::any_of(kWindows, [address, size](const Window& window) {
    return !window.shared && address >= window.guest &&
        uint64_t(address) + size <= uint64_t(window.guest) + window.size;
  });
}

const Window& PhysicalWindow(GuestMemory::PhysicalPage page) {
  switch (page) {
    case GuestMemory::PhysicalPage::Small: return kSmallPageAlias;
    case GuestMemory::PhysicalPage::Large: return kLargePageAlias;
    case GuestMemory::PhysicalPage::Huge: return kHugePageAlias;
  }
  throw std::invalid_argument("Unknown guest physical page size.");
}

std::optional<uint32_t> PhysicalOffset(uint32_t address) {
  const auto window = std::ranges::find_if(kWindows, [address](const Window& range) {
    return range.shared && address >= range.guest && uint64_t(address) < uint64_t(range.guest) + range.size;
  });
  if (window == kWindows.end()) return std::nullopt;
  return address - window->guest + window->physical;
}

[[noreturn]] void MemoryError(const char* operation, DWORD error = GetLastError()) {
  throw std::system_error(error, std::system_category(), operation);
}

}  // namespace

GuestMemory::GuestMemory() : physical_cache_(kPhysicalAllocationEnd / kSmallPage) {
  static_assert(sizeof(size_t) == sizeof(uint64_t));
  base_ = static_cast<uint8_t*>(VirtualAlloc2(nullptr, nullptr, size_t(kSize),
      MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0));
  if (!base_) MemoryError("Reserve guest address space");
  size_t split = 0, replaced = 0;
  HANDLE section = nullptr;
  try {
    for (; split + 1 < kWindows.size(); ++split) {
      const auto& window = kWindows[split];
      if (!VirtualFree(base_ + window.guest, window.size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER))
        MemoryError("Split guest address space");
    }
    section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_RESERVE,
        0, kPhysicalSize, nullptr);
    if (!section) MemoryError("Create shared guest physical memory");
    for (; replaced < kWindows.size(); ++replaced) {
      const auto& window = kWindows[replaced];
      auto* host = base_ + window.guest;
      void* result = window.shared ?
          MapViewOfFile3(section, nullptr, host, window.physical, window.size,
              MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0) :
          VirtualAlloc2(nullptr, host, window.size, MEM_RESERVE | MEM_REPLACE_PLACEHOLDER,
              PAGE_NOACCESS, nullptr, 0);
      if (!result) MemoryError("Map guest address window");
    }
  } catch (...) {
    if (section) CloseHandle(section);
    for (size_t i = 0; i <= split; ++i) {
      auto* host = base_ + kWindows[i].guest;
      if (i < replaced && kWindows[i].shared) UnmapViewOfFile(host);
      else VirtualFree(host, 0, MEM_RELEASE);
    }
    throw;
  }
  CloseHandle(section);
}

GuestMemory::~GuestMemory() {
  for (const auto& window : kWindows) {
    auto* host = base_ + window.guest;
    if (window.shared) UnmapViewOfFile(host);
    else VirtualFree(host, 0, MEM_RELEASE);
  }
}

std::span<uint8_t> GuestMemory::Commit(uint32_t address, size_t size) {
  if (!size || size > kSize - address) throw std::out_of_range("Guest memory range exceeds the 32-bit address space.");
  if (!IsPrivate(address, size)) throw std::out_of_range("Guest physical memory requires a physical allocation.");
  auto* host = base_ + address;
  if (!VirtualAlloc(host, size, MEM_COMMIT, PAGE_READWRITE))
    MemoryError("Commit guest memory");
  return {host, size};
}

void GuestMemory::Decommit(uint32_t address, size_t size) {
  if (!size || size > kSize - address) throw std::out_of_range("Invalid guest decommit range.");
  if (!IsPrivate(address, size)) throw std::out_of_range("Guest physical memory requires a physical free.");
  if (!VirtualFree(base_ + address, size, MEM_DECOMMIT))
    MemoryError("Decommit guest memory");
}

uint32_t GuestMemory::AllocatePhysical(uint32_t size, uint32_t min, uint32_t max, uint32_t alignment,
                                      PhysicalPage page, bool writable, uint32_t cacheHints) {
  if (!size || min > max || (alignment && !std::has_single_bit(alignment)) || (cacheHints & ~kCacheHints)) return 0;
  const auto& window = PhysicalWindow(page);
  const auto pageSize = static_cast<uint32_t>(page);
  const uint64_t bytes = (uint64_t(size) + pageSize - 1) & ~(uint64_t(pageSize) - 1);
  const uint64_t alignMask = uint64_t(std::max(alignment, pageSize)) - 1;
  const uint64_t low = std::max(min, window.physical);
  uint64_t high = std::min({uint64_t(max) + 1, uint64_t(kPhysicalAllocationEnd),
      uint64_t(window.physical) + window.size});
  auto after = physical_.lower_bound(static_cast<uint32_t>(high));
  while (high >= low && bytes <= high - low) {
    // The bounds describe physical offsets. Alignment applies to the returned guest alias.
    const auto offset = static_cast<uint32_t>(window.physical + ((high - bytes - window.physical) & ~alignMask));
    if (offset < low) break;
    if (after != physical_.begin()) {
      const auto previous = std::prev(after);
      if (previous->second.end > offset) {
        high = previous->first;
        after = previous;
        continue;
      }
    }
    const auto guest = window.guest + offset - window.physical;
    const auto end = offset + static_cast<uint32_t>(bytes);
    const DWORD protection = writable ? PAGE_READWRITE : PAGE_READONLY;
    const auto block = physical_.emplace_hint(after, offset, PhysicalBlock{end, guest});
    auto* raw = base_ + kLargePageAlias.guest + offset;
    if (!VirtualAlloc(raw, static_cast<size_t>(bytes), MEM_COMMIT, PAGE_READWRITE)) {
      const DWORD error = GetLastError();
      physical_.erase(block);
      if (error == ERROR_NOT_ENOUGH_MEMORY || error == ERROR_COMMITMENT_LIMIT) return 0;
      MemoryError("Commit shared guest physical memory", error);
    }
    if (ProtectPhysical(offset, end, PAGE_READWRITE)) {
      std::memset(raw, 0, static_cast<size_t>(bytes));
      if (writable || ProtectPhysical(offset, end, protection)) {
        std::fill(physical_cache_.begin() + offset / kSmallPage, physical_cache_.begin() + end / kSmallPage,
            static_cast<uint8_t>(cacheHints >> 8));
        return guest;
      }
    }
    const DWORD error = GetLastError();
    if (!ProtectPhysical(offset, end, PAGE_NOACCESS)) MemoryError("Roll back guest physical allocation");
    physical_.erase(block);
    MemoryError("Set guest physical memory protection", error);
  }
  return 0;
}

bool GuestMemory::FreePhysical(uint32_t address) {
  const auto offset = PhysicalOffset(address);
  if (!offset) return false;
  const auto block = physical_.find(*offset);
  if (block == physical_.end() || block->second.guest != address) return false;
  // Windows keeps committed section pages until the last view closes. Guard every alias on guest free.
  if (!ProtectPhysical(*offset, block->second.end, PAGE_NOACCESS)) MemoryError("Free guest physical memory");
  physical_.erase(block);
  return true;
}

bool GuestMemory::SetPhysicalProtection(uint32_t address, uint32_t size, uint32_t protection) {
  const auto offset = PhysicalOffset(address);
  if (!offset || !size) return false;
  const auto* block = FindPhysicalBlock(*offset);
  if (!block || size > block->end - *offset) return false;
  const auto pageSize = address >= kSmallPageAlias.guest ? uint32_t(PhysicalPage::Small) :
      address >= kHugePageAlias.guest ? uint32_t(PhysicalPage::Huge) :
      address >= kLargePageAlias.guest ? uint32_t(PhysicalPage::Large) : uint32_t(PhysicalPage::Small);
  const auto start = *offset & ~(pageSize - 1);
  const auto end = (*offset + size + pageSize - 1) & ~(pageSize - 1);
  if (FindPhysicalBlock(start) != block || end > block->end) return false;
  if (!ProtectPhysical(start, end, protection & ~kCacheHints)) MemoryError("Change guest physical memory protection");
  std::fill(physical_cache_.begin() + start / kSmallPage, physical_cache_.begin() + end / kSmallPage,
      static_cast<uint8_t>((protection & kCacheHints) >> 8));
  return true;
}

std::optional<uint32_t> GuestMemory::PhysicalAddress(uint32_t address) const {
  const auto offset = PhysicalOffset(address);
  if (!offset || !FindPhysicalBlock(*offset)) return std::nullopt;
  return offset;
}

std::span<uint8_t> GuestMemory::ViewPhysical(uint32_t address, size_t size) const {
  const auto* block = FindPhysicalBlock(address);
  if (!block || !size || size > block->end - address)
    throw std::out_of_range("Guest physical range exceeds a live allocation.");
  return View(kLargePageAlias.guest + address, size);
}

const GuestMemory::PhysicalBlock* GuestMemory::FindPhysicalBlock(uint32_t address) const {
  const auto next = physical_.upper_bound(address);
  if (next == physical_.begin()) return nullptr;
  const auto& block = std::prev(next)->second;
  return address < block.end ? &block : nullptr;
}

bool GuestMemory::ProtectPhysical(uint32_t start, uint32_t end, uint32_t protection) {
  struct Run { uint32_t guest, size, protection; };
  std::vector<Run> runs;
  for (const auto& window : kWindows) {
    if (!window.shared) continue;
    const auto low = std::max(start, window.physical);
    const auto high = std::min(end, window.physical + window.size);
    if (low >= high) continue;
    const auto guestStart = window.guest + low - window.physical;
    const auto guestEnd = uint64_t(guestStart) + high - low;
    for (uint64_t cursor = guestStart; cursor < guestEnd;) {
      const auto region = Query(static_cast<uint32_t>(cursor));
      const auto limit = std::min(guestEnd, region.end);
      if (region.state != MEM_COMMIT) {
        SetLastError(ERROR_INVALID_ADDRESS);
        return false;
      }
      if (region.protection != protection)
        runs.push_back({static_cast<uint32_t>(cursor), static_cast<uint32_t>(limit - cursor), region.protection});
      cursor = limit;
    }
  }
  for (size_t i = 0; i < runs.size(); ++i) {
    const auto& run = runs[i];
    DWORD previous;
    if (VirtualProtect(base_ + run.guest, run.size, protection, &previous)) continue;
    const DWORD error = GetLastError();
    while (i) {
      const auto& applied = runs[--i];
      if (!VirtualProtect(base_ + applied.guest, applied.size, applied.protection, &previous))
        MemoryError("Roll back guest alias protection");
    }
    SetLastError(error);
    return false;
  }
  return true;
}

GuestMemory::Region GuestMemory::Query(uint32_t address) const {
  MEMORY_BASIC_INFORMATION info{};
  if (!VirtualQuery(base_ + address, &info, sizeof(info)))
    MemoryError("Query guest memory");
  const auto start = reinterpret_cast<uintptr_t>(info.BaseAddress) - reinterpret_cast<uintptr_t>(base_);
  return {start, start + info.RegionSize, info.State, info.Protect};
}

uint32_t GuestMemory::QueryProtection(uint32_t address) const {
  const auto offset = PhysicalOffset(address);
  if (offset && !FindPhysicalBlock(*offset)) return 0;
  const auto region = Query(address);
  if (region.state != MEM_COMMIT) return 0;
  return region.protection | (offset ? uint32_t(physical_cache_[*offset / kSmallPage]) << 8 : 0);
}

std::span<uint8_t> GuestMemory::View(uint32_t address, size_t size) const {
  if (size > kSize - address) throw std::out_of_range("Guest access exceeds the 32-bit address space.");
  const auto end = uint64_t(address) + size;
  for (uint64_t cursor = address; cursor < end;) {
    const auto region = Query(static_cast<uint32_t>(cursor));
    if (region.state != MEM_COMMIT || (region.protection & (PAGE_NOACCESS | PAGE_GUARD)))
      throw std::out_of_range("Guest access points to uncommitted memory.");
    cursor = region.end;
  }
  return {base_ + address, size};
}

}  // namespace wrathfall::xenon
