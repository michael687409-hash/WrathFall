#include "switch_scan.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "disasm.h"
#include "image.h"

namespace wrathfall::xenon {
namespace {

constexpr uint32_t kBctr = 0x4E800420;
constexpr uint32_t kNop = 0x60000000;

uint32_t Word(const uint8_t* data) {
  return (uint32_t(data[0]) << 24) | (uint32_t(data[1]) << 16) | (uint32_t(data[2]) << 8) | data[3];
}

uint32_t Opcode(uint32_t word) { return word >> 26; }
uint32_t RegA(uint32_t word) { return (word >> 16) & 31; }
uint32_t RegB(uint32_t word) { return (word >> 11) & 31; }
uint32_t RegT(uint32_t word) { return (word >> 21) & 31; }
uint32_t ExtendedOpcode(uint32_t word) { return (word >> 1) & 1023; }
bool IsMtctr(uint32_t word) { return (word & 0xFC1FFFFF) == 0x7C0903A6; }
bool IsMove(uint32_t word) { return Opcode(word) == 31 && ExtendedOpcode(word) == 444 && RegT(word) == RegB(word); }
bool IsStore(uint32_t word) {
  const auto op = Opcode(word);
  return op == 36 || op == 38 || op == 44 || op == 52 || op == 54 ||
      (op == 62 && !(word & 3)) || (op == 31 && ExtendedOpcode(word) == 151);
}

// Register effects for instructions known to leave the condition register intact.
constexpr uint32_t kNoWrite = 32;
std::optional<uint32_t> GprWrite(uint32_t word) {
  if (word == kNop || IsStore(word) || Opcode(word) == 48 || Opcode(word) == 50) return kNoWrite;
  switch (Opcode(word)) {
    case 7: case 14: case 15: case 32: case 34: case 40: return RegT(word);
    case 24: case 25: return RegA(word);
    case 21: if (!(word & 1)) return RegA(word); break;
    case 31:
      if (word & 1) break;
      switch (ExtendedOpcode(word)) {
        case 23: case 87: case 279: case 266: return RegT(word);
        case 26: case 444: return RegA(word);
      }
      break;
  }
  return {};
}

const Section* Region(const Image& image, uint32_t address, uint32_t size) {
  if (address < image.base || address - image.base > image.size ||
      size > image.size - (address - image.base)) return nullptr;
  auto upper = image.sections.upper_bound(address);
  if (upper == image.sections.begin()) return nullptr;
  const auto& region = *std::prev(upper);
  const auto offset = address - region.base;
  return offset < region.size && size <= region.size - offset ? &region : nullptr;
}

uint32_t ImageWord(const Image& image, uint32_t address) {
  const auto* section = Region(image, address, 4);
  return section ? Word(section->data + (address - section->base)) : 0;
}

bool Instructions(const Image& image, uint32_t start, std::initializer_list<uint32_t> words) {
  for (const auto word : words) {
    if (ImageWord(image, start) != word) return false;
    start += 4;
  }
  return true;
}

using Edge = std::pair<uint32_t, uint32_t>; // Target, source.

bool InRange(uint32_t pc, uint32_t first, uint32_t last) { return pc >= first && pc <= last; }

bool SelectorPath(uint32_t target) {
  return InRange(target, 0x826EA4A0, 0x826EA4C0) ||
      target == 0x826EA8A0 || InRange(target, 0x826EA928, 0x826EA92C) ||
      InRange(target, 0x826EAA7C, 0x826EAA84) || target == 0x826EB044 ||
      InRange(target, 0x828B6FC4, 0x828B7110) || InRange(target, 0x828B8648, 0x828B864C);
}

struct References {
  std::vector<Edge> branches;
  std::vector<uint32_t> selector_pointers;
};

References ScanReferences(const Image& image) {
  References refs;
  for (const auto& section : image.sections) {
    // The .pdata start addresses describe functions and never dispatch to them.
    if (section.name == ".pdata" || section.base < image.base || section.base - image.base >= image.size) continue;
    const auto size = std::min<size_t>(section.size, image.size - (section.base - image.base));
    const bool code = (section.flags & SectionFlags_Code) != 0;
    for (size_t offset = 0; offset + 4 <= size; offset += 4) {
      const auto pc = static_cast<uint32_t>(section.base + offset);
      const auto word = Word(section.data + offset);
      if (!(word & 3) && SelectorPath(word)) refs.selector_pointers.push_back(word);
      if (!code) continue;
      const auto op = Opcode(word);
      if (op == 16 || op == 18) {
        const int32_t displacement = op == 16 ? int16_t(word & 0xFFFC) :
            (static_cast<int32_t>(word << 6) >> 6) & ~3;
        const uint32_t target = ((word & 2) ? 0 : pc) + displacement;
        refs.branches.emplace_back(target, pc);
      }
      if (op != 15 || RegA(word)) continue;
      const uint32_t high = (word & 0xFFFF) << 16;
      const auto reg = RegT(word);
      // Look for the usual high/low pairs that materialize an address.
      for (size_t next = offset + 4; next <= offset + 32 && next + 4 <= size; next += 4) {
        const auto low = Word(section.data + next);
        const auto low_op = Opcode(low);
        if (RegA(low) != reg || (low_op != 14 && (low_op != 24 || RegT(low) != reg))) continue;
        const uint32_t target = low_op == 14 ? high + int16_t(low & 0xFFFF) : high | (low & 0xFFFF);
        if (!(target & 3) && SelectorPath(target)) refs.selector_pointers.push_back(target);
      }
    }
  }
  std::ranges::sort(refs.branches);
  return refs;
}

bool Incoming(const References& refs, uint32_t first, uint32_t last,
              std::initializer_list<Edge> expected = {}) {
  const auto begin = std::ranges::lower_bound(refs.branches, Edge{first, 0});
  const auto end = std::ranges::upper_bound(refs.branches, Edge{last, UINT32_MAX});
  return std::equal(begin, end, expected.begin(), expected.end());
}

std::string_view VerifyInlineBounds(const Image& image, const References& refs,
                                    uint32_t pc, uint32_t selector, uint32_t entries) {
  const auto has_pointer = [&](uint32_t first, uint32_t last) {
    return std::ranges::any_of(refs.selector_pointers,
        [&](uint32_t target) { return InRange(target, first, last); });
  };
  if (pc == 0x826EA4C0 && selector == 3 && entries == 10 &&
      Instructions(image, 0x826EA4A0, {0x7D8802A6, 0x9181FFF8, 0x9421FFA0, 0x3D80826F,
                                      0x5460103A, 0x398CA4C4, 0x7C0C002E, 0x7C0903A6}) &&
      Instructions(image, 0x826EA89C, {0x38600000, 0x4BFFFC01}) && // li r3,0; bl
      Instructions(image, 0x826EA924, {0x2B030009, 0x41990010, 0x4BFFFB75}) && // cmplwi r3,9; bgt away; bl
      Instructions(image, 0x826EAA78, {0x2B1E0009, 0x4199000C, 0x7FC3F378, 0x4BFFFA1D}) &&
      Instructions(image, 0x826EB040, {0x38600000, 0x4BFFF45D}) &&
      Incoming(refs, 0x826EA4A0, pc, {{0x826EA4A0, 0x826EA8A0}, {0x826EA4A0, 0x826EA92C},
                                    {0x826EA4A0, 0x826EAA84}, {0x826EA4A0, 0x826EB044}}) &&
      Incoming(refs, 0x826EA8A0, 0x826EA8A0) && Incoming(refs, 0x826EA928, 0x826EA92C) &&
      Incoming(refs, 0x826EAA7C, 0x826EAA84) && Incoming(refs, 0x826EB044, 0x826EB044) &&
      !has_pointer(0x826EA4A0, 0x826EB044)) {
    return "r3=0 at 0x826EA8A0 and 0x826EB044; u32(r3)<=9 before 0x826EA92C and 0x826EAA84";
  }
  if (pc == 0x828B7110 && selector == 17 && entries == 29 &&
      Instructions(image, 0x828B6FC0, {0x823D0000}) && // lwz r17,0(r29)
      Instructions(image, 0x828B6FCC, {0x2B11001C}) && // cmplwi r17,28
      Instructions(image, 0x828B6FE8, {0x41991668}) && // bgt to exit
      Instructions(image, 0x828B8644, {0x823D0000, 0x2B11001C, 0x4099EAB0}) && // reload, compare, ble to dispatch
      Incoming(refs, 0x828B6FC4, pc, {{0x828B70FC, 0x828B864C}}) &&
      Incoming(refs, 0x828B8648, 0x828B864C) &&
      !has_pointer(0x828B6FC4, pc) && !has_pointer(0x828B8648, 0x828B864C)) {
    for (uint32_t at = 0x828B6FC4; at <= pc - 8; at += 4) {
      if (at == 0x828B6FCC || at == 0x828B6FE8) continue;
      const auto write = GprWrite(ImageWord(image, at));
      if (!write || *write == selector) return {};
    }
    return "u32(r17)<=28 on initial path at 0x828B6FE8 and loop backedge at 0x828B864C";
  }
  return {};
}

bool CodeAddress(const Image& image, uint32_t address) {
  if (address & 3) return false;
  const auto* section = Region(image, address, 4);
  if (!section || !(section->flags & SectionFlags_Code)) return false;
  ppc_insn decoded{};
  ppc::Disassemble(section->data + (address - section->base), address, decoded);
  return decoded.opcode != nullptr;
}

struct Window {
  uint32_t pc;
  const Section& section;
  uint32_t size;

