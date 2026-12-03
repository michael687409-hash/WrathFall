#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "image.h"
#include "switch_scan.h"
#include "xex_patcher.h"

namespace {
namespace fs = std::filesystem;
using Bytes = std::vector<uint8_t>;

constexpr size_t kBaseBytes = 19644416;
constexpr size_t kUpdateBytes = 573440;
constexpr std::string_view kBaseHash = "C7E324A807A4407239B8FBFABE4377C0623889DAA772EADAC42C8B8F86782479";
constexpr std::string_view kUpdateHash = "918CDEE90389F27DEE0BFE1BDFD758BC52CC4148666DCAE1E35A1C0297F2005C";
constexpr uint32_t kTitleId = 0x43430817;
constexpr uint32_t kMediaId = 0x11DFADD6;

std::string Sha256(Bytes& bytes) {
  BCRYPT_ALG_HANDLE algorithm = nullptr;
  if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0)
    throw std::runtime_error("Could not open the SHA-256 provider.");
  std::array<uint8_t, 32> digest{};
  const auto status = BCryptHash(algorithm, nullptr, 0, bytes.data(), static_cast<ULONG>(bytes.size()),
                                digest.data(), static_cast<ULONG>(digest.size()));
  BCryptCloseAlgorithmProvider(algorithm, 0);
  if (status < 0) throw std::runtime_error("Could not hash the input file.");

  constexpr char digits[] = "0123456789ABCDEF";
  std::string hex;
  hex.reserve(digest.size() * 2);
  for (uint8_t byte : digest) {
    hex.push_back(digits[byte >> 4]);
    hex.push_back(digits[byte & 0xF]);
  }
  return hex;
}

Bytes ReadVerified(const fs::path& path, size_t size, std::string_view hash, std::string_view label) {
  std::ifstream input(path, std::ios::binary);
  if (!input || fs::file_size(path) != size)
    throw std::runtime_error("Unexpected file size for " + std::string(label) + '.');
  Bytes bytes(size);
  if (!input.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size())) ||
      input.peek() != std::char_traits<char>::eof() || Sha256(bytes) != hash)
    throw std::runtime_error("Hash mismatch for " + std::string(label) + '.');
  return bytes;
}

uint32_t ReadBigEndian(std::span<const uint8_t> bytes, size_t offset) {
  if (offset > bytes.size() || bytes.size() - offset < sizeof(uint32_t))
    throw std::runtime_error("Truncated XEX header.");
  return (uint32_t(bytes[offset]) << 24) | (uint32_t(bytes[offset + 1]) << 16) |
      (uint32_t(bytes[offset + 2]) << 8) | uint32_t(bytes[offset + 3]);
}

uint32_t VerifyXex(std::span<const uint8_t> bytes) {
  constexpr uint32_t kXex2 = 0x58455832;
  constexpr uint32_t kExecutionInfo = 0x00040006;
  constexpr size_t kHeaderSize = 24, kOptionalEntrySize = 8;
  if (ReadBigEndian(bytes, 0) != kXex2) throw std::runtime_error("Expected an XEX2 executable.");
  const size_t count = ReadBigEndian(bytes, 20);
  if (count > (bytes.size() - kHeaderSize) / kOptionalEntrySize)
    throw std::runtime_error("Invalid XEX optional header count.");
  for (size_t i = 0; i < count; ++i) {
    const size_t entry = kHeaderSize + i * kOptionalEntrySize;
    if (ReadBigEndian(bytes, entry) != kExecutionInfo) continue;
    const size_t info = ReadBigEndian(bytes, entry + 4);
    if (ReadBigEndian(bytes, info) != kMediaId || ReadBigEndian(bytes, info + 12) != kTitleId)
      throw std::runtime_error("XEX title or media ID does not match the supported WrathFall disc.");
    return ReadBigEndian(bytes, info + 4);
  }
  throw std::runtime_error("XEX execution information is missing.");
}

struct CounterBranches {
  size_t calls = 0;
  size_t jumps = 0;
  wrathfall::xenon::SwitchScanSummary classes;
};

CounterBranches WriteCounterBranches(const fs::path& path, const Image& image) {
  std::ofstream output(path);
  output.exceptions(std::ios::badbit | std::ios::failbit);
  output << "guest_address\tkind\tprevious_mtctr_register\n";
  CounterBranches counts;
  for (const auto& section : image.sections) {
    if (!(section.flags & SectionFlags_Code)) continue;
    if (section.base < image.base || section.base - image.base > image.size ||
        section.size > image.size - (section.base - image.base))
      throw std::runtime_error("XEX code section extends outside the loaded image.");

    const std::span<const uint8_t> code(section.data, section.size);
    uint32_t previous = 0;
    for (size_t offset = 0; offset + sizeof(uint32_t) <= code.size(); offset += sizeof(uint32_t)) {
      const uint32_t word = ReadBigEndian(code, offset);
      if ((word & 0xFC0007FE) == 0x4C000420) {
        const bool linked = (word & 1) != 0;
        ++(linked ? counts.calls : counts.jumps);
        output << "0x" << std::hex << std::uppercase << section.base + offset << std::dec
               << '\t' << (linked ? "indirect-call" : "indirect-branch") << '\t';
        if ((previous & 0xFC1FFFFF) == 0x7C0903A6) output << ((previous >> 21) & 31);
        output << '\n';
      }
      previous = word;
    }
  }
  output.close();
  return counts;
}

