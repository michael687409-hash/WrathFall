#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <vector>

namespace wrathfall::xenon {

// XenonRecomp uses a single host base plus a 32-bit guest virtual address.
class GuestMemory {
 public:
  GuestMemory();
  ~GuestMemory();

  GuestMemory(const GuestMemory&) = delete;
  GuestMemory& operator=(const GuestMemory&) = delete;

  uint8_t* base() const { return base_; }
  std::span<uint8_t> Commit(uint32_t address, size_t size);
  void Decommit(uint32_t address, size_t size);
  std::span<uint8_t> View(uint32_t address, size_t size) const;

  enum class PhysicalPage : uint32_t { Small = 0x1000, Large = 0x10000, Huge = 0x1000000 };
  static constexpr uint32_t kCacheHints = 0x600;
  uint32_t AllocatePhysical(uint32_t size, uint32_t min, uint32_t max, uint32_t alignment,
                            PhysicalPage page, bool writable, uint32_t cacheHints = 0);
  bool FreePhysical(uint32_t address);
  bool SetPhysicalProtection(uint32_t address, uint32_t size, uint32_t protection);
  std::optional<uint32_t> PhysicalAddress(uint32_t address) const;
  std::span<uint8_t> ViewPhysical(uint32_t address, size_t size) const;

  struct Region {
    uint64_t start;
    uint64_t end;
    uint32_t state;
    uint32_t protection;
  };
  Region Query(uint32_t address) const;
  uint32_t QueryProtection(uint32_t address) const;

 private:
  struct PhysicalBlock {
    uint32_t end;
    uint32_t guest;
  };
  const PhysicalBlock* FindPhysicalBlock(uint32_t address) const;
  bool ProtectPhysical(uint32_t start, uint32_t end, uint32_t protection);

  static constexpr uint64_t kSize = 0x100000000ull;
  uint8_t* base_ = nullptr;
  std::map<uint32_t, PhysicalBlock> physical_;
  std::vector<uint8_t> physical_cache_;
};

}  // namespace wrathfall::xenon