  uint32_t Address(uint32_t back) const { return pc - 4 * back; }
  uint32_t At(uint32_t back) const { return Word(section.data + (Address(back) - section.base)); }
};

enum class Kind { Unknown, Constant, Index, Table, FixedLoad };

struct Value {
  Kind kind = Kind::Unknown;
  uint32_t constant = 0;
  uint32_t scale = 1;
  uint32_t index = 0;
  uint32_t width = 0;
  uint32_t table = 0;
  uint32_t base = 0;
};

Value Constant(uint32_t constant) { return {Kind::Constant, constant}; }
Value Index(uint32_t reg) { return {Kind::Index, 0, 1, reg}; }

Value Add(Value lhs, Value rhs) {
  if (rhs.kind != Kind::Constant) std::swap(lhs, rhs);
  if (rhs.kind != Kind::Constant) return {};
  if (lhs.kind == Kind::Constant) lhs.constant += rhs.constant;
  else if (lhs.kind == Kind::Table) lhs.base += rhs.constant;
  else if (rhs.constant != 0) return {};
  return lhs;
}

Value LoadTable(Value lhs, Value rhs, uint32_t width) {
  if (lhs.kind != Kind::Constant) std::swap(lhs, rhs);
  if (lhs.kind != Kind::Constant || rhs.kind != Kind::Index || rhs.scale != width) return {};
  return {Kind::Table, 0, 1, rhs.index, width, lhs.constant};
}

using Registers = std::array<Value, 32>;

// Only track straight-line address arithmetic and the loads used by observed TU1 patterns.
// Stop at unfamiliar instructions so they cannot silently invalidate selector provenance.
bool Step(Registers& regs, uint32_t word, bool byte_dispatch) {
  if (word == kNop || IsStore(word)) return true;
  const auto t = RegT(word), a = RegA(word), b = RegB(word);
  const int32_t imm = static_cast<int16_t>(word & 0xFFFF);
  switch (Opcode(word)) {
    case 14: regs[t] = Add(a == 0 ? Constant(0) : regs[a], Constant(uint32_t(imm))); return true;
    case 15: regs[t] = Add(a == 0 ? Constant(0) : regs[a], Constant(uint32_t(imm) << 16)); return true;
    case 24: regs[a] = regs[t].kind == Kind::Constant ? Constant(regs[t].constant | (word & 0xFFFF)) : Value{}; return true;
    case 32: regs[t] = {Kind::FixedLoad, static_cast<uint32_t>(imm)}; return true;
    case 34: regs[t] = byte_dispatch ? Index(t) : Value{}; return true;
    case 21: {
      const uint32_t shift = b, begin = (word >> 6) & 31, end = (word >> 1) & 31;
      auto value = regs[t];
      if (shift <= 2 && begin == 0 && (end == 31 - shift || end == 31) &&
          (value.kind == Kind::Index || (value.kind == Kind::Table && !value.base && (shift == 0 || value.width <= 2)))) {
        value.scale <<= shift;
        regs[a] = value;
      } else {
        regs[a] = {};
      }
      return true;
    }
    case 31:
      switch (ExtendedOpcode(word)) {
        case 23: regs[t] = LoadTable(a == 0 ? Constant(0) : regs[a], regs[b], 4); return true;
        case 87: regs[t] = LoadTable(a == 0 ? Constant(0) : regs[a], regs[b], 1); return true;
        case 279: regs[t] = LoadTable(a == 0 ? Constant(0) : regs[a], regs[b], 2); return true;
        case 266: regs[t] = Add(regs[a], regs[b]); return true;
        case 444:
          if (IsMove(word)) { regs[a] = regs[t]; return true; }
          return false;
        default: return false;
      }
    default: return false;
  }
}

struct Guard {
  uint32_t branch;
  uint32_t entries;
  uint32_t default_pc;
  Registers registers;
};

std::optional<Guard> FindGuard(const Image& image, const Window& code) {
  for (uint32_t back = 2; back <= code.size; ++back) {
    const auto branch = code.At(back);
    // The fallthrough of bgt or bgtlr is bounded by the preceding unsigned word compare.
    const auto bit = RegA(branch);
    const bool return_guard = Opcode(branch) == 19 && ExtendedOpcode(branch) == 16 && !(branch & 1);
    const bool relative_guard = Opcode(branch) == 16 && !(branch & 3);
    if ((return_guard || relative_guard) && RegT(branch) == 12 && (bit & 3) == 1) {
      uint32_t cmp = back + 1;
      std::array<bool, 33> written{};
      while (cmp <= code.size && Opcode(code.At(cmp)) != 10) {
        const auto write = GprWrite(code.At(cmp++));
        if (!write) return {};
        written[*write] = true;
      }
      if (cmp > code.size) return {};
      const auto compare = code.At(cmp);
      if (Opcode(compare) != 10 || (compare & 0x00200000) || ((compare >> 23) & 7) != (bit >> 2)) return {};
      const uint32_t entries = (compare & 0xFFFF) + 1;
      const uint32_t fallback = return_guard ? 0 : code.Address(back) + static_cast<int16_t>(branch & 0xFFFC);
      if (entries < 2 || entries > 1024 || (!return_guard && (!CodeAddress(image, fallback) ||
          (fallback > code.Address(back) && fallback <= code.pc)))) return {};

      const auto selector = RegA(compare);
      if (written[selector]) return {};
      Guard guard{back, entries, fallback, {}};
      guard.registers[selector] = Index(selector);
      // MSVC may compare one register and index with a second, unchanged copy.
      for (uint32_t previous = cmp + 1; previous <= code.size && previous <= cmp + 8; ++previous) {
        const auto instruction = code.At(previous);
        const auto write = GprWrite(instruction);
        if (!write) break;
        if (IsMove(instruction)) {
          const auto source = RegT(instruction), destination = RegA(instruction);
          if (source == selector && !written[destination]) guard.registers[destination] = Index(destination);
          if (destination == selector && !written[source]) guard.registers[source] = Index(source);
        }
        if (*write == selector) break;
        written[*write] = true;
      }
      return guard;
    }
    if (Opcode(branch) == 16 || Opcode(branch) == 18 || Opcode(branch) == 19) break;
  }
  return {};
}

std::optional<Value> Trace(const Window& code, uint32_t first, Registers& regs, bool byte_dispatch) {
  if (code.At(0) != kBctr || !IsMtctr(code.At(1))) return {};
  for (uint32_t back = first; back >= 2; --back) {
    if (!Step(regs, code.At(back), byte_dispatch)) return {};
  }
  return regs[RegT(code.At(1))];
}

std::vector<uint32_t> ReadTargets(const Image& image, const Value& value, uint32_t entries) {
  const auto* data = Region(image, value.table, entries * value.width);
  if (!data || (value.table % value.width)) return {};
  const auto* first = data->data + (value.table - data->base);
  std::vector<uint32_t> labels;
  labels.reserve(entries);
  for (uint32_t index = 0; index < entries; ++index) {
    uint32_t entry = 0;
    for (uint32_t byte = 0; byte < value.width; ++byte) entry = (entry << 8) | *first++;
    const uint32_t target = value.base + entry * value.scale;
    if (!CodeAddress(image, target) || (target >= value.table && target - value.table < entries * value.width)) return {};
    labels.push_back(target);
  }
  if (std::ranges::all_of(labels, [&](uint32_t address) { return address == labels.front(); })) return {};
  return labels;
}

std::vector<uint32_t> ReadInlineTargets(const Image& image, const Window& code, const Value& value) {
  if (value.table != code.pc + 4 || value.width != 4 || value.base != 0 || value.scale != 1) return {};
  uint32_t boundary = 0;
  for (uint32_t entry = 0; entry < 1024; ++entry) {
    const uint32_t cell = value.table + entry * 4;
    if (cell == boundary) return entry >= 2 ? ReadTargets(image, value, entry) : std::vector<uint32_t>{};
    if (Region(image, cell, 4) != &code.section) return {};
    const uint32_t label = Word(code.section.data + (cell - code.section.base));
    if (label <= cell || Region(image, label, 4) != &code.section || !CodeAddress(image, label)) return {};
    if (!boundary || label < boundary) boundary = label;
  }
  return {};
}

bool FixedOffsetSource(const Window& code) {
  if (code.At(0) != kBctr) return false;
  uint32_t at = 1;
  for (; at <= std::min(8u, code.size) && !IsMtctr(code.At(at)); ++at) {
    if (!GprWrite(code.At(at))) return false;
  }
  if (at > std::min(8u, code.size)) return false;

  uint32_t reg = RegT(code.At(at));
  for (uint32_t previous = at + 1; previous <= code.size; ++previous) {
    const auto word = code.At(previous);
    if (Opcode(word) == 32 && RegT(word) == reg) return true;
    const bool rotate_zero = Opcode(word) == 21 && (word & 0xFFFE) == 62;
    if ((IsMove(word) || rotate_zero) && RegA(word) == reg) {
      reg = RegT(word);
      continue;
    }
    const auto write = GprWrite(word);
    if (!write || *write == reg) return false;
  }
  return false;
}

std::optional<uint32_t> CallbackWrite(uint32_t word) {
  const auto op = Opcode(word);
  if (op == 10 || op == 11 || op == 59 || op == 63) return kNoWrite;
  if (op == 58 && !(word & 3)) return RegT(word);
  if (op == 30 || (op == 31 && ExtendedOpcode(word) == 124)) return RegA(word);
  return GprWrite(word);
}

bool CallbackFallthrough(const Window& code, uint32_t at) {
  const auto word = code.At(at);
  if (CallbackWrite(word)) return true;
  const auto bo = RegT(word);
  if ((bo & 20) != 4 || (word & 1)) return false; // Conditional branch that does not decrement CTR.
  if (Opcode(word) == 19) return ExtendedOpcode(word) == 16; // Branch to LR on the other path.
  return Opcode(word) == 16 && !(word & 2) &&
      code.Address(at) + int16_t(word & 0xFFFC) > code.pc;
}

struct Match {
  std::string_view kind = "unresolved";
  Value target{};
  uint32_t selector = 0;
  uint32_t default_pc = 0;
  std::vector<uint32_t> labels;
  uint32_t entries = 0;
  std::string_view evidence;
  uint32_t source_pc = 0;
};

Match Callback(std::string_view kind, uint32_t source, std::string_view evidence = {}) {
  Match result{kind};
  result.evidence = evidence;
  result.source_pc = source;
  return result;
}

Match FindCallback(const Image& image, const References& refs, const Window& code) {
  // These blocks have split control flow. Check their actual incoming edges rather
  // than walking backward across an unrelated return or indirect branch.
  if (code.pc == 0x8243F028 &&
      Instructions(image, 0x8243F010, {0x812A03D0, 0x7D2903A6, 0x409A000C, 0xA08B0056,
                                      kBctr, 0xA08B0054, kBctr}) &&
      Incoming(refs, 0x8243F014, code.pc, {{0x8243F024, 0x8243F018}}))
    return Callback("fixed-offset-load", 0x8243F010, "both arms use the same CTR value");
  if (code.pc == 0x828C5B1C &&
      Instructions(image, 0x828C5B04, {0x81630000, 0x2B0B0000, 0x409A000C, 0x38600000,
                                      0x4E800020, 0x7D6903A6, kBctr}) &&
      Incoming(refs, 0x828C5B08, code.pc, {{0x828C5B10, 0x828C5B00}, {0x828C5B18, 0x828C5B0C}}))
    return Callback("fixed-offset-load", 0x828C5B04, "null path returns before mtctr");
  if (code.pc == 0x82CA39D0 &&
      Instructions(image, 0x82CA3938, {0x7D29402E, 0x2B090000, 0x4D9A0020}) &&
      Instructions(image, 0x82CA39CC, {0x7D2903A6, kBctr}) &&
      Incoming(refs, 0x82CA393C, code.pc,
          {{0x82CA395C, 0x82CA3948}, {0x82CA3998, 0x82CA3958}, {0x82CA3998, 0x82CA3968},
           {0x82CA3998, 0x82CA3978}, {0x82CA39CC, 0x82CA3950}, {0x82CA39CC, 0x82CA3960},
           {0x82CA39CC, 0x82CA399C}, {0x82CA39CC, 0x82CA39AC}})) {
    for (uint32_t at = 0x82CA3944; at < 0x82CA39CC; at += 4) {
      const auto word = ImageWord(image, at);
      if (word == kBctr || (Opcode(word) == 16 && !(word & 3)) ||
          ((word & 0xFC00FFFF) == 0x4C000020) || IsMtctr(word)) continue;
      const auto write = CallbackWrite(word);
      if (!write || *write == 9) return {};
    }
    return Callback("indexed-callback", 0x82CA3938, "indexed load through caller-supplied r8");
  }
  if (code.pc == 0x82B58F8C &&
      Instructions(image, 0x82B58F80, {0x4E800020, 0x7C8903A6, 0x7CAC2B78, kBctr}) &&
      Incoming(refs, 0x82B58F88, code.pc))
    return Callback("register-callback", 0x82B58F84, "CTR comes from incoming r4");
  if (code.pc == 0x82D643C0 &&
      Instructions(image, 0x82D643B0, {0x2F030000, 0x4C9A0020, 0x7CA32B78, 0x7C8903A6, kBctr}) &&
      Incoming(refs, 0x82D643B4, code.pc))
    return Callback("register-callback", 0x82D643BC, "CTR comes from incoming r4");

  uint32_t at = 1;
  for (; at <= code.size && !IsMtctr(code.At(at)); ++at) {
    if (!CallbackFallthrough(code, at)) return {};
  }
  if (at > code.size) return {};

  auto reg = RegT(code.At(at));
  for (uint32_t previous = at + 1; previous <= code.size; ++previous) {
    const auto word = code.At(previous);
    const auto source = code.Address(previous);
    const bool fixed = Opcode(word) == 32;
    const bool indexed = Opcode(word) == 31 && ExtendedOpcode(word) == 23;
    if ((fixed || indexed) && RegT(word) == reg && Incoming(refs, source + 4, code.pc)) {
      if (fixed) return Callback("fixed-offset-load", source);
      return Callback("indexed-callback", source);
    }
    const bool rotate_zero = Opcode(word) == 21 && (word & 0xFFFF) == 62;
    if ((IsMove(word) || rotate_zero) && RegA(word) == reg) {
      reg = RegT(word);
      continue;
    }
    const auto write = CallbackWrite(word);
    if ((write && *write == reg) || !CallbackFallthrough(code, previous)) return {};
  }
  return {};
}

Match Classify(const Image& image, const References& refs, const Window& code) {
  if (code.size < 2 || code.At(0) != kBctr) return {};
  if (!IsMtctr(code.At(1))) return FixedOffsetSource(code) ? Match{"fixed-offset-load"} : Match{};

  bool found_guard = false;
  if (auto guard = FindGuard(image, code)) {
    found_guard = true;
    const auto target = Trace(code, guard->branch - 1, guard->registers, false);
    if (target && target->kind == Kind::Table) {
      const auto& saved = guard->registers[target->index];
      auto labels = ReadTargets(image, *target, guard->entries);
      if (saved.kind == Kind::Index && saved.scale == 1 && saved.index == target->index && !labels.empty())
        return {"switch", *target, target->index, guard->default_pc, std::move(labels), guard->entries};
    }
  }

  if (!found_guard) {
    for (uint32_t first = 2; first <= code.size; ++first) {
      Registers regs{};
      for (uint32_t reg = 0; reg < regs.size(); ++reg) regs[reg] = Index(reg);
      const auto value = Trace(code, first, regs, false);
      if (!value) break;
      if (value->kind != Kind::Table) continue;
      const auto& saved = regs[value->index];
      if (saved.kind != Kind::Index || saved.scale != 1 || saved.index != value->index) continue;
      auto labels = ReadInlineTargets(image, code, *value);
      if (!labels.empty()) {
        const auto count = static_cast<uint32_t>(labels.size());
        const auto bound = VerifyInlineBounds(image, refs, code.pc, value->index, count);
        return {bound.empty() ? "inline-switch-unbounded" : "switch",
                *value, value->index, 0, std::move(labels), count, bound};
      }
    }
  }

  // Recover byte-indexed dispatch independently of compiler switches. These entries
  // represent callable addresses and must not become intra-function TOML goto labels.
  for (uint32_t first = 2; first <= code.size; ++first) {
    Registers regs{};
    const auto value = Trace(code, first, regs, true);
    if (!value) break;
    if (value->kind == Kind::Table && value->width == 4 && value->base == 0 && value->scale == 1) {
      constexpr uint32_t entries = 256;
      auto labels = ReadTargets(image, *value, entries);
      if (!labels.empty()) return {"byte-indexed-dispatch", *value, value->index, 0, std::move(labels), entries};
      if (const auto* data = Region(image, value->table, entries * value->width)) {
        const auto* begin = data->data + (value->table - data->base);
        if (std::all_of(begin, begin + entries * value->width, [](uint8_t byte) { return byte == 0; }))
          return {"byte-indexed-runtime-dispatch", *value, value->index, 0, {}, entries};
      }
    }
    if (value->kind == Kind::Constant && CodeAddress(image, value->constant)) return {"direct-target", *value};
  }

  if (FixedOffsetSource(code)) return {"fixed-offset-load"};
  return {};
}

void Hex(std::ostream& out, uint32_t value) { out << "0x" << std::hex << std::uppercase << value << std::dec; }

void WriteEntry(std::ostream& out, const Image& image, uint32_t pc, const Match& match) {
  out << "\n[[switch]]\nbase = "; Hex(out, pc);
  out << "\nr = " << match.selector;
  if (match.default_pc) { out << "\ndefault = "; Hex(out, match.default_pc); }
  const auto size = match.target.width * match.entries;
  if (const auto* data = Region(image, match.target.table, size);
      data && (data->flags & SectionFlags_Code) && ((match.target.table | size) & 3) == 0) {
    out << "\ndata_start = "; Hex(out, match.target.table);
    out << "\ndata_size = "; Hex(out, size);
  }
  out << "\nlabels = [\n";
  for (const auto target : match.labels) { out << "  "; Hex(out, target); out << ",\n"; }
  out << "]\n";
}

}  // namespace

SwitchScanSummary ClassifyCounterBranches(const Image& image, const std::filesystem::path& directory) {
  std::ofstream sites(directory / "branch-classification.tsv");
  std::ofstream tables(directory / "xenon-switches.toml");
  std::ofstream review(directory / "inline-switches-review.toml");
  sites.exceptions(std::ios::badbit | std::ios::failbit);
  tables.exceptions(std::ios::badbit | std::ios::failbit);
  review.exceptions(std::ios::badbit | std::ios::failbit);
  sites << "branch\tclassification\ttable_or_target\tentry_bytes\tentries\tselector_register\tdefault\tctr_source\tevidence\n";
  tables << "# Verified TU1 compiler switches. base is the bctr address.\n";
  review << "# TU1 inline switch targets. Selector bounds need control-flow verification.\n";
  const auto refs = ScanReferences(image);
  SwitchScanSummary summary;
  for (const auto& section : image.sections) {
    if (!(section.flags & SectionFlags_Code)) continue;
    for (uint32_t offset = 0; offset + 4 <= section.size; offset += 4) {
      if ((Word(section.data + offset) & 0xFC0007FF) != 0x4C000420) continue;
      const auto pc = static_cast<uint32_t>(section.base + offset);
      const Window window{pc, section, std::min(32u, offset / 4)};
      auto result = Classify(image, refs, window);
      if (result.kind == "unresolved") result = FindCallback(image, refs, window);
      Hex(sites, pc);
      sites << '\t' << result.kind << '\t';
      if (result.entries) {
        Hex(sites, result.target.table);
        sites << '\t' << result.target.width << '\t' << result.entries << '\t' << result.selector << '\t';
        if (result.default_pc) Hex(sites, result.default_pc);
      } else {
        if (result.kind == "direct-target") Hex(sites, result.target.constant);
        sites << "\t\t\t\t";
      }
      sites << '\t';
      if (result.source_pc) Hex(sites, result.source_pc);
      sites << '\t' << result.evidence << '\n';

      if (result.kind == "switch") {
        ++summary.switches;
        WriteEntry(tables, image, pc, result);
      } else if (result.kind == "inline-switch-unbounded") {
        ++summary.unbounded_inline_switches;
        WriteEntry(review, image, pc, result);
      } else if (result.kind == "byte-indexed-dispatch" || result.kind == "byte-indexed-runtime-dispatch") ++summary.byte_dispatches;
      else if (result.kind == "indexed-callback") ++summary.indexed_callbacks;
      else if (result.kind == "register-callback") ++summary.register_callbacks;
      else if (result.kind == "fixed-offset-load") ++summary.fixed_offset;
      else if (result.kind == "direct-target") ++summary.direct_targets;
      else ++summary.unresolved;
    }
  }
  sites.close();
  tables.close();
  review.close();
  return summary;
}

}  // namespace wrathfall::xenon