CounterBranches SavePrivateAnalysis(const fs::path& directory, const Bytes& bytes, const Image& image) {
  if (!directory.parent_path().empty()) fs::create_directories(directory.parent_path());
  if (!fs::create_directory(directory)) throw std::runtime_error("Use a fresh private output folder for the patched XEX.");
  const auto path = directory / "default-tu1.xex";
  const auto pending = directory / "default-tu1.xex.pending";
  const auto branches = directory / "counter-branches.tsv";
  try {
    std::ofstream output(pending, std::ios::binary);
    output.exceptions(std::ios::badbit | std::ios::failbit);
    output.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    output.close();
    auto counts = WriteCounterBranches(branches, image);
    counts.classes = wrathfall::xenon::ClassifyCounterBranches(image, directory);
    const auto& kinds = counts.classes;
    if (counts.jumps != kinds.switches + kinds.unbounded_inline_switches + kinds.byte_dispatches +
        kinds.indexed_callbacks + kinds.register_callbacks + kinds.fixed_offset + kinds.direct_targets + kinds.unresolved)
      throw std::runtime_error("Counter-branch classification did not cover every scanned site.");
    fs::rename(pending, path);
    return counts;
  } catch (...) {
    std::error_code ignored;
    fs::remove(pending, ignored);
    fs::remove(branches, ignored);
    fs::remove(directory / "branch-classification.tsv", ignored);
    fs::remove(directory / "xenon-switches.toml", ignored);
    fs::remove(directory / "inline-switches-review.toml", ignored);
    fs::remove(directory, ignored);
    throw;
  }
}
}  // namespace

int wmain(int argc, wchar_t** argv) {
  if (argc != 4) {
    std::cerr << "Usage: wrathfall_xenon_preflight <default.xex> <default.xexp> <private output folder>\n";
    return 2;
  }
  try {
    const auto base = ReadVerified(argv[1], kBaseBytes, kBaseHash, "base disc XEX");
    const auto update = ReadVerified(argv[2], kUpdateBytes, kUpdateHash, "TU1 patch");
    const auto base_version = VerifyXex(base);
    Bytes patched;
    const auto status = XexPatcher::apply(base.data(), base.size(), update.data(), update.size(), patched, false);
    if (status != XexPatcher::Result::Success)
      throw std::runtime_error("XenonRecomp's TU1 patcher failed with status " + std::to_string(int(status)) + '.');
    const auto version = VerifyXex(patched);
    if (version != 0x105 || base_version != 0x5)
      throw std::runtime_error("Expected title versions 0.0.0.5 and 0.0.1.5.");

    const Image image = Image::ParseImage(patched.data(), patched.size());
    const auto executable_sections = std::ranges::count_if(image.sections, [](const Section& section) {
      return (section.flags & SectionFlags_Code) != 0;
    });
    const bool has_entry = std::ranges::any_of(image.sections, [&](const Section& section) {
      return (section.flags & SectionFlags_Code) != 0 && image.entry_point >= section.base &&
          image.entry_point - section.base < section.size;
    });
    if (!image.data || !has_entry) throw std::runtime_error("The patched executable entry point is outside its code sections.");
    const auto branches = SavePrivateAnalysis(argv[3], patched, image);

    std::cout << std::hex << std::uppercase << "Title 0x" << kTitleId << ", media 0x" << kMediaId
              << "\nImage base 0x" << image.base << ", entry 0x" << image.entry_point << std::dec
              << "\nVerified TU1 version 0.0.1.5\nExecutable sections " << executable_sections
              << "\nNamed function imports recognized by XenonUtils " << image.symbols.size()
              << "\nCounter-register calls " << branches.calls << "\nUnlinked counter-register branches " << branches.jumps
              << "\nBounds-checked compiler switches " << branches.classes.switches
              << "\nInline compiler switches with unverified selector bounds " << branches.classes.unbounded_inline_switches
              << "\nByte-indexed dispatch tables " << branches.classes.byte_dispatches
              << "\nIndexed callback loads " << branches.classes.indexed_callbacks
              << "\nRegister callbacks " << branches.classes.register_callbacks
              << "\nFixed-offset indirect loads " << branches.classes.fixed_offset
              << "\nDirect code targets " << branches.classes.direct_targets
              << "\nUnresolved counter-register branches " << branches.classes.unresolved << '\n';
    for (const auto& symbol : image.symbols) std::cout << "  " << symbol.name << '\n';
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
