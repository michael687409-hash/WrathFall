#define PPC_CONFIG_H_INCLUDED
#define PPC_IMAGE_BASE 0x82000000ull
#define PPC_IMAGE_SIZE 0x10000ull
#define PPC_CODE_BASE 0x82000440ull

#include "ppc_context.h"
#include "guest_memory.h"

#include <algorithm>
#include <array>
#include <iostream>
#include <stdexcept>

namespace {
PPC_FUNC(ReadGuestRegister) { ctx.r3.u64 = PPC_LOAD_U32(ctx.r3.u32); }

void Expect(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}

void CheckPhysicalMemory(wrathfall::xenon::GuestMemory& guest) {
  using Page = wrathfall::xenon::GuestMemory::PhysicalPage;
  auto* base = guest.base();
  const auto small = guest.AllocatePhysical(0x12C0, 0x10000, 0x20FFF, 0x10000, Page::Small, true);
  Expect(small == 0xE0010000, "4 KiB allocation did not honor the range and guest alignment.");
  constexpr uint32_t alias64k = 0xA0011000, alias16m = 0xC0011000, aliasGpu = 0x7F011000;
  for (const auto address : {small, alias64k, alias16m, aliasGpu}) {
    Expect(guest.PhysicalAddress(address) == 0x11000u &&
               guest.PhysicalAddress(address + 0x1FFF) == 0x12FFFu &&
               !guest.PhysicalAddress(address + 0x2000),
           "Physical address lookup ignored the alias offset or allocation bounds.");
  }
  Expect(!guest.PhysicalAddress(0x80010000) && !guest.PhysicalAddress(0xFFD00000),
         "A private virtual address produced a physical offset.");
  PPC_STORE_U32(small + 0x1000, 0x789ABCDE);
  const auto physicalView = guest.ViewPhysical(0x11000, 0x2000);
  Expect(physicalView.data() == base + alias64k && physicalView[0x1000] == 0x78,
         "Physical range view did not read the shared backing.");
  bool bounded = false;
  try {
    (void)guest.ViewPhysical(0x11000, 0x2001);
  } catch (const std::out_of_range&) {
    bounded = true;
  }
  Expect(bounded, "Physical range view accepted a span beyond the allocation.");
  Expect(PPC_LOAD_U32(alias64k + 0x1000) == 0x789ABCDE &&
             PPC_LOAD_U32(alias16m + 0x1000) == 0x789ABCDE &&
             PPC_LOAD_U32(aliasGpu + 0x1000) == 0x789ABCDE,
         "Physical aliases did not share the second page of the allocation.");
  PPC_STORE_U16(aliasGpu, 0x3456);
  Expect(PPC_LOAD_U16(small) == 0x3456, "GPU alias writes did not reach the 4 KiB alias.");
  Expect(!guest.AllocatePhysical(0x10000, 0x10000, 0x1FFFF, 0, Page::Large, true),
         "A 64 KiB allocation overlapped a live 4 KiB allocation.");
  const auto gap = guest.AllocatePhysical(0x1000, 0x10000, 0x12FFF, 0, Page::Small, true);
  Expect(gap == 0xE000F000 && guest.FreePhysical(gap),
         "The allocator failed to find the free page below a live allocation.");
  Expect(!guest.AllocatePhysical(0x1001, 0x10000, 0x10FFF, 0, Page::Small, true),
         "The allocator ignored rounded size when enforcing the physical range.");
  Expect(!guest.AllocatePhysical(1, 0, UINT32_MAX, 24, Page::Small, true),
         "The allocator accepted a non-power-of-two alignment.");
  Expect(!guest.FreePhysical(small + 0x1000) && !guest.FreePhysical(alias64k),
         "A non-base guest pointer was accepted for free.");
  Expect(guest.FreePhysical(small) && !guest.FreePhysical(small), "Physical free failed or allowed a double free.");
  for (const auto address : {small, alias64k, alias16m, aliasGpu}) {
    Expect(!guest.PhysicalAddress(address), "A released allocation still had a physical address.");
    bool inaccessible = false;
    try {
      (void)guest.View(address, 1);
    } catch (const std::out_of_range&) {
      inaccessible = true;
    }
    Expect(inaccessible, "A freed physical alias remained accessible.");
  }
  const auto large = guest.AllocatePhysical(1, 0x10000, 0x1FFFF, 0, Page::Large, false);
  Expect(large == 0xA0010000, "The allocator did not reuse the released range for a 64 KiB page.");
  Expect(PPC_LOAD_U16(small) == 0 && PPC_LOAD_U32(small + 0x1000) == 0,
         "Reused physical memory retained data.");
  Expect(guest.Query(large).protection == 0x2 && guest.Query(small).protection == 0x2,
         "Read-only protection was not applied across aliases.");
  Expect(guest.SetPhysicalProtection(small + 1, 1, 0x404) &&
             guest.Query(large).protection == 0x2 && guest.Query(aliasGpu - 0x1000).protection == 0x2 &&
             guest.Query(large + 0x1000).protection == 0x4 && guest.Query(aliasGpu).protection == 0x4,
         "Changing a subrange did not preserve protection on the other physical pages.");
  Expect(guest.QueryProtection(large) == 0x2 && guest.QueryProtection(small) == 0x404 &&
             guest.QueryProtection(large + 0x1000) == 0x404 && guest.QueryProtection(aliasGpu) == 0x404,
         "Guest cache hints were not retained across physical aliases.");
  PPC_STORE_U32(small, 0x789ABCDE);
  Expect(PPC_LOAD_U32(large + 0x1000) == 0x789ABCDE &&
             !guest.SetPhysicalProtection(large + 0xFFFF, 2, 0x4),
         "Changing protection lost alias coherence or crossed an allocation boundary.");
  Expect(guest.FreePhysical(large), "Could not free the 64 KiB allocation.");
  const auto low = guest.AllocatePhysical(1, 0, 0xFFFF, 0, Page::Large, true, 0x200);
  Expect(low == 0xA0000000 && guest.PhysicalAddress(low) == 0u &&
             guest.QueryProtection(0x7F000000) == 0x204 && guest.FreePhysical(low) && !guest.QueryProtection(low),
         "Physical address zero was confused with an unmapped address.");
  const auto huge = guest.AllocatePhysical(1, 0x1000000, 0x1FFFFFF, 0, Page::Huge, true);
  Expect(huge == 0xC1000000, "The allocator returned the wrong address for a 16 MiB page.");
  PPC_STORE_U32(huge + 0xFFFFFC, 0xABCD1234);
  Expect(PPC_LOAD_U32(0xA1FFFFFC) == 0xABCD1234 && guest.FreePhysical(huge),
         "The last word of the 16 MiB page did not alias correctly.");
}
}

int main() {
  wrathfall::xenon::GuestMemory guest;
  uint8_t* base = guest.base();
  constexpr uint32_t data = 0x80010000;
  auto memory = guest.Commit(data, 16);
  PPC_STORE_U8(data, 0x12);
  PPC_STORE_U16(data + 2, 0x3456);
  PPC_STORE_U32(data + 4, 0x789ABCDE);
  PPC_STORE_U64(data + 8, 0x800000007FC12345ull);
  constexpr std::array<uint8_t, 16> expected{
      0x12, 0, 0x34, 0x56, 0x78, 0x9A, 0xBC, 0xDE,
      0x80, 0, 0, 0, 0x7F, 0xC1, 0x23, 0x45};
  if (!std::equal(expected.begin(), expected.end(), memory.begin()) ||
      PPC_LOAD_U8(data) != 0x12 || PPC_LOAD_U16(data + 2) != 0x3456 ||
      PPC_LOAD_U32(data + 4) != 0x789ABCDE || PPC_LOAD_U64(data + 8) != 0x800000007FC12345ull) return 1;

  constexpr uint32_t address = PPC_CODE_BASE + 4;
  constexpr uint32_t table_entry = PPC_IMAGE_BASE + PPC_IMAGE_SIZE + 8;
  PPCFunc* target = ReadGuestRegister;
  std::memcpy(guest.Commit(table_entry, sizeof(target)).data(), &target, sizeof(target));
  PPCContext ctx{};
  ctx.r3.u64 = data + 4;
  PPC_CALL_INDIRECT_FUNC(address);
  if (ctx.r3.u64 != 0x789ABCDE) return 2;

  guest.Commit(0xFFFFFFFF, 1).front() = 0xAB;
  if (PPC_LOAD_U8(0xFFFFFFFF) != 0xAB) return 3;
  try {
    guest.Commit(0xFFFFFFFF, 2);
    return 4;
  } catch (const std::out_of_range&) {
  }
  constexpr uint32_t block = 0x60000000;
  std::ranges::fill(guest.Commit(block, 0x2000), 0x35);
  if (guest.View(block + 0xFFF, 2).back() != 0x35) return 5;
  guest.Decommit(block + 0x1000, 0x1000);
  try {
    (void)guest.View(block + 0xFFF, 2);
    return 6;
  } catch (const std::out_of_range&) {
  }
  if (guest.Commit(block + 0x1000, 0x1000).front() || guest.View(block, 1).front() != 0x35)
    return 7;
  try {
    CheckPhysicalMemory(guest);
  } catch (const std::exception& error) {
    std::cerr << "Physical guest memory check failed: " << error.what() << '\n';
    return 8;
  }
  std::cout << "PASS sparse 32-bit guest space, big-endian loads and stores, and XenonRecomp indirect dispatch.\n";
  std::cout << "PASS guest physical allocation bounds, alignment, address translation, alias protection, and reuse.\n";
}
