#include "runtime_image.h"
#include "ppc_recomp_shared.h"
#include "xex.h"
#ifdef WRATHFALL_VULKAN_FIRST_FRAME
#include "vulkan_first_frame.h"
#endif

#include <windows.h>
#include <Xinput.h>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <deque>
#include <cstring>
#include <exception>
#include <fstream>
#include <format>
#include <iostream>
#include <map>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <unordered_map>

namespace wrathfall::xenon {
namespace {
constexpr uint32_t kEntry = 0x82B75160;
constexpr uint32_t kWorkerEntry = 0x822A6FA0, kVideoQueryReturn = 0x828D0760;
constexpr uint32_t kPhysicalAllocReturn = 0x82B7271C;
constexpr uint32_t kGpuInitializeReturn = 0x829ABB18;
constexpr uint32_t kVideoConfigReturn = 0x829ABBEC;
constexpr uint32_t kGpuIdentifierResetReturn = 0x829988A0;
constexpr uint32_t kRingPhysicalAddressReturn = 0x82998964;
constexpr uint32_t kRingInitializeReturn = 0x8299896C;
constexpr uint32_t kRingWritebackReturn = 0x829989A4;
constexpr uint32_t kGpuInitCommandReturn = 0x82998AD8;
constexpr uint32_t kPm4Type3 = 3, kPm4MeInit = 0x48, kMeInitWords = 19;
constexpr uint32_t kPm4Nop = 0x10, kPm4IndirectPrefetch = 0x37, kPm4Indirect = 0x3F;
constexpr uint32_t kPm4RegRmw = 0x21, kPm4Wait = 0x3C, kPm4MemWrite = 0x3D;
constexpr uint32_t kPm4WaitIdle = 0x26, kPm4InvalidateState = 0x3B, kPm4RegToMem = 0x3E;
constexpr uint32_t kPm4ImLoad = 0x27, kPm4ImLoadImmediate = 0x2B;
constexpr uint32_t kPm4Draw = 0x22, kPm4DrawAuto = 0x36;
constexpr uint32_t kPm4EventWrite = 0x46, kPm4ShaderEvent = 0x58;
constexpr uint32_t kPm4ConditionalWrite = 0x45;
constexpr uint32_t kPm4Interrupt = 0x54;
constexpr uint32_t kPm4SetConstant = 0x2D, kPm4SetConstant2 = 0x55;
constexpr uint32_t kPm4HostPresent = 0x64, kPresentSignature = 0x53574150, kPresentWords = 64;
constexpr uint32_t kPm4BinMask = 0x50, kPm4BinSelect = 0x51;
constexpr uint32_t kPm4BinMaskLow = 0x60, kPm4BinMaskHigh = 0x61, kPm4BinSelectHigh = 0x63;
constexpr uint32_t kGpuSurfaceInfo = 0x2000, kGpuColorInfo = 0x2001, kGpuDepthInfo = 0x2002;
constexpr uint32_t kGpuColorMask = 0x2104, kGpuProgramControl = 0x2180, kGpuModeControl = 0x2208;
constexpr uint32_t kGpuDrawInitiator = 0x21FC, kGpuCopyControl = 0x2318, kGpuCopyDestination = 0x2319;
constexpr uint32_t kGpuFetchConstants = 0x4800, kGpuSurfacePitchMask = 0x3FFF;
constexpr uint32_t kGpuEventInitiator = 0x21F9, kGpuScratchFirst = 0x0578, kGpuScratchCount = 8;
constexpr uint32_t kGpuScratchMask = 0x01DC, kGpuScratchAddress = 0x01DD;
constexpr uint32_t kGpuEdramModeMask = 7, kGpuEdramCopyMode = 6;
constexpr uint32_t kGpuEdramDepthMode = 5;
constexpr uint32_t kGpuEdramColorMode = 4, kTriangleStrip = 6;
constexpr uint32_t kAutoIndexSource = 2, kRectangleList = 8;
constexpr uint32_t kXenosRegisterCount = 0x5003;
constexpr uint32_t kGpuProgramCounterAddress = 0x7FC8112C;
constexpr uint32_t kGpuProgramCounterOffset = 0x112C;
constexpr uint32_t kGpuDisplayInterruptStatus = 0x1951;
constexpr uint32_t kGpuRingReadPointer = 0x01C4, kGpuRingWritePointer = 0x01C5;
constexpr uint32_t kGraphicsDpcReturn = 0x829A64F8;
constexpr uint32_t kDpcType = 19, kDpcSize = 28;
constexpr uint32_t kCurrentThreadHandle = 0xFFFFFFFE, kEventSize = 16;
constexpr uint32_t kThreadApcDisable = 0xB0;
constexpr bool kVideoWidescreen = true;
constexpr uint32_t kVideoWidth = 1280, kVideoHeight = 720;
constexpr float kVideoRefreshRate = 60.0f;
constexpr auto kVblankPeriod = std::chrono::duration<int64_t, std::ratio<1, 60>>(1);
constexpr uint16_t kXConfigUser = 3, kXConfigUserVideoFlags = 0xA;
constexpr uint32_t kXConfigWidescreen = 0x00010000;
constexpr uint32_t kConsoleLanguageEnglish = 1;
constexpr uint32_t kPage = 0x1000, kAllocationGranularity = 0x10000;
constexpr uint32_t kVmStart = 0x20000000, kLargeVmStart = 0x40000000, kVmEnd = 0x60000000;
constexpr uint32_t kMemNoZero = 0x00800000, kMemLargePages = 0x20000000, kMemHeap = 0x40000000;
constexpr uint32_t kMem16MiBPages = 0x80000000;
constexpr uint32_t kHeaders = 0x10000000, kModule = 0x10010000;
constexpr uint32_t kExports = 0x10011000, kPcr = 0x10012000, kThread = 0x10013000;
constexpr uint32_t kTls = 0x10014000, kUnavailable = 0x11000000, kStackBottom = 0x70001000;
constexpr uint32_t kThreadLimit = 32, kThreadStride = 0x10000, kStackStride = 0x400000;
constexpr uint32_t kGuestCpuMask = 0x3F;
constexpr uint32_t kHardwareInfo = kExports + 0x100;
constexpr uint32_t kDebugMonitor = kExports + 0x110, kCertMonitor = kExports + 0x114;
constexpr uint32_t kTimestampBundle = kExports + 0x120;
constexpr uint32_t kThreadObjectType = kExports + 0x140;
constexpr uint32_t kGraphicsDevice = kExports + 0x160, kGraphicsXamDevice = kExports + 0x164;
constexpr uint32_t kGraphicsClockMHz = kExports + 0x168, kHsioCalibrationLock = kExports + 0x180;
constexpr uint32_t kKernelVersion = kExports + 0x1A0, kKernelBaseVersion = kExports + 0x1A8;
constexpr uint32_t kAudioCallbackArgs = kExports + 0x200, kAudioClientHandle = 0x41550000;
constexpr uint32_t kXmaRegisters = 0x7FEA0000, kXmaContextLockControl = kXmaRegisters + 0x1804;
constexpr size_t kAudioClientCount = 8, kAudioChannels = 6, kAudioSamples = 256;
constexpr uint32_t kKernelModule = kModule + 0x100, kXamModule = kModule + 0x200;
constexpr uint32_t kDynamicKernel = 0x12000000, kDynamicXam = 0x12010000;
constexpr uint32_t kInvalid = 0xC000000D, kNoMemory = 0xC0000017, kConflict = 0xC0000018;
constexpr uint32_t kInvalidHandle = 0xC0000008, kMutantNotOwned = 0xC0000046, kTimeout = 0x102;
constexpr uint32_t kTypeMismatch = 0xC0000024;
constexpr uint32_t kBufferTooSmall = 0xC0000023, kInvalidParameter3 = 0xC00000F1;
constexpr uint32_t kNotFound = 1168;
constexpr uint32_t kNoSuchFile = 0xC000000F, kPathNotFound = 0xC000003A, kAccessDenied = 0xC0000022;
constexpr uint32_t kReadOnlyMedia = 0xC00000A2, kNotDirectory = 0xC0000103;
constexpr uint32_t kFileIsDirectory = 0xC00000BA, kNoMoreFiles = 0x80000006;
constexpr uint64_t kTimeBaseHz = 50000000;
using GuestTicks = std::chrono::duration<uint64_t, std::ratio<1, kTimeBaseHz>>;
using Clock = std::chrono::steady_clock;

uint64_t FileTimeValue(FILETIME time) { return uint64_t(time.dwHighDateTime) << 32 | time.dwLowDateTime; }

uint64_t HostFileTime() {
  FILETIME time{};
  GetSystemTimePreciseAsFileTime(&time);
  return FileTimeValue(time);
}

void WriteGuestHalf(std::span<uint8_t> bytes, size_t offset, uint16_t value) {
  bytes[offset] = static_cast<uint8_t>(value >> 8);
  bytes[offset + 1] = static_cast<uint8_t>(value);
}

void WriteGamepad(std::span<uint8_t> bytes, const XINPUT_GAMEPAD& pad) {
  WriteGuestHalf(bytes, 0, pad.wButtons);
  bytes[2] = pad.bLeftTrigger;
  bytes[3] = pad.bRightTrigger;
  WriteGuestHalf(bytes, 4, pad.sThumbLX);
  WriteGuestHalf(bytes, 6, pad.sThumbLY);
  WriteGuestHalf(bytes, 8, pad.sThumbRX);
  WriteGuestHalf(bytes, 10, pad.sThumbRY);
}

uint64_t AlignUp(uint64_t value, uint32_t alignment) { return (value + alignment - 1) & ~(uint64_t(alignment) - 1); }

uint32_t GpuSwap(uint32_t value, uint32_t address) {
  switch (address & 3) {
    case 1: return ((value << 8) & 0xFF00FF00) | ((value >> 8) & 0x00FF00FF);
    case 2: return __builtin_bswap32(value);
    case 3: return std::rotl(value, 16);
    default: return value;
  }
}

bool CompareGpuWait(uint32_t mode, uint32_t value, uint32_t reference) {
  switch (mode & 7) {
    case 1: return value < reference;
    case 2: return value <= reference;
    case 3: return value == reference;
    case 4: return value != reference;
    case 5: return value >= reference;
    case 6: return value > reference;
    case 7: return true;
    default: return false;
  }
}

// Screen every three-word slot, including control-flow and fetch slots. A
// possible false positive leaves the packet for the renderer to handle.
bool MayExportGpuMemory(std::span<const uint32_t> program) {
  if (program.empty() || program.size() % 3) return true;
  for (size_t i = 0; i < program.size(); i += 3) {
    const auto instruction = program[i];
    const auto destination = instruction & 63;
    if ((instruction & (1 << 15)) && destination >= 32 && destination <= 37) return true;
  }
  return false;
}

struct Stop { bool expected; std::string reason; };
struct GuestAccessViolation { uintptr_t address, instruction; };
struct CancelThread {};
struct ExitThread { uint32_t status; };
struct Allocation { uint32_t end; uint32_t protection; bool xam_heap = false; };
struct TitleTerminateNotification { uint32_t routine, priority; };
struct DiscHandle {
  std::filesystem::path path;
  bool directory, synchronous;
  std::ifstream stream;
  uint64_t position = 0;
  std::vector<WIN32_FIND_DATAW> results;
  size_t next_result = 0;
  bool enumerated = false;
};
struct AudioClient {
  uint32_t thread_id, callback, argument;
  uint32_t submitted_frames = 0;
  std::array<float, kAudioChannels * kAudioSamples> pcm{};
};
struct GraphicsCallback { uint32_t routine, context; };
struct RingWriteback { uint32_t physical, block_log2; };
struct GraphicsRing {
  uint32_t physical, bytes, read_index = 0;
  std::optional<RingWriteback> writeback;
};
struct GraphicsEngines {
  uint32_t options, pfp, me;
  GraphicsCallback initialize;
  GraphicsCallback interrupt{};
  std::optional<uint32_t> command_buffer_gpu_identifier;
  std::optional<GraphicsRing> ring;
  bool edram_trained = false;
};
enum class WaitKind {
  Mutant, NotificationEvent, SynchronizationEvent, Semaphore, Thread, NotificationTimer, SynchronizationTimer,
  XamListener
};
enum class ThreadState : uint8_t { Ready = 1, Running = 2, Terminated = 4, Waiting = 5 };
struct WaitObject {
  WaitKind kind;
  uint32_t state;
  uint32_t owner = 0;
  bool closed = false;
  uint32_t guest_event = 0;
  uint32_t limit = 0;
};
struct GuestWait {
  std::span<WaitObject* const> objects;
  bool all = false;
};
struct GuestTimer {
  Clock::time_point due;
  std::chrono::milliseconds period;
};
class Runtime;
struct GuestThread {
  Runtime* runtime;
  uint32_t id, handle, startup, entry, argument, stack_size, flags;
  uint32_t thread = 0, tls = 0;
  void* fiber = nullptr;
  uint32_t suspend_count = 0;
  uint32_t references = 0;
  uint32_t cpu = 0;
  uint32_t irql = 0;
  int32_t base_priority = 0;
  bool started = false, entered = false, finished = false;
  GuestWait wait;
  uint32_t waiting_lock = 0;
  std::optional<Clock::time_point> deadline;
  uint32_t wait_result = 0;
  uint32_t network_error = 0;
  std::optional<uint32_t> audio_slot;
};
bool InvokeThread(Runtime& guest, PPCContext& ctx, uint32_t address, GuestAccessViolation& violation);

struct Export { uint32_t ordinal; std::string_view name; bool function; };
enum ExportKind { kVariable, kFunction };
enum class FrameRun { FirstFrame, SecondFrame, Follow, CaptureUnsupportedDraw, Windowed };
#define XE_EXPORT(module, ordinal, name, kind) {ordinal, #name, kind == kFunction}
constexpr Export kernel_exports[] = {
#include "xbox/xboxkrnl_table.inc"
};
constexpr Export xam_exports[] = {
#include "xbox/xam_table.inc"
};
#undef XE_EXPORT

class Runtime {
 public:
  explicit Runtime(const std::filesystem::path& path, const std::filesystem::path& capture,
                   const std::filesystem::path& shaders, const std::filesystem::path& frame, FrameRun mode,
                   const std::filesystem::path& disc)
      : tu1(path), draw_capture(capture), frame_run(mode) {
    if (!disc.empty()) {
      disc_root = std::filesystem::canonical(disc);
      if (!std::filesystem::is_directory(disc_root) || !std::filesystem::is_regular_file(disc_root / "default.xex"))
        throw std::runtime_error("Select the original extracted Xbox 360 disc directory.");
    }
#ifdef WRATHFALL_VULKAN_FIRST_FRAME
    if (!shaders.empty()) {
      renderer = std::make_unique<VulkanFirstFrame>(shaders, mode == FrameRun::Windowed);
      frame_output = frame;
    }
#else
    if (!shaders.empty())
      throw std::runtime_error("Configure WRATHFALL_XENOS_SHADER_SOURCE_DIR to enable the Vulkan first-frame test.");
#endif
    if (tu1.image.base != PPC_IMAGE_BASE || tu1.image.size != PPC_IMAGE_SIZE || tu1.image.entry_point != kEntry)
      throw std::runtime_error("TU1 image and generated source use different address layouts.");
    auto image = memory.Commit(PPC_IMAGE_BASE, PPC_IMAGE_SIZE);
    std::copy_n(tu1.image.data.get(), image.size(), image.begin());
    if (tu1.Header().size() > kModule - kHeaders) throw std::runtime_error("TU1 header overlaps the module record.");
    std::ranges::copy(tu1.Header(), memory.Commit(kHeaders, tu1.Header().size()).begin());
    memory.Commit(kModule, kPage * 4);
    Store(kModule + 88, kHeaders);
    Store(kExports, kModule);
    Store(kHardwareInfo, 0x20);
    Store(kGraphicsClockMHz, 500);
    for (const auto [address, version] : {std::pair{kKernelVersion, tu1.kernel_version},
         std::pair{kKernelBaseVersion, tu1.kernel_min_version}}) {
      auto record = memory.View(address, 8);
      WriteGuestHalf(record, 0, uint16_t(version >> 28));
      WriteGuestHalf(record, 2, uint16_t((version >> 24) & 0xF));
      WriteGuestHalf(record, 4, uint16_t(version >> 8));
      WriteGuestHalf(record, 6, uint16_t(0x8000 | (version & 0xFF)));
    }
    InitializeCriticalSection(kHsioCalibrationLock, 10000);
    memory.View(kHardwareInfo + 4, 1).front() = 6;
    constexpr char commandLine[] = "game:\\default.xex";
    std::ranges::copy(commandLine, memory.View(kExports + 16, sizeof(commandLine)).begin());

    auto table = memory.Commit(PPC_IMAGE_BASE + PPC_IMAGE_SIZE, PPC_CODE_SIZE * 2);
    for (const auto* entry = PPCFuncMappings; entry->host; ++entry) {
      if ((entry->guest & 3) || entry->guest < PPC_CODE_BASE || entry->guest >= PPC_CODE_BASE + PPC_CODE_SIZE)
        throw std::runtime_error("Generated function address is outside TU1 code.");
      const auto offset = (entry->guest - PPC_CODE_BASE) * 2;
      std::memcpy(table.data() + offset, &entry->host, sizeof(entry->host));
      ++mapped_functions;
    }
    for (const auto& import : tu1.imports) {
      if (import.thunk) {
        Store(import.slot, import.thunk);
        ++function_imports;
      } else {
        uint32_t address = kUnavailable + static_cast<uint32_t>(variable_imports) * kPage;
        if (import.kernel) {
          switch (import.ordinal) {
            case 0x01B: address = kThreadObjectType; break;
            case 0x059: address = kDebugMonitor; break;
            case 0x0AD: address = kTimestampBundle; break;
            case 0x156: address = kHardwareInfo; break;
            case 0x157: address = kKernelBaseVersion; break;
            case 0x158: address = kKernelVersion; break;
            case 0x193: address = kExports; break;
            case 0x1AE: address = kExports + 16; break;
            case 0x1BE: address = kGraphicsDevice; break;
            case 0x1BF: address = kGraphicsXamDevice; break;
            case 0x1C0: address = kGraphicsClockMHz; break;
            case 0x1C1: address = kHsioCalibrationLock; break;
            case 0x266: address = kCertMonitor; break;
          }
        }
        Store(import.slot, address);
        ++variable_imports;
      }
    }
  }

  ~Runtime() {
    for (const auto& thread : threads)
      if (thread.fiber) DeleteFiber(thread.fiber);
  }

  void Run();

  uint32_t ReadDeviceRegister(uint32_t address) {
    if (address == kXmaContextLockControl) return xma_lock_control;
    if ((address & 0xFFFF0000u) == kXmaRegisters)
      throw Stop{false, std::format("Unimplemented XMA register read at 0x{:08X}.", address)};
    return ReadGpuRegister(address);
  }

  void WriteDeviceRegister(uint32_t address, uint32_t value) {
    if (address == kXmaContextLockControl) {
      xma_lock_control = value;
    } else if ((address & 0xFFFF0000u) == kXmaRegisters) {
      throw Stop{false, std::format("Unimplemented XMA register write at 0x{:08X} = 0x{:08X}.", address, value)};
    } else {
      WriteGpuRegister(address, value);
    }
  }

  uint32_t ReadGpuProgramCounter(uint32_t address) {
    if (address != kGpuProgramCounterAddress || !graphics || !graphics->ring || !startup_me_init)
      throw Stop{false, "Unexpected context for the TU1 GPU program-counter read."};
    const auto ring = memory.ViewPhysical(graphics->ring->physical, startup_me_init->size());
    if (!gpu_program_counter_read && !std::ranges::equal(ring, *startup_me_init))
      throw Stop{false, "TU1's submitted ME_INIT packet differs from the validated packet."};
    gpu_program_counter_read = true;
    // Submissions run synchronously, so the guest sees the processor idle between them.
    std::cout << std::format("Headless CP_PROG_COUNTER read at 0x{:08X} returned idle value 0.\n", address);
    return 0;
  }

  uint32_t ReadGpuRegister(uint32_t address) {
    if (!graphics || (address & 3)) throw Stop{false, "Invalid Xenos register read."};
    if (address == kGpuProgramCounterAddress) return ReadGpuProgramCounter(address);
    const auto reg = (address & 0xFFFF) / 4;
    if (reg == kGpuDisplayInterruptStatus) return vblank_interrupt_pending ? 1 : 0;
    if (reg == kGpuRingReadPointer && graphics->ring) return graphics->ring->read_index;
    const auto value = gpu_registers.find(reg);
    if (value != gpu_registers.end()) return value->second;
    throw Stop{false, std::format("Unimplemented Xenos register read at 0x{:08X}.", address)};
  }

  void WriteGpuRegister(uint32_t address, uint32_t value) {
    if (!graphics || (address & 3)) throw Stop{false, "Invalid Xenos register write."};
    const auto reg = (address & 0xFFFF) / 4;
    SetGpuPacketRegister(reg, value);
    if (reg == kGpuRingWritePointer) ExecuteGpuRing(value);
  }

  void Invoke(PPCContext& ctx, uint32_t address) {
    YieldAtGuestBoundary();
    address &= ~3u;  // Branches through CTR ignore the two least significant bits.
    if (const auto import = dynamic_imports.find(address); import != dynamic_imports.end()) {
      Import(import->second, ctx);
      return;
    }
    if (auto* target = FindFunction(address)) {
      if (current->id != 1 && address == current->entry && !current->entered) {
        current->entered = true;
        std::cout << std::format("Guest thread {} entered worker body 0x{:08X}.\n", current->id, address);
      }
      target(ctx, memory.base());
      return;
    }
    throw Stop{false, std::format("Unmapped guest branch 0x{:08X} from LR 0x{:08X}.", address, ctx.lr)};
  }

  void Import(std::string_view name, PPCContext& ctx) {
    YieldAtGuestBoundary();
#ifdef WRATHFALL_VULKAN_FIRST_FRAME
    if (renderer && !renderer->PumpWindow()) throw Stop{true, "Closed the WrathFall presentation window."};
#endif
    const auto limit = frame_run == FrameRun::FirstFrame ? uint64_t{16384} : uint64_t{4000000};
    ++import_calls;
    if ((frame_run == FrameRun::FirstFrame || frame_run == FrameRun::SecondFrame) && import_calls > limit)
      throw Stop{false, std::format("Exceeded the startup import budget at {} (LR 0x{:08X}).", name, ctx.lr)};
    Store(kTimestampBundle + 16, static_cast<uint32_t>(TimeBase() / (kTimeBaseHz / 1000)));
    if (frame_run == FrameRun::FirstFrame || (name != "RtlTryEnterCriticalSection" &&
        name != "RtlEnterCriticalSection" && name != "RtlLeaveCriticalSection" &&
        name != "RtlUnicodeToMultiByteN" && name != "KeTlsGetValue" && name != "XamInputGetState" &&
        name != "KeDelayExecutionThread"))
      std::cout << std::format("[{:04}] T{} {} at LR 0x{:08X}\n", import_calls, current->id, name, ctx.lr);
    const auto a = ctx.r3.u32, b = ctx.r4.u32, c = ctx.r5.u32;
    if (name == "XGetVideoMode" || name == "VdQueryVideoMode") {
      WriteVideoMode(a);
      if (name == "XGetVideoMode" && current->id == 1 && ctx.lr == kVideoQueryReturn) {
        const auto parked = std::ranges::count_if(threads, [](const GuestThread& thread) {
          return thread.id != 1 && thread.entry == kWorkerEntry && thread.entered && thread.wait.objects.size() == 1 &&
              (thread.wait.objects.front()->kind == WaitKind::NotificationEvent ||
               thread.wait.objects.front()->kind == WaitKind::SynchronizationEvent);
        });
        if (parked != 4)
          throw Stop{false, std::format("Expected four TU1 startup workers waiting on events, found {}.", parked)};
        std::cout << std::format("TU1 queried 1280x720 progressive at 60 Hz with {} workers parked.\n", parked);
      }
    } else if (name == "VdQueryVideoFlags") {
      constexpr uint32_t kWidescreen = 1, kHd = 2, kFullHd = 4;
      ctx.r3.u64 = (kVideoWidescreen ? kWidescreen : 0) |
          (kVideoWidth >= 1024 ? kHd : 0) | (kVideoWidth >= 1920 ? kFullHd : 0);
    } else if (name == "VdGetCurrentDisplayInformation") {
      WriteDisplayInformation(a);
    } else if (name == "VdInitializeScalerCommandBuffer") {
      // The scaler call from TU1 packs width in the high half and height in the low half.
      constexpr uint32_t kNativeSize = (kVideoWidth << 16) | kVideoHeight;
      const auto destination = Load(ctx.r1.u32 + 100);
      const auto count = Load(ctx.r1.u32 + 108);
      if (a || c || b != kNativeSize || ctx.r6.u32 != kNativeSize || ctx.r7.u32 != kNativeSize ||
          (destination & 3) || count > 4096)
        throw Stop{false, std::format("Unsupported display scaler state: source 0x{:08X}/0x{:08X}, "
            "output 0x{:08X}/0x{:08X}, front buffer 0x{:08X}, words {}.",
            a, b, c, ctx.r6.u32, ctx.r7.u32, count)};
      if (count) {
        // A full-size 720p source and display need no scaler operations.
        auto data = memory.View(destination, count * sizeof(uint32_t));
        for (uint32_t i = 0; i < count; ++i) WriteBe32(data, 0x80000000, i * sizeof(uint32_t));
      }
      ctx.r3.u64 = count;
    } else if (name == "VdGetCurrentDisplayGamma") {
      Store(a, 2);  // BT.709 HDTV profile.
      Store(b, std::bit_cast<uint32_t>(2.22222233f));
    } else if (name == "VdCallGraphicsNotificationRoutines") {
      if (a != 1 || !b) throw Stop{false, "Unsupported graphics notification."};
      memory.View(b, 4 * sizeof(uint16_t));
      // The offline profile has no display notification subscribers.
      ctx.r3.u64 = 0;
    } else if (name == "VdRetrainEDRAM" || name == "VdRetrainEDRAMWorker") {
      if (!graphics || !graphics->ring) throw Stop{false, "EDRAM training requested before GPU initialization."};
      if (name == "VdRetrainEDRAM") {
        memory.View(b, sizeof(uint32_t));
        memory.View(ctx.r6.u32, sizeof(uint32_t));
        memory.View(ctx.r7.u32, ctx.r8.u32);
        graphics->edram_trained = true;
      }
      // A virtual EDRAM has no physical channels to calibrate or training commands to emit.
      ctx.r3.u64 = 0;
    } else if (name == "VdIsHSIOTrainingSucceeded") {
      ctx.r3.u64 = graphics && graphics->edram_trained;
    } else if (name == "MmAllocatePhysicalMemoryEx" || name == "MmAllocatePhysicalMemory") {
      const bool extended = name == "MmAllocatePhysicalMemoryEx";
      ctx.r3.u64 = AllocatePhysical(b, c, extended ? ctx.r6.u32 : 0,
          extended ? ctx.r7.u32 : UINT32_MAX, extended ? ctx.r8.u32 : 0);
      if (ctx.lr == kPhysicalAllocReturn && ctx.r3.u32) {
        physical_allocated = true;
        std::cout << std::format("TU1 received {:#x} bytes of guest physical memory at 0x{:08X}.\n",
            b, ctx.r3.u32);
      }
    } else if (name == "MmFreePhysicalMemory") {
      if (!memory.FreePhysical(b))
        throw Stop{false, std::format("MmFreePhysicalMemory received an invalid base 0x{:08X}.", b)};
    } else if (name == "MmQueryAddressProtect") {
      ctx.r3.u64 = memory.QueryProtection(a);
    } else if (name == "MmSetAddressProtect") {
      const auto protection = c & ~GuestMemory::kCacheHints;
      if ((protection != PAGE_NOACCESS && protection != PAGE_READONLY && protection != PAGE_READWRITE) ||
          !memory.SetPhysicalProtection(a, b, c))
        throw Stop{false, std::format("Unsupported guest physical protection 0x{:X} for 0x{:X} bytes at 0x{:08X}.",
            c, b, a)};
    } else if (name == "VdInitializeEngines") {
      if (ctx.lr == kGpuInitializeReturn && !physical_allocated)
        throw Stop{false, "TU1 reached graphics initialization without its startup physical allocation."};
      InitializeGraphics(a, {b, c}, ctx.r6.u32, ctx.r7.u32);
      ctx.r3.u64 = 1;
    } else if (name == "VdSetGraphicsInterruptCallback") {
      if (!graphics || (a && !FindFunction(a)))
        throw Stop{false, "Invalid graphics interrupt registration during headless startup."};
      graphics->interrupt = {a, b};
      std::cout << std::format("Headless graphics interrupt callback 0x{:08X}, context 0x{:08X}.\n",
          graphics->interrupt.routine, graphics->interrupt.context);
    } else if (name == "ExGetXConfigSetting") {
      const auto category = ctx.r3.u16, setting = ctx.r4.u16;
      const auto status = ReadXConfig(category, setting, c, ctx.r6.u16, ctx.r7.u32);
      if (current->id == 1 && ctx.lr == kVideoConfigReturn) {
        const auto device = Load(kGraphicsXamDevice);
        if (!graphics || !graphics->interrupt.routine || !device || device != graphics->interrupt.context)
          throw Stop{false, "TU1 requested video configuration before registering its graphics device."};
        if (status || !c) throw Stop{false, "TU1 could not read its startup video flags."};
        video_flags_read = true;
        std::cout << std::format("TU1 read XCONFIG_USER_VIDEO_FLAGS = 0x{:08X}.\n", Load(c));
      }
      ctx.r3.u64 = status;
    } else if (name == "VdSetSystemCommandBufferGpuIdentifierAddress") {
      if (ctx.lr == kGpuIdentifierResetReturn && (!video_flags_read || a))
        throw Stop{false, "Unexpected GPU identifier address reset after the video config query."};
      if (!graphics || (a & (sizeof(uint32_t) - 1)))
        throw Stop{false, "Invalid graphics command-buffer identifier address."};
      if (a) memory.View(a, sizeof(uint32_t));
      graphics->command_buffer_gpu_identifier = a;
      std::cout << std::format("Headless graphics command-buffer GPU identifier address set to 0x{:08X}.\n", a);
    } else if (name == "VdGetSystemCommandBuffer") {
      if (!graphics || !graphics->ring || !graphics->edram_trained)
        throw Stop{false, "System command buffer requested before graphics initialization."};
      std::ranges::fill(memory.View(a, 0x94), 0);
      const auto identifierAddress = graphics->command_buffer_gpu_identifier.value_or(0);
      Store(b, identifierAddress ? Load(identifierAddress) : 0);
    } else if (name == "VdSwap") {
      BuildGpuPresent(ctx);
    } else if (name == "MmGetPhysicalAddress") {
      const auto address = memory.PhysicalAddress(a);
      if (current->id == 1 && ctx.lr == kRingPhysicalAddressReturn) {
        if (!graphics || graphics->command_buffer_gpu_identifier != 0u || !address)
          throw Stop{false, "TU1 requested a ring-buffer address without its startup graphics state or allocation."};
        startup_ring_physical = address;
        std::cout << std::format("TU1 translated ring-buffer guest address 0x{:08X} to physical 0x{:08X}.\n",
            a, *address);
      }
      ctx.r3.u64 = address.value_or(0);
    } else if (name == "VdInitializeRingBuffer") {
      if (current->id == 1 && ctx.lr == kRingInitializeReturn && startup_ring_physical != a)
        throw Stop{false, "TU1 passed an unexpected physical address to ring-buffer initialization."};
      if (!graphics || (a & (sizeof(uint32_t) - 1)) || b > 26)
        throw Stop{false, "Invalid GPU ring-buffer address or size parameter."};
      // Xenos expresses the ring size as log2 of the number of eight-byte units.
      const uint32_t bytes = 1u << (b + 3);
      memory.ViewPhysical(a, bytes);
      graphics->ring = GraphicsRing{a, bytes};
      const auto& ring = *graphics->ring;
      std::cout << std::format("Headless GPU ring configured at physical 0x{:08X}, {} bytes, read index {}.\n",
          ring.physical, ring.bytes, ring.read_index);
    } else if (name == "VdEnableRingBufferRPtrWriteBack") {
      if (!graphics || !graphics->ring || (a & (sizeof(uint32_t) - 1)) || b > 19)
        throw Stop{false, "Invalid GPU ring read-pointer writeback request."};
      auto& ring = *graphics->ring;
      if (current->id == 1 && ctx.lr == kRingWritebackReturn && (!a || ring.read_index != 0))
        throw Stop{false, "TU1 did not enable writeback on its newly initialized ring."};
      if (a) {
        memory.ViewPhysical(a, sizeof(uint32_t));
        ring.writeback = RingWriteback{a, b};
        std::cout << std::format("Headless ring read-pointer writeback registered at physical 0x{:08X}, block parameter {}.\n",
            ring.writeback->physical, ring.writeback->block_log2);
      } else {
        ring.writeback.reset();
      }
    } else if (name == "KiApcNormalRoutineNop") {
      if (!graphics || !graphics->ring || !graphics->ring->writeback ||
          !graphics->command_buffer_gpu_identifier.value_or(0) || !a || (a & 3) || b != kMeInitWords)
        throw Stop{false, "TU1 reached the graphics startup command without its writeback or identifier setup."};
      const auto& ring = *graphics->ring;
      if (ctx.lr == kGpuInitCommandReturn &&
          ReadBe32(memory.ViewPhysical(ring.writeback->physical, sizeof(uint32_t))) != ring.read_index)
        throw Stop{false, "TU1's guest writeback word does not match the initial ring read index."};
      const std::span<const uint8_t> packet = memory.View(a, b * sizeof(uint32_t));
      const auto header = ReadBe32(packet);
      const auto payloadWords = ((header >> 16) & 0x3FFFu) + 1;
      if ((header >> 30) != kPm4Type3 || ((header >> 8) & 0x7Fu) != kPm4MeInit || payloadWords + 1 != b)
        throw Stop{false, std::format("Unexpected PM4 header 0x{:08X} at Xbox kernel ordinal 0x1DF.", header)};
      // TU1 constructs this packet before the call and submits the same guest buffer afterward.
      if (current->id == 1 && ctx.lr == kGpuInitCommandReturn)
        std::ranges::copy(packet, startup_me_init.emplace().begin());
      std::cout << std::format("Headless ordinal 0x1DF validated PM4 ME_INIT at 0x{:08X}, {} payload words.\n",
          a, payloadWords);
      ctx.r3.u64 = 0;
    } else if (name == "KeInitializeDpc") {
      if (!a || (a & 3) || !FindFunction(b) ||
          (current->id == 1 && ctx.lr == kGraphicsDpcReturn && !gpu_program_counter_read))
        throw Stop{false, "TU1 reached graphics DPC initialization with invalid startup state or parameters."};
      auto dpc = memory.View(a, kDpcSize);
      std::ranges::fill(dpc, 0);
      dpc[1] = kDpcType;  // Big-endian 16-bit type, followed by queue and target bytes.
      WriteBe32(dpc, b, 0x0C);
      WriteBe32(dpc, c, 0x10);
      if (current->id == 1 && ctx.lr == kGraphicsDpcReturn) ++graphics_dpcs_initialized;
      std::cout << std::format("Initialized guest DPC 0x{:08X}, routine 0x{:08X}, context 0x{:08X}.\n",
          a, ReadBe32(dpc, 0x0C), ReadBe32(dpc, 0x10));
    } else if (name == "ExCreateThread") {
      ctx.r3.u64 = CreateThread(ctx);
    } else if (name == "ExTerminateThread") {
      throw ExitThread{a};
    } else if (name == "NtResumeThread") {
      ctx.r3.u64 = ResumeThread(a, b);
    } else if (name == "NtWaitForSingleObjectEx") {
      auto* object = FindObject(a);
      ctx.r3.u64 = object ? WaitForObject(*object, a, c != 0, ctx.r6.u32) : kInvalidHandle;
    } else if (name == "KeWaitForSingleObject") {
      ctx.r3.u64 = WaitForObject(GuestEvent(a), a, ctx.r6.u32 != 0, ctx.r7.u32);
    } else if (name == "KeWaitForMultipleObjects") {
      ctx.r3.u64 = WaitForGuestObjects(a, b, c, ctx.r8.u32 != 0, ctx.r9.u32, true);
    } else if (name == "NtWaitForMultipleObjectsEx") {
      ctx.r3.u64 = WaitForGuestObjects(a, b, c, ctx.r7.u32 != 0, ctx.r8.u32, false);
    } else if (name == "KeInitializeEvent") {
      if (!a || (a & 3) || b > 1) throw Stop{false, "Invalid guest event initialization."};
      auto event = memory.View(a, kEventSize);
      std::ranges::fill(event, 0);
      event[0] = static_cast<uint8_t>(b);
      WriteBe32(event, c != 0, 4);
      WriteBe32(event, a + 8, 8);
      WriteBe32(event, a + 8, 12);
      GuestEvent(a);
    } else if (name == "KeSetEvent" || name == "KeResetEvent") {
      const auto& event = GuestEvent(a);
      const bool set = name == "KeSetEvent";
      const auto previous = Load(event.guest_event + 4);
      Store(event.guest_event + 4, set);
      if (set && !c && (!interrupt_thread || current != &*interrupt_thread)) ParkFiber();
      ctx.r3.u64 = previous;
    } else if (name == "KeDelayExecutionThread" || name == "NtYieldExecution") {
      if (name == "KeDelayExecutionThread") {
        if (!c) throw Stop{false, "Guest delay is missing its interval."};
        const auto delay = ReadDelay(c);
        if (delay.count()) {
          current->deadline = Clock::now() + delay;
          std::cout << std::format("Guest thread {} delay {} us.\n", current->id,
              std::chrono::duration_cast<std::chrono::microseconds>(delay).count());
        }
      }
      ParkFiber();
      ctx.r3.u64 = 0;
    } else if (name == "NtSetEvent" || name == "NtClearEvent") {
      auto* object = FindObject(a);
      if (!object || (object->kind != WaitKind::NotificationEvent && object->kind != WaitKind::SynchronizationEvent)) {
        ctx.r3.u64 = kInvalidHandle;
      } else {
        const bool set = name == "NtSetEvent";
        if (set && b) Store(b, object->state);
        object->state = set;
        if (set) ParkFiber();
        ctx.r3.u64 = 0;
      }
    } else if (name == "NtCreateTimer") {
      ctx.r3.u64 = c > 1 ? kInvalid :
          CreateWaitObject(a, b, c ? WaitKind::SynchronizationTimer : WaitKind::NotificationTimer, 0);
    } else if (name == "NtSetTimerEx" || name == "NtCancelTimer") {
      auto* timer = FindObject(a);
      ctx.r3.u64 = kInvalidHandle;
      if (timer && (timer->kind == WaitKind::NotificationTimer || timer->kind == WaitKind::SynchronizationTimer)) {
        const auto handle = ObjectHandle(a);
        if (name == "NtCancelTimer") {
          if (b) Store(b, timer->state);
          timers.erase(handle);
          ctx.r3.u64 = 0;
        } else if (ctx.r8.u32) {
          ctx.r3.u64 = 0x40000025;  // STATUS_TIMER_RESUME_IGNORED.
        } else if (!b || ctx.r9.u32 > INT32_MAX) {
          ctx.r3.u64 = kInvalid;
        } else {
          if (c) throw Stop{false, "Guest timer APC delivery is pending."};
          const auto delay = DelayTicks(LoadQword(b));
          const auto now = Clock::now();
          const auto remaining = std::chrono::duration_cast<Interval>(Clock::time_point::max() - now);
          const auto due = delay >= uint64_t(remaining.count()) ? Clock::time_point::max() :
              now + Interval(static_cast<int64_t>(delay));
          timers.insert_or_assign(handle, GuestTimer{due, std::chrono::milliseconds(ctx.r9.u32)});
          timer->state = 0;
          ctx.r3.u64 = 0;
        }
      }
    } else if (name == "NtCreateSemaphore") {
      const auto limit = ctx.r6.u32;
      ctx.r3.u64 = !limit || limit > INT32_MAX || c > limit ? kInvalid :
          CreateWaitObject(a, b, WaitKind::Semaphore, c, limit);
    } else if (name == "NtReleaseSemaphore") {
      constexpr uint32_t kSemaphoreLimitExceeded = 0xC0000047;
      auto* object = FindObject(a);
      if (!object || object->kind != WaitKind::Semaphore) {
        ctx.r3.u64 = kInvalidHandle;
      } else if (!b || b > INT32_MAX) {
        ctx.r3.u64 = kInvalid;
      } else if (b > object->limit - object->state) {
        ctx.r3.u64 = kSemaphoreLimitExceeded;
      } else {
        if (c) Store(c, object->state);
        object->state += b;
        ParkFiber();
        ctx.r3.u64 = 0;
      }
    } else if (name == "NtReleaseMutant") {
      auto* object = FindObject(a);
      if (!object || object->kind != WaitKind::Mutant) {
        ctx.r3.u64 = kInvalidHandle;
      } else if (object->owner != current->thread) {
        ctx.r3.u64 = kMutantNotOwned;
      } else {
        if (b) throw Stop{false, "Unsupported NtReleaseMutant argument."};
        if (!--object->state) object->owner = 0;
        ctx.r3.u64 = 0;
      }
    } else if (name == "NtOpenFile" || name == "NtCreateFile") {
      const auto create = name == "NtCreateFile";
      ctx.r3.u64 = OpenDisc(a, b, c, ctx.r6.u32, create ? ctx.r10.u32 : 1,
          create ? Load(ctx.r1.u32 + 0x54) : ctx.r8.u32);
    } else if (name == "NtQueryDirectoryFile") {
      ctx.r3.u64 = QueryDiscDirectory(ctx);
    } else if (name == "NtQueryInformationFile" || name == "NtSetInformationFile") {
      ctx.r3.u64 = DiscInformation(a, b, c, ctx.r6.u32, ctx.r7.u32, name == "NtSetInformationFile");
    } else if (name == "NtReadFile") {
      ctx.r3.u64 = ReadDisc(ctx);
    } else if (name == "NtDuplicateObject") {
      ctx.r3.u64 = DuplicateObject(a, b, c);
    } else if (name == "NtClose") {
      ctx.r3.u64 = CloseObject(a) || disc_handles.erase(a) ? 0 : kInvalidHandle;
    } else if (name == "ObReferenceObjectByHandle") {
      const auto* object = a != kCurrentThreadHandle ? FindObject(a) : nullptr;
      if (!object && a != kCurrentThreadHandle) {
        ctx.r3.u64 = kInvalidHandle;
      } else if ((object && object->kind != WaitKind::Thread) || (b && b != kThreadObjectType)) {
        ctx.r3.u64 = kTypeMismatch;
      } else {
        auto* thread = a == kCurrentThreadHandle ? current :
            &*std::ranges::find(threads, ObjectHandle(a), &GuestThread::handle);
        if (c) Store(c, thread->thread);
        ++thread->references;
        ctx.r3.u64 = 0;
      }
    } else if (name == "ObDereferenceObject") {
      const auto thread = std::ranges::find(threads, a, &GuestThread::thread);
      if (thread == threads.end() || !thread->references)
        throw Stop{false, "Guest dereferenced an untracked thread object."};
      --thread->references;
      ctx.r3.u64 = 0;
    } else if (name == "KeSetAffinityThread") {
      const auto thread = std::ranges::find(threads, a, &GuestThread::thread);
      if (thread == threads.end()) {
        ctx.r3.u64 = kInvalidHandle;
      } else if (!b || (b & ~kGuestCpuMask)) {
        ctx.r3.u64 = kInvalid;
      } else {
        if (c) Store(c, 1u << thread->cpu);
        if (!(b & (1u << thread->cpu))) thread->cpu = std::countr_zero(b);
        UpdateProcessor(*thread);
        ctx.r3.u64 = 0;
      }
    } else if (name == "KeSetBasePriorityThread" || name == "KeQueryBasePriorityThread") {
      const auto thread = std::ranges::find(threads, a, &GuestThread::thread);
      ctx.r3.u64 = 0;
      if (thread != threads.end()) {
        ctx.r3.s64 = thread->base_priority;
        if (name == "KeSetBasePriorityThread") {
          thread->base_priority = ctx.r4.s32;
          memory.View(a + 0x70, 1).front() =
              static_cast<uint8_t>(std::clamp(int64_t{8} + thread->base_priority, int64_t{0}, int64_t{31}));
        }
      }
    } else if (name == "KeQuerySystemTime") {
      if (a) StoreQword(a, SystemTime());
    } else if (name == "RtlTimeToTimeFields") {
      if (a && b) {
        const auto time = LoadQword(a);
        const FILETIME fileTime{static_cast<DWORD>(time), static_cast<DWORD>(time >> 32)};
        SYSTEMTIME fields{};
        if (!FileTimeToSystemTime(&fileTime, &fields))
          throw Stop{false, "Guest supplied an invalid time for calendar conversion."};
        const std::array words{fields.wYear, fields.wMonth, fields.wDay, fields.wHour,
            fields.wMinute, fields.wSecond, fields.wMilliseconds, fields.wDayOfWeek};
        auto output = memory.View(b, sizeof(words));
        for (size_t i = 0; i < words.size(); ++i) {
          output[i * 2] = static_cast<uint8_t>(words[i] >> 8);
          output[i * 2 + 1] = static_cast<uint8_t>(words[i]);
        }
      }
    } else if (name == "RtlTimeFieldsToTime") {
      ctx.r3.u64 = 0;
      if (a && b) {
        const auto input = memory.View(a, 16);
        const auto word = [&](size_t i) { return static_cast<WORD>(input[i * 2] << 8 | input[i * 2 + 1]); };
        const SYSTEMTIME fields{word(0), word(1), word(7), word(2), word(3), word(4), word(5), word(6)};
        FILETIME fileTime{};
        if (SystemTimeToFileTime(&fields, &fileTime)) {
          StoreQword(b, uint64_t(fileTime.dwHighDateTime) << 32 | fileTime.dwLowDateTime);
          ctx.r3.u64 = 1;
        }
      }
    } else if (name == "RtlRaiseException") {
      const auto record = memory.View(a, 0x50);
      const auto code = ReadBe32(record);
      constexpr uint32_t kThreadNameException = 0x406D1388;
      if (code != kThreadNameException || ReadBe32(record, 16) != 4 || ReadBe32(record, 20) != 0x1000)
        throw Stop{false, std::format("Guest exception 0x{:08X} at LR 0x{:08X} requires exception dispatch.", code, ctx.lr)};
      const auto id = ReadBe32(record, 28);
      const auto threadName = ReadString(ReadBe32(record, 24));
      std::cout << std::format("Guest thread {} requested debug name {}.\n",
          id == UINT32_MAX ? current->id : id, threadName);
    } else if (name == "RtlInitAnsiString") {
      if (a) {
        uint32_t length = 0;
        if (b) {
          while (length < 0xFFFE && uint64_t(b) + length <= UINT32_MAX &&
                 memory.View(b + length, 1).front())
            ++length;
        }
        auto output = memory.View(a, 8);
        WriteBe32(output, (length << 16) | (b ? length + 1 : 0));
        WriteBe32(output, b, sizeof(uint32_t));
      }
    } else if (name == "RtlNtStatusToDosError") {
      using ConvertStatus = ULONG(NTAPI*)(LONG);
      static const auto convert = reinterpret_cast<ConvertStatus>(
          GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlNtStatusToDosErrorNoTeb"));
      if (!a || (a & 0x20000000)) {
        ctx.r3.u64 = a;
      } else if ((a >> 16) == 0x8007 || (a >> 16) == 0xC001) {
        ctx.r3.u64 = a & 0xFFFF;
      } else {
        if (!convert) throw std::runtime_error("Could not initialize NT status conversion.");
        ctx.r3.u64 = convert(std::bit_cast<LONG>(a));
      }
    } else if (name == "RtlImageXexHeaderField") {
      ctx.r3.u64 = a == kHeaders ? tu1.HeaderField(b, a) : 0;
    } else if (name == "XexCheckExecutablePrivilege") {
      ctx.r3.u64 = (a < 32) && (tu1.HeaderField(XEX_HEADER_SYSTEM_FLAGS, 0) & (1u << a));
    } else if (name == "XGetAVPack") {
      ctx.r3.u64 = 6;  // Offline HDTV-capable console profile.
    } else if (name == "XGetGameRegion") {
      ctx.r3.u64 = 0xFFFF;  // Region-neutral game services for the offline profile.
    } else if (name == "XGetLanguage") {
      ctx.r3.u64 = kConsoleLanguageEnglish;
    } else if (name == "KeGetCurrentProcessType") {
      ctx.r3.u64 = 2;
    } else if (name == "KeQueryPerformanceFrequency") {
      ctx.r3.u64 = kTimeBaseHz;
    } else if (name == "RtlUnicodeToMultiByteN" || name == "RtlMultiByteToUnicodeN") {
      const bool toUnicode = name == "RtlMultiByteToUnicodeN";
      const size_t units = toUnicode ? std::min(b / 2, ctx.r7.u32) : std::min(b, ctx.r7.u32 / 2);
      if (units) {
        const auto input = memory.View(ctx.r6.u32, units * (toUnicode ? 1 : 2));
        auto output = memory.View(a, units * (toUnicode ? 2 : 1));
        for (size_t i = 0; i < units; ++i) {
          if (toUnicode) {
            output[2 * i] = 0;
            output[2 * i + 1] = input[i];
          } else {
            output[i] = input[2 * i] ? static_cast<uint8_t>('?') : input[2 * i + 1];
          }
        }
      }
      if (c) Store(c, static_cast<uint32_t>(units * (toUnicode ? 2 : 1)));
      ctx.r3.u64 = 0;
    } else if (name == "FscSetCacheElementCount") {
      // No file-cache workers are needed before the smoke checkpoint.
      ctx.r3.u64 = 0;
    } else if (name == "NtAllocateVirtualMemory") {
      ctx.r3.u64 = Allocate(a, b, c, ctx.r6.u32);
    } else if (name == "NtFreeVirtualMemory") {
      ctx.r3.u64 = Free(a, b, c);
    } else if (name == "NtQueryVirtualMemory") {
      ctx.r3.u64 = Query(a, b);
    } else if (name == "KeAcquireSpinLockAtRaisedIrql" || name == "KeReleaseSpinLockFromRaisedIrql" ||
               name == "KfAcquireSpinLock" || name == "KfReleaseSpinLock") {
      constexpr uint32_t kDispatchIrql = 2;
      const bool acquire = name == "KeAcquireSpinLockAtRaisedIrql" || name == "KfAcquireSpinLock";
      if ((a & 3) || Load(a) != (acquire ? 0u : 1u))
        throw Stop{false, "GPU bootstrap spin lock has an unexpected owner."};
      if (name == "KfAcquireSpinLock") {
        ctx.r3.u64 = current->irql;
        current->irql = std::max(current->irql, kDispatchIrql);
      } else if (name == "KfReleaseSpinLock") {
        if (b > current->irql) throw Stop{false, "Spin lock release cannot raise the guest IRQL."};
        current->irql = b;
      }
      Store(a, acquire ? 1u : 0u);
    } else if (name == "KeEnterCriticalRegion" || name == "KeLeaveCriticalRegion") {
      const auto address = current->thread + kThreadApcDisable;
      const auto disabled = Load(address);
      if (name == "KeEnterCriticalRegion") {
        if (disabled == 0x80000000) throw Stop{false, "Guest APC disable count overflowed."};
        Store(address, disabled - 1);
      } else {
        if (!(disabled & 0x80000000)) throw Stop{false, "Guest left a critical region it did not enter."};
        Store(address, disabled + 1);
      }
    } else if (name == "RtlFillMemoryUlong") {
      const auto length = b & ~3u;
      if (length) {
        auto data = memory.View(a, length);
        for (size_t offset = 0; offset < data.size(); offset += sizeof(uint32_t)) WriteBe32(data, c, offset);
      }
    } else if (name == "RtlInitializeCriticalSection" || name == "RtlInitializeCriticalSectionAndSpinCount") {
      const bool setSpin = name == "RtlInitializeCriticalSectionAndSpinCount";
      InitializeCriticalSection(a, setSpin ? b : 0);
      if (setSpin) ctx.r3.u64 = 0;
    } else if (name == "RtlEnterCriticalSection" || name == "RtlTryEnterCriticalSection" ||
               name == "RtlLeaveCriticalSection") {
      auto lock = memory.View(a, 28);
      const bool tryEnter = name == "RtlTryEnterCriticalSection";
      const bool enter = name != "RtlLeaveCriticalSection";
      auto owner = ReadBe32(lock, 24);
      if (enter && owner && owner != current->thread) {
        if (tryEnter) {
          ctx.r3.u64 = 0;
          return;
        }
        current->waiting_lock = a;
        ParkFiber();
        owner = ReadBe32(lock, 24);
      }
      const auto recursion = ReadBe32(lock, 20);
      if ((enter && owner && owner != current->thread) || (!enter && (owner != current->thread || !recursion)))
        throw Stop{false, "Unexpected guest critical-section ownership."};
      const auto depth = enter ? recursion + 1 : recursion - 1;
      WriteBe32(lock, depth - 1, 16);
      WriteBe32(lock, depth, 20);
      WriteBe32(lock, depth ? current->thread : 0, 24);
      if (tryEnter) ctx.r3.u64 = 1;
    } else if (name == "NtCreateMutant" || name == "NtCreateEvent") {
      const bool mutant = name == "NtCreateMutant";
      if (!mutant && c > 1) {
        ctx.r3.u64 = kInvalid;
        return;
      }
      const auto kind = mutant ? WaitKind::Mutant :
          (c == 0 ? WaitKind::NotificationEvent : WaitKind::SynchronizationEvent);
      ctx.r3.u64 = CreateWaitObject(a, b, kind, mutant ? c != 0 : ctx.r6.u32 != 0);
    } else if (name == "KeTlsAlloc") {
      const auto free = std::ranges::find(tls_used, uint8_t{0});
      ctx.r3.u64 = free == tls_used.end() ? UINT32_MAX : static_cast<uint32_t>(free - tls_used.begin());
      if (free != tls_used.end()) *free = 1;
    } else if (name == "KeTlsGetValue" || name == "KeTlsSetValue" || name == "KeTlsFree") {
      ctx.r3.u64 = 0;
      if (a < tls_used.size() && tls_used[a]) {
        const auto slot = current->tls + a * 4;
        if (name == "KeTlsGetValue") {
          ctx.r3.u64 = Load(slot);
        } else {
          if (name == "KeTlsFree") {
            tls_used[a] = 0;
            for (const auto& thread : threads) Store(thread.tls + a * 4, 0);
          } else {
            Store(slot, b);
          }
          ctx.r3.u64 = 1;
        }
      }
    } else if (name == "XAudioGetSpeakerConfig") {
      constexpr uint32_t kStereoSpeakerConfig = 0x00010001;
      if (a) Store(a, kStereoSpeakerConfig);
      ctx.r3.u64 = a ? 0 : 87;
    } else if (name == "XAudioEnableDucker") {
      // There are no console system audio sources competing with the offline title mix.
      ctx.r3.u64 = 0;
    } else if (name == "XAudioGetVoiceCategoryVolume" || name == "XAudioGetVoiceCategoryVolumeChangeMask") {
      const auto volume = name == "XAudioGetVoiceCategoryVolume";
      if (b) Store(b, volume ? std::bit_cast<uint32_t>(1.0f) : 0);
      ctx.r3.u64 = b ? 0 : 87;
    } else if (name == "XAudioRegisterRenderDriverClient") {
      ctx.r3.u64 = RegisterAudioClient(a, b);
    } else if (name == "XAudioSubmitRenderDriverFrame" || name == "XAudioUnregisterRenderDriverClient") {
      const auto slot = a ^ kAudioClientHandle;
      if (slot >= audio_clients.size() || !audio_clients[slot]) {
        ctx.r3.u64 = kInvalidHandle;
      } else if (name == "XAudioSubmitRenderDriverFrame") {
        SubmitAudioFrame(*audio_clients[slot], b);
        ctx.r3.u64 = 0;
      } else {
        audio_clients[slot].reset();
        ctx.r3.u64 = 0;
      }
    } else if (name == "XamAlloc") {
      ctx.r3.u64 = uint32_t(E_INVALIDARG);
      if (!a && c && b <= INT32_MAX) {
        Store(c, 0);
        uint32_t address = 0, bytes = std::max(b, 1u);
        const auto status = AllocateRegion(address, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!status) {
          allocations.at(address).xam_heap = true;
          Store(c, address);
        }
        ctx.r3.u64 = status ? uint32_t(E_OUTOFMEMORY) : 0;
      }
    } else if (name == "XamFree") {
      ctx.r3.u64 = 0;
      if (a) {
        const auto region = allocations.find(a);
        if (region == allocations.end() || !region->second.xam_heap) {
          ctx.r3.u64 = uint32_t(E_INVALIDARG);
        } else {
          memory.Decommit(a, region->second.end - a);
          allocations.erase(region);
        }
      }
    } else if (name == "XMsgInProcessCall" && a == 0xFC && b == 0x58004) {
      const auto bytes = ctx.r6.u32;
      ctx.r3.u64 = uint32_t(E_INVALIDARG);
      if (c && (!bytes || bytes == sizeof(uint32_t))) {
        Store(c, 0);
        ctx.r3.u64 = 0x80151802;  // No Xbox Live connection.
      }
    } else if (name == "XMsgInProcessCall" && a == 0xFC && b == 0x58046) {
      // Acknowledge the startup configuration. Sign-in remains offline.
      ctx.r3.u64 = c && ctx.r6.u32 ? 0 : uint32_t(E_INVALIDARG);
    } else if (name == "XMsgStartIORequest" && a == 0xFB && b == 0xB0006) {
      // User presence contexts have no network recipient in offline sessions.
      const auto request = ctx.r6.u32;
      const auto size = ctx.r7.u32;
      const auto status = !request || size != 24 || Load(request) >= 4 ? uint32_t(E_INVALIDARG) : 0;
      ctx.r3.u64 = CompleteXamRequest(c, status, status ? UINT32_MAX : 0);
    } else if (name == "XamNotifyCreateListener") {
      const auto mask = ctx.r3.u64;
      ctx.r3.u64 = mask ? CreateNotificationListener(mask) : 0;
    } else if (name == "XNotifyGetNext") {
      ctx.r3.u64 = ReadNotification(a, b, c, ctx.r6.u32);
    } else if (name == "XNotifyPositionUI") {
      // The headless runtime has no system notification overlay to position.
    } else if (name == "XamUserReadProfileSettings") {
      ctx.r3.u64 = ReadOfflineProfile(ctx);
    } else if (name == "XamUserCreateAchievementEnumerator") {
      const auto count = ctx.r8.u32, size = ctx.r9.u32, handle = ctx.r10.u32;
      if (size) Store(size, 0);
      if (handle) Store(handle, 0);
      ctx.r3.u64 = b >= 4 || !count || !size || !handle ? ERROR_INVALID_PARAMETER : ERROR_NO_SUCH_USER;
    } else if (name == "XamUserGetSigninState") {
      ctx.r3.u64 = 0;
    } else if (name == "XamUserGetSigninInfo" || name == "XamUserGetXUID") {
      if (c) {
        const size_t size = name == "XamUserGetSigninInfo" ? 40 : sizeof(uint64_t);
        std::ranges::fill(memory.View(c, size), 0);
      }
      ctx.r3.u64 = !c || a >= 4 ? uint32_t(E_INVALIDARG) :
          static_cast<uint32_t>(HRESULT_FROM_WIN32(ERROR_NO_SUCH_USER));
    } else if (name == "XamUserGetName") {
      if (b && c) memory.View(b, 1).front() = 0;
      ctx.r3.u64 = !b || !c || a >= 4 ? uint32_t(E_INVALIDARG) :
          static_cast<uint32_t>(HRESULT_FROM_WIN32(ERROR_NO_SUCH_USER));
    } else if (name == "XamUserGetDeviceContext") {
      if (c) Store(c, 0);
      ctx.r3.u64 = !c ? uint32_t(E_INVALIDARG) : (!a || (a & 0xFF) == 0xFF) ? 0 :
          static_cast<uint32_t>(HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED));
    } else if (name == "XamVoiceSetMicArrayIdleUsers") {
      ctx.r3.u64 = static_cast<uint32_t>(HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED));
    } else if (name == "XamVoiceIsActiveProcess" || name == "XamVoiceHeadsetPresent") {
      ctx.r3.u64 = 0;
    } else if (name == "XamVoiceCreate") {
      if (c) Store(c, 0);
      ctx.r3.u64 = ERROR_ACCESS_DENIED;
    } else if (name == "XamInputGetState" || name == "XamInputGetCapabilities" || name == "XamInputSetState") {
      ctx.r3.u64 = Controller(name, a, b, c);
    } else if (name == "NetDll_XNetSetSystemLinkPort") {
      constexpr uint32_t kAddressFamilyUnavailable = 10047;
      ctx.r3.u64 = kAddressFamilyUnavailable;
    } else if (name == "XamGetSystemVersion") {
      ctx.r3.u64 = tu1.xam_version;
    } else if (name == "NetDll_XNetStartup" || name == "NetDll_XNetStartupEx" || name == "NetDll_XNetCleanup" ||
               name == "NetDll_WSACleanup" || name == "NetDll_XNetGetEthernetLinkStatus") {
      ctx.r3.u64 = 0;
    } else if (name == "NetDll_XNetGetTitleXnAddr") {
      if (b) std::ranges::fill(memory.View(b, 36), 0);
      ctx.r3.u64 = 1;  // XNET_GET_XNADDR_NONE.
    } else if (name == "NetDll_WSAStartup" || name == "NetDll_WSAStartupEx") {
      constexpr uint32_t kVersionUnsupported = 10092;
      const auto version = ctx.r4.u16;
      const auto major = version & 0xFF;
      ctx.r3.u64 = kVersionUnsupported;
      if (c && major >= 1 && major <= 2) {
        const uint16_t supported = major == 1 ? 0x0101 : 0x0202;
        const auto negotiated = std::min(version, supported);
        auto data = memory.View(c, 400);
        std::ranges::fill(data, 0);
        WriteBe32(data, uint32_t(negotiated) << 16 | 0x0202);
        ctx.r3.u64 = 0;
      }
    } else if (name == "NetDll_socket") {
      current->network_error = 10050;  // WSAENETDOWN.
      ctx.r3.u64 = UINT32_MAX;
    } else if (name == "NetDll_WSAGetLastError") {
      ctx.r3.u64 = current->network_error;
    } else if (name == "NetDll_WSASetLastError") {
      current->network_error = b;
    } else if (name == "XamContentGetLicenseMask") {
      if (b) throw Stop{false, "Overlapped XAM license queries require guest I/O completion."};
      if (a) Store(a, 0);  // The mounted disc carries no digital entitlements.
      ctx.r3.u64 = a ? 0 : ERROR_INVALID_PARAMETER;
    } else if (name == "XamLoaderGetLaunchDataSize") {
      if (a) Store(a, 0);
      ctx.r3.u64 = a ? kNotFound : 87;
    } else if (name == "XamLoaderGetLaunchData") {
      ctx.r3.u64 = kNotFound;
    } else if (name == "XexGetModuleSection") {
      constexpr uint32_t kStatusNotFound = 0xC0000225;
      const auto size = ctx.r6.u32;
      ctx.r3.u64 = kInvalidHandle;
      if (a == kModule) {
        if (!b || !c || !size) {
          ctx.r3.u64 = kInvalid;
        } else {
          const auto resourceName = ReadString(b);
          const auto resource = tu1.FindXexResource(resourceName);
          ctx.r3.u64 = kStatusNotFound;
          if (resource) {
            memory.View(c, sizeof(uint32_t));
            memory.View(size, sizeof(uint32_t));
            Store(c, resource->address);
            Store(size, resource->size);
            ctx.r3.u64 = 0;
            std::cout << std::format("Resolved XEX resource {} at 0x{:08X}, {} bytes.\n",
                resourceName, resource->address, resource->size);
          } else {
            std::cout << std::format("XEX resource {} is absent from the TU1 image.\n", resourceName);
          }
        }
      } else if (a == kXamModule || a == kKernelModule) {
        ctx.r3.u64 = kStatusNotFound;
      }
    } else if (name == "XexLoadImage" || name == "XexGetModuleHandle") {
      const auto module = a ? ReadString(a) : std::string("default.xex");
      const auto handle = ModuleHandle(module);
      if (name == "XexLoadImage" && !handle)
        throw Stop{false, std::format("Guest module load requested for {}.", module)};
      const auto output = name == "XexLoadImage" ? ctx.r6.u32 : b;
      if (output) Store(output, handle);
      ctx.r3.u64 = output && handle ? 0 : kNotFound;
    } else if (name == "XexGetProcedureAddress") {
      if (!c || (a != kKernelModule && a != kXamModule)) {
        ctx.r3.u64 = kInvalid;
      } else {
        const auto address = ResolveExport(a == kKernelModule, b);
        Store(c, address);
        ctx.r3.u64 = address ? 0 : 0xC000007A;
      }
    } else if (name == "ExRegisterTitleTerminateNotification") {
      const auto registration = memory.View(a, 16);
      const auto routine = ReadBe32(registration);
      if (b) {
        if ((routine & 3) || !FindFunction(routine))
          throw Stop{false, std::format("Invalid guest title termination callback 0x{:08X}.", routine)};
        const auto priority = ReadBe32(registration, 4);
        title_terminate_notifications.push_back({routine, priority});
        std::cout << std::format("Registered guest title termination callback 0x{:08X} at priority {}.\n",
            routine, priority);
      } else {
        const auto it = std::ranges::find(title_terminate_notifications, routine, &TitleTerminateNotification::routine);
        if (it != title_terminate_notifications.end()) title_terminate_notifications.erase(it);
      }
    } else if (name == "XexUnloadImage" && (a == kKernelModule || a == kXamModule)) {
      ctx.r3.u64 = 0;  // Built-in system modules stay resident.
    } else if (name == "XamPartyGetUserList") {
      ctx.r3.u64 = 0x807D0003;  // No Xbox Live party in the offline profile.
    } else {
      throw Stop{false, std::format("Unimplemented startup import {} at LR 0x{:08X}.", name, ctx.lr)};
    }
  }

  GuestMemory memory;
  size_t mapped_functions = 0, function_imports = 0, variable_imports = 0;
  uint64_t TimeBase() const {
    return std::chrono::duration_cast<GuestTicks>(std::chrono::steady_clock::now() - start_time).count();
  }

 private:
  std::string ReadAnsiString(uint32_t address);
  uint32_t Controller(std::string_view name, uint32_t index, uint32_t flags, uint32_t guest);
  uint32_t ReadOfflineProfile(const PPCContext& ctx);
  uint32_t CompleteXamRequest(uint32_t overlapped, uint32_t status, uint32_t length);
  uint32_t CreateNotificationListener(uint64_t mask);
  uint32_t ReadNotification(uint32_t handle, uint32_t match, uint32_t outputId, uint32_t outputValue);
  std::filesystem::path ResolveDiscPath(uint32_t root, std::string_view path);
  uint32_t OpenDisc(uint32_t output, uint32_t access, uint32_t attributes, uint32_t io,
                    uint32_t disposition, uint32_t options);
  uint32_t QueryDiscDirectory(const PPCContext& ctx);
  uint32_t DiscInformation(uint32_t file, uint32_t io, uint32_t buffer, uint32_t size, uint32_t type, bool set);
  uint32_t ReadDisc(const PPCContext& ctx);
  uint32_t CompleteIo(uint32_t io, uint32_t status, uint32_t information = 0) {
    if (io) {
      const auto result = memory.View(io, 8);
      WriteBe32(result, status);
      WriteBe32(result, information, sizeof(uint32_t));
    }
    return status;
  }
  GuestThread& AddThread(uint32_t startup, uint32_t entry, uint32_t argument, uint32_t stackSize, uint32_t flags);
  void InitializeThread(GuestThread& thread);
  void ExecuteGpuRing(uint32_t writeIndex);
  void BuildGpuPresent(const PPCContext& ctx);
  void InitializeCriticalSection(uint32_t address, uint32_t spinCount) {
    auto lock = memory.View(address, 28);
    std::ranges::fill(lock, 0);
    lock[0] = 1;
    lock[1] = static_cast<uint8_t>(std::min<uint64_t>(255, (uint64_t(spinCount) + 255) >> 8));
    WriteBe32(lock, UINT32_MAX, 16);
  }
  void ExecuteGpuDraw(uint32_t control, uint32_t payloadWords, std::span<const uint8_t> commands, uint32_t packetIndex);
  void CaptureGpuDraw(std::span<const uint8_t> commands, uint32_t packetIndex, const std::filesystem::path& destination) const;
  void DispatchGpuInterrupt(uint32_t mask, uint32_t source = 1);
  void AdvanceVblank(Clock::time_point now);
  void YieldAtGuestBoundary();
  uint32_t ReadGpuMemoryWord(uint32_t address) const;
  void WriteGpuMemoryWord(uint32_t address, uint32_t value);
#ifdef WRATHFALL_VULKAN_FIRST_FRAME
  void RenderDepth(uint32_t surface);
  void RenderVideo(uint32_t surface);
  void ResolveColor(uint32_t surface);
  bool TryClearZeroColorRectangles(uint32_t surface, uint32_t vertices);
  void PresentFrame(uint32_t physical, uint32_t width, uint32_t height);
#endif
  void SetGpuPacketRegister(uint32_t reg, uint32_t value);
  uint32_t ExecuteGpuPacket(std::span<const uint8_t> bytes, uint32_t index, uint32_t remaining,
                            uint32_t mask, uint32_t depth, uint32_t& budget);
  uint32_t GpuPacketRegister(uint32_t reg) const;
  [[noreturn]] void StopAfterAccessViolation(const GuestThread& thread, const PPCContext& ctx,
                                            const GuestAccessViolation& violation);
  void UpdateProcessor(const GuestThread& thread);
  void SetThreadState(const GuestThread& thread, ThreadState state) {
    memory.View(thread.thread + 0x6C, 1).front() = static_cast<uint8_t>(state);
  }
  static void WINAPI FiberMain(void* data);
  bool Ready(GuestThread& thread);
  void ParkFiber();
  uint32_t CreateThread(const PPCContext& ctx);
  uint32_t ResumeThread(uint32_t handle, uint32_t output);
  uint32_t RegisterAudioClient(uint32_t descriptor, uint32_t output);
  void SubmitAudioFrame(AudioClient& client, uint32_t address);
  void RunAudioClient(GuestThread& thread);
  uint32_t WaitForObject(WaitObject& object, uint32_t address, bool alertable, uint32_t timeout);
  uint32_t WaitForGuestObjects(uint32_t count, uint32_t addresses, uint32_t type, bool alertable, uint32_t timeout,
                              bool direct);
  uint32_t WaitForObjects(GuestWait wait, bool alertable, uint32_t timeout, const std::string& description);
  WaitObject& GuestEvent(uint32_t address);
  using Interval = std::chrono::duration<int64_t, std::ratio<1, 10000000>>;
  uint64_t SystemTime() const { return system_time_at_start + TimeBase() / (kTimeBaseHz / 10000000); }
  uint64_t DelayTicks(uint64_t value) const {
    if (value >> 63) return uint64_t{0} - value;
    const auto now = SystemTime();
    return value > now ? value - now : 0;
  }
  Interval ReadDelay(uint32_t interval);
  bool CloseObject(uint32_t handle);
  uint32_t DuplicateObject(uint32_t handle, uint32_t output, uint32_t options);
  uint32_t ObjectHandle(uint32_t handle) const {
    if (handle == kCurrentThreadHandle && current) return current->handle;
    const auto it = object_aliases.find(handle);
    return it == object_aliases.end() ? handle : it->second;
  }
  WaitObject* FindObject(uint32_t handle) {
    const auto original = ObjectHandle(handle);
    const auto it = objects.find(original);
    return it == objects.end() || (original == handle && it->second.closed) ? nullptr : &it->second;
  }
  bool CanAcquire(const WaitObject& object, const GuestThread& thread);
  void ConsumeWaitObject(WaitObject& object, const GuestThread& thread);
  std::optional<uint32_t> TryAcquire(GuestWait wait, const GuestThread& thread);

  PPCFunc* FindFunction(uint32_t address) {
    if ((address & 3) || address < PPC_CODE_BASE || uint64_t(address) >= PPC_CODE_BASE + PPC_CODE_SIZE)
      return nullptr;
    return PPC_LOOKUP_FUNC(memory.base(), address);
  }

  uint32_t Load(uint32_t address) { return ReadBe32(memory.View(address, 4)); }
  void Store(uint32_t address, uint32_t value) { WriteBe32(memory.View(address, 4), value); }
  uint64_t LoadQword(uint32_t address) {
    const auto bytes = memory.View(address, sizeof(uint64_t));
    return uint64_t(ReadBe32(bytes)) << 32 | ReadBe32(bytes, sizeof(uint32_t));
  }
  void StoreQword(uint32_t address, uint64_t value) {
    const auto bytes = memory.View(address, sizeof(uint64_t));
    WriteBe32(bytes, static_cast<uint32_t>(value >> 32));
    WriteBe32(bytes, static_cast<uint32_t>(value), sizeof(uint32_t));
  }

  uint32_t ReadXConfig(uint16_t category, uint16_t setting, uint32_t output, uint16_t size, uint32_t requiredSize) {
    constexpr uint16_t kSecured = 2;
    constexpr uint32_t kInvalidCategory = 0xC00000EF, kInvalidSetting = 0xC00000F0;
    uint32_t value = 0, status = 0;
    uint16_t valueSize = sizeof(uint32_t);
    if (category == kXConfigUser) {
      switch (setting) {
        case 1: case 4: case 5: case 6: case 7:  // UTC has no bias or daylight-saving transitions.
        case 0xC: break;
        case 2: case 3: value = 0x55544300; break;  // "UTC" in the four-byte name field.
        case 9: value = kConsoleLanguageEnglish; break;
        case kXConfigUserVideoFlags: value = kVideoWidescreen ? kXConfigWidescreen : 0; break;
        case 0xE: value = 103; valueSize = 1; break;  // United States.
        default: status = kInvalidSetting; break;
      }
    } else if (category == kSecured) {
      if (setting == 2) value = 0x00001000;  // North American AV region.
      else status = kInvalidSetting;
    } else {
      status = kInvalidCategory;
    }
    auto length = requiredSize ? memory.View(requiredSize, sizeof(uint16_t)) : std::span<uint8_t>{};
    if (!status) {
      if (output) {
        if (size < valueSize) status = kBufferTooSmall;
        else if (valueSize == 1) memory.View(output, 1).front() = static_cast<uint8_t>(value);
        else Store(output, value);
      } else if (size) {
        status = kInvalidParameter3;
      }
    }
    if (!length.empty()) {
      length[0] = 0;
      length[1] = status ? 0 : static_cast<uint8_t>(valueSize);
    }
    return status;
  }

  void InitializeGraphics(uint32_t options, GraphicsCallback callback, uint32_t pfp, uint32_t me) {
    if ((callback.routine && !FindFunction(callback.routine)) || !pfp || !me || ((pfp | me) & 3))
      throw Stop{false, "Invalid GPU engine startup callback or microcode pointer."};
    memory.View(pfp, sizeof(uint32_t));
    memory.View(me, sizeof(uint32_t));
    // The headless runtime records engine setup without executing Xenos microcode.
    graphics = GraphicsEngines{options, pfp, me, callback};
    std::cout << std::format(
        "Headless graphics engines registered with options 0x{:08X}, callback 0x{:08X} (context 0x{:08X}), "
        "PFP input 0x{:08X}, ME input 0x{:08X}.\n",
        graphics->options, graphics->initialize.routine, graphics->initialize.context, graphics->pfp, graphics->me);
  }

  uint32_t AllocatePhysical(uint32_t size, uint32_t protection, uint32_t min, uint32_t max, uint32_t alignment) {
    using Page = GuestMemory::PhysicalPage;
    constexpr uint32_t pageFlags = kMemLargePages | kMem16MiBPages;
    // Accept Xbox cache modifiers on shared RAM. Host GPU cache behavior is handled separately.
    constexpr uint32_t cacheFlags = GuestMemory::kCacheHints;
    const auto access = protection & ~(pageFlags | cacheFlags);
    if ((access != PAGE_READONLY && access != PAGE_READWRITE) || (protection & pageFlags) == pageFlags)
      return 0;
    auto page = Page::Small;
    if (protection & kMemLargePages) page = Page::Large;
    if (protection & kMem16MiBPages) page = Page::Huge;
    return memory.AllocatePhysical(size, min, max, alignment, page, access == PAGE_READWRITE, protection & cacheFlags);
  }

  void WriteVideoMode(uint32_t output) {
    // Both Xbox exports write the same 48-byte X_VIDEO_MODE structure.
    constexpr std::array<uint32_t, 12> mode{
        kVideoWidth, kVideoHeight,         // Display dimensions.
        0, kVideoWidescreen, 1,             // Interlaced, widescreen, HD.
        std::bit_cast<uint32_t>(kVideoRefreshRate), 1,  // Refresh in Hz, NTSC.
        0x4A, 1, 0, 0, 0,                  // Reserved fields from the reference profile.
    };
    auto buffer = memory.View(output, mode.size() * sizeof(uint32_t));
    for (size_t i = 0; i < mode.size(); ++i)
      WriteBe32(buffer, mode[i], i * sizeof(uint32_t));
  }

  void WriteDisplayInformation(uint32_t output) {
    auto info = memory.View(output, 0x58);
    std::ranges::fill(info, 0);
    const auto half = [&info](size_t offset, uint16_t value) {
      info[offset] = static_cast<uint8_t>(value >> 8);
      info[offset + 1] = static_cast<uint8_t>(value);
    };
    half(0x00, kVideoWidth);
    half(0x02, kVideoHeight);
    WriteBe32(info, kVideoWidth, 0x10);   // Scaler source right.
    WriteBe32(info, kVideoHeight, 0x14);  // Scaler source bottom.
    WriteBe32(info, kVideoWidth, 0x18);
    WriteBe32(info, kVideoHeight, 0x1C);
    WriteBe32(info, 1, 0x20);
    WriteBe32(info, 1, 0x30);
    half(0x40, kVideoWidth / 4);
    half(0x42, kVideoHeight / 4);
    half(0x44, kVideoWidth / 4);
    half(0x46, kVideoHeight / 4);
    half(0x48, kVideoWidth);
    half(0x4A, kVideoHeight);
    WriteBe32(info, std::bit_cast<uint32_t>(kVideoRefreshRate), 0x4C);
    half(0x56, kVideoWidth);
  }

  uint32_t CreateWaitObject(uint32_t output, uint32_t attrs, WaitKind kind,
                            uint32_t initialState, uint32_t limit = 0) {
    if (!output) return kInvalid;
    if (attrs) {
      const auto attributes = memory.View(attrs, 12);
      if (ReadBe32(attributes) || ReadBe32(attributes, 4))
        throw Stop{false, "Named kernel objects are outside the bootstrap profile."};
    }
    Store(output, next_handle);
    const auto owner = kind == WaitKind::Mutant && initialState ? current->thread : 0;
    objects.emplace(next_handle, WaitObject{kind, initialState, owner, false, 0, limit});
    next_handle += 4;
    return 0;
  }

  uint32_t ModuleHandle(std::string_view name) {
    if (name == "default.xex" || name == "game:\\default.xex") return kModule;
    if (name == "xboxkrnl.exe") return kKernelModule;
    if (name == "xam.xex") return kXamModule;
    return 0;
  }

  uint32_t ResolveExport(bool kernel, uint32_t ordinalOrName) {
    const std::span<const Export> catalog = kernel ? std::span<const Export>(kernel_exports)
                                                   : std::span<const Export>(xam_exports);
    const std::string name = ordinalOrName > 0xFFFF ? ReadString(ordinalOrName) : std::string{};
    const auto target = std::ranges::find_if(catalog, [&](const Export& entry) {
      return name.empty() ? entry.ordinal == ordinalOrName : entry.name == name;
    });
    if (target == catalog.end()) return 0;
    const auto imported = std::ranges::find_if(tu1.imports, [&](const Tu1Image::Import& entry) {
      return entry.kernel == kernel && entry.ordinal == target->ordinal;
    });
    if (imported != tu1.imports.end()) return Load(imported->slot);
    if (!target->function || target->ordinal >= 0x4000) return 0;
    const auto address = (kernel ? kDynamicKernel : kDynamicXam) + target->ordinal * 4;
    dynamic_imports.emplace(address, target->name);
    return address;
  }

  std::string ReadString(uint32_t address) {
    std::string result;
    for (uint64_t offset = 0; address && offset < 256 && uint64_t(address) + offset <= UINT32_MAX; ++offset) {
      const auto byte = memory.View(static_cast<uint32_t>(address + offset), 1).front();
      if (!byte) return result;
      if (byte < 0x20 || byte > 0x7E) break;
      result += static_cast<char>(byte);
    }
    throw Stop{false, "Invalid guest module name."};
  }

  auto Region(uint32_t address) {
    auto it = allocations.upper_bound(address);
    if (it == allocations.begin()) return allocations.end();
    --it;
    return address < it->second.end ? it : allocations.end();
  }

  uint32_t Allocate(uint32_t basePtr, uint32_t sizePtr, uint32_t flags, uint32_t protection) {
    if (!basePtr || !sizePtr) return kInvalid;
    auto address = Load(basePtr), bytes = Load(sizePtr);
    const auto status = AllocateRegion(address, bytes, flags, protection);
    if (!status) {
      Store(basePtr, address);
      Store(sizePtr, bytes);
    }
    return status;
  }

  uint32_t AllocateRegion(uint32_t& base, uint32_t& bytes, uint32_t flags, uint32_t protection) {
    constexpr uint32_t supported = MEM_COMMIT | MEM_RESERVE | MEM_TOP_DOWN | kMemNoZero | kMemLargePages | kMemHeap;
    if (protection != PAGE_READWRITE || (flags & ~supported) ||
        !(flags & (MEM_COMMIT | MEM_RESERVE)))
      throw Stop{false, std::format("Unsupported guest VM flags 0x{:X}, protection 0x{:X}.", flags, protection)};
    const auto requested = base;
    const int64_t signedSize = static_cast<int32_t>(bytes);
    if (!signedSize) return kInvalid;
    const bool large = requested ? requested >= kLargeVmStart : (flags & kMemLargePages) != 0;
    const auto arenaStart = large ? kLargeVmStart : kVmStart;
    const auto arenaEnd = large ? kVmEnd : kLargeVmStart;
    const auto pageSize = large ? kAllocationGranularity : kPage;
    const auto size = AlignUp(signedSize < 0 ? -signedSize : signedSize, requested ? pageSize : kAllocationGranularity);
    uint64_t address = requested & ~(pageSize - 1);
    if (!requested) {
      address = arenaStart;
      const auto begin = allocations.lower_bound(arenaStart), end = allocations.lower_bound(arenaEnd);
      for (auto it = begin; it != end; ++it) {
        if (address + size <= it->first) break;
        address = AlignUp(it->second.end, kAllocationGranularity);
      }
      if (flags & MEM_TOP_DOWN) {
        uint64_t upper = arenaEnd;
        for (auto it = end; it != begin;) {
          --it;
          if (upper >= size && upper - size >= it->second.end) break;
          upper = it->first;
        }
        address = upper >= size ? (upper - size) & ~(uint64_t(kAllocationGranularity) - 1) : 0;
      }
    }
    if (address < arenaStart || address + size > arenaEnd) return kNoMemory;
    const auto start = static_cast<uint32_t>(address);
    auto existing = Region(start);
    if (existing != allocations.end()) {
      if ((flags & MEM_RESERVE) || address + size > existing->second.end) return kConflict;
    } else {
      const auto next = allocations.lower_bound(start);
      if (next != allocations.end() && address + size > next->first) return kConflict;
    }
    if (flags & MEM_COMMIT) memory.Commit(start, static_cast<size_t>(size));
    if (existing == allocations.end())
      allocations.emplace(start, Allocation{static_cast<uint32_t>(address + size), protection});
    base = start;
    bytes = static_cast<uint32_t>(size);
    return 0;
  }

  uint32_t Free(uint32_t basePtr, uint32_t sizePtr, uint32_t flags) {
    if (!basePtr || !sizePtr) return kInvalid;
    const auto start = Load(basePtr);
    auto region = Region(start);
    if (region == allocations.end()) return kInvalid;
    const auto requested = Load(sizePtr);
    if (flags == MEM_RELEASE && start == region->first && (!requested || requested == region->second.end - start)) {
      memory.Decommit(start, region->second.end - start);
      Store(sizePtr, region->second.end - start);
      allocations.erase(region);
      return 0;
    }
    if (flags == MEM_DECOMMIT && uint64_t(start) + requested <= region->second.end) {
      if (requested) memory.Decommit(start, requested);
      return 0;
    }
    return kInvalid;
  }

  uint32_t Query(uint32_t address, uint32_t output) {
    if (!output || address < kVmStart || address >= kVmEnd) return kInvalid;
    const auto allocation = Region(address);
    std::array<uint32_t, 7> result{};
    if (allocation != allocations.end()) {
      const auto region = memory.Query(address);
      const auto start = std::max<uint64_t>(allocation->first, region.start);
      const auto end = std::min<uint64_t>(allocation->second.end, region.end);
      result = {static_cast<uint32_t>(start), allocation->first, allocation->second.protection,
          static_cast<uint32_t>(end - start), region.state, region.protection, MEM_PRIVATE};
    } else {
      const auto next = allocations.upper_bound(address);
      const auto start = next == allocations.begin() ? kVmStart : std::prev(next)->second.end;
      const auto end = next == allocations.end() ? kVmEnd : next->first;
      result = {start, 0, 0, end - start, MEM_FREE, 0, MEM_PRIVATE};
    }
    auto view = memory.View(output, result.size() * 4);
    for (size_t i = 0; i < result.size(); ++i) WriteBe32(view, result[i], i * 4);
    return 0;
  }

  Tu1Image tu1;
  std::map<uint32_t, Allocation> allocations;
  std::unordered_map<uint32_t, std::string_view> dynamic_imports;
  std::unordered_map<uint32_t, WaitObject> objects;
  std::unordered_map<uint32_t, uint32_t> object_aliases;
  std::unordered_map<uint32_t, GuestTimer> timers;
  std::unordered_map<uint32_t, std::deque<std::pair<uint32_t, uint32_t>>> listeners;
  bool sent_startup_input_notification = false;
  std::filesystem::path disc_root;
  std::unordered_map<uint32_t, DiscHandle> disc_handles;
  std::unordered_map<uint32_t, WaitObject> guest_events;
  std::deque<GuestThread> threads;
  GuestThread* current = nullptr;
  std::optional<GuestThread> interrupt_thread;
  void* dispatcher = nullptr;
  bool shutting_down = false;
  std::exception_ptr failure;
  std::vector<uint8_t> tls_used;
  uint32_t next_handle = 0x100;
  uint64_t import_calls = 0;
  bool physical_allocated = false;
  bool video_flags_read = false;
  std::optional<uint32_t> startup_ring_physical;
  std::optional<std::array<uint8_t, kMeInitWords * sizeof(uint32_t)>> startup_me_init;
  bool gpu_program_counter_read = false;
  bool front_buffer_queued = false;
  uint32_t graphics_dpcs_initialized = 0;
  uint32_t draws_without_surface = 0;
  uint64_t gpu_bin_mask = UINT32_MAX, gpu_bin_select = UINT32_MAX;
  std::optional<GraphicsEngines> graphics;
  std::unordered_map<uint32_t, uint32_t> gpu_registers;
  std::vector<uint32_t> gpu_me_program;
  std::vector<TitleTerminateNotification> title_terminate_notifications;
  std::array<std::optional<AudioClient>, kAudioClientCount> audio_clients;
  std::array<std::vector<uint32_t>, 2> gpu_shader_programs;
  std::filesystem::path draw_capture;
  FrameRun frame_run;
  uint32_t xma_lock_control = 0;
  std::optional<Clock::time_point> next_vblank;
  bool vblank_interrupt_pending = false;
  uint32_t guest_boundary_count = 0;
  Clock::time_point guest_quantum_end{};
#ifdef WRATHFALL_VULKAN_FIRST_FRAME
  std::unique_ptr<VulkanFirstFrame> renderer;
  std::filesystem::path frame_output;
  std::optional<uint32_t> resolved_front_buffer;
  uint32_t gpu_frame_count = 0;
#endif
  const std::chrono::steady_clock::time_point start_time = std::chrono::steady_clock::now();
  const uint64_t system_time_at_start = HostFileTime();
};

thread_local Runtime* active = nullptr;

void Runtime::ExecuteGpuRing(uint32_t writeIndex) {
  if (interrupt_thread && current == &*interrupt_thread)
    throw Stop{false, "The GPU startup interrupt attempted a nested ring submission."};
  if (!graphics->ring) throw Stop{false, "Guest submitted GPU work without a ring buffer."};
  auto& ring = *graphics->ring;
  const auto words = ring.bytes / sizeof(uint32_t);
  if (writeIndex >= words) throw Stop{false, "GPU ring write index exceeds its capacity."};
  const auto bytes = memory.ViewPhysical(ring.physical, ring.bytes);
  const auto mask = static_cast<uint32_t>(words - 1);
  const auto start = ring.read_index;
  const auto initialNoEffectDraws = draws_without_surface;
#ifdef WRATHFALL_VULKAN_FIRST_FRAME
  const auto initialFrameCount = gpu_frame_count;
#endif
  uint32_t budget = 0x100000;
  while (ring.read_index != writeIndex) {
    const auto index = ring.read_index;
    const auto advanced = ExecuteGpuPacket(bytes, index, (writeIndex - index) & mask, mask, 0, budget);
    ring.read_index = (index + advanced) & mask;
  }
  if (ring.writeback)
    WriteBe32(memory.ViewPhysical(ring.writeback->physical, sizeof(uint32_t)), ring.read_index);
  if (start != ring.read_index)
    std::cout << std::format("GPU ring advanced from {} to {}.\n", start, ring.read_index);
  if (auto draws = draws_without_surface - initialNoEffectDraws)
    std::cout << std::format("Completed {} zero-pitch draws with no memory exports.\n", draws);
#ifdef WRATHFALL_VULKAN_FIRST_FRAME
  if (gpu_frame_count != initialFrameCount) {
    if (!ring.writeback || ReadBe32(memory.ViewPhysical(ring.writeback->physical, sizeof(uint32_t))) != writeIndex)
      throw Stop{false, "A Vulkan frame completed without GPU ring writeback."};
    if (!frame_output.empty()) {
      if (gpu_frame_count == 1) renderer->WriteFrame(frame_output);
      if (gpu_frame_count == 2) {
        const auto second = frame_output.stem().wstring() + L"-2" + frame_output.extension().wstring();
        renderer->WriteFrame(frame_output.parent_path() / second);
      }
    }
    auto result = std::format("TU1 completed Vulkan 720p frame {} and published GPU ring read index {}.",
        gpu_frame_count, writeIndex);
    if (frame_run == FrameRun::FirstFrame || (frame_run == FrameRun::SecondFrame && gpu_frame_count >= 2))
      throw Stop{true, std::move(result)};
    if (!next_vblank) next_vblank = Clock::now() + std::chrono::duration_cast<Clock::duration>(kVblankPeriod);
    std::cout << result << '\n';
  }
#endif
}

uint32_t Runtime::ExecuteGpuPacket(std::span<const uint8_t> bytes, uint32_t index, uint32_t remaining,
                                   uint32_t mask, uint32_t depth, uint32_t& budget) {
  const auto word = [&](uint32_t offset) { return ReadBe32(bytes, ((index + offset) & mask) * sizeof(uint32_t)); };
  const auto header = word(0);
  const auto type = header >> 30;
  const auto count = !header || type == 2 ? 0u : type == 1 ? 2u : ((header >> 16) & 0x3FFF) + 1;
  const auto packetWords = count + 1;
  if (packetWords > remaining) throw Stop{false, "Guest submitted a partial GPU packet."};
  if (packetWords > budget) throw Stop{false, "Xenos submission exceeded the offline command budget."};
  budget -= packetWords;
  if (!header || type == 2) return packetWords;

  if (type == 0) {
    const auto reg = header & 0x7FFF;
    const bool repeated = (header & 0x8000) != 0;
    if (reg >= kXenosRegisterCount || (!repeated && count > kXenosRegisterCount - reg))
      throw Stop{false, "Type 0 GPU packet exceeds the Xenos register bank."};
    for (uint32_t i = 0; i < count; ++i) SetGpuPacketRegister(reg + (repeated ? 0 : i), word(i + 1));
  } else if (type == 1) {
    SetGpuPacketRegister(header & 0x7FF, word(1));
    SetGpuPacketRegister((header >> 11) & 0x7FF, word(2));
  } else {
    const auto opcode = (header >> 8) & 0x7F;
    if (opcode == kPm4Nop) return packetWords;
    if ((header & 1) && (!(gpu_bin_mask & gpu_bin_select) || opcode == kPm4HostPresent)) return packetWords;
    if (opcode == kPm4MeInit) {
      gpu_me_program.resize(count);
      for (uint32_t i = 0; i < count; ++i) gpu_me_program[i] = word(i + 1);
      std::cout << std::format("GPU ring consumed ME_INIT with {} payload words.\n", count);
    } else if (opcode == kPm4Indirect || opcode == kPm4IndirectPrefetch) {
      if (count != 2 || depth == 8) throw Stop{false, "Invalid or excessively nested Xenos indirect buffer."};
      const auto physical = word(1) & 0x1FFFFFFF;
      const auto size = word(2);
      if ((physical & 3) || !size || size > 0xFFFFF)
        throw Stop{false, "Invalid Xenos indirect command buffer range."};
      const auto indirect = memory.ViewPhysical(physical, size * sizeof(uint32_t));
      std::cout << std::format("GPU indirect buffer at physical 0x{:08X}, {} words.\n", physical, size);
      for (uint32_t i = 0; i < size;)
        i += ExecuteGpuPacket(indirect, i, size - i, UINT32_MAX, depth + 1, budget);
    } else if (opcode == kPm4InvalidateState || opcode == kPm4WaitIdle) {
      if (count != 1) throw Stop{false, "Invalid Xenos cache or idle packet."};
      // Register state is uncached and this command stream is executed synchronously.
    } else if (opcode >= kPm4BinMaskLow && opcode <= kPm4BinSelectHigh) {
      if (count != 1) throw Stop{false, "Invalid Xenos bin selection packet."};
      auto& target = opcode <= kPm4BinMaskHigh ? gpu_bin_mask : gpu_bin_select;
      const auto shift = (opcode & 1) * 32;
      target = (target & ~(uint64_t(UINT32_MAX) << shift)) | (uint64_t(word(1)) << shift);
    } else if (opcode == kPm4BinMask || opcode == kPm4BinSelect) {
      if (count != 2) throw Stop{false, "Invalid Xenos bin selection packet."};
      auto& target = opcode == kPm4BinMask ? gpu_bin_mask : gpu_bin_select;
      target = (uint64_t(word(1)) << 32) | word(2);
    } else if (opcode == kPm4ImLoad || opcode == kPm4ImLoadImmediate) {
      const bool immediate = opcode == kPm4ImLoadImmediate;
      if (count < 2 || (!immediate && count != 2)) throw Stop{false, "Invalid Xenos shader load payload."};
      const auto source = word(1), startSize = word(2);
      const auto stage = immediate ? source : source & 3;
      const auto shaderWords = startSize & 0xFFFF;
      if (stage >= gpu_shader_programs.size() || !shaderWords || (startSize >> 16) ||
          (immediate && shaderWords != count - 2))
        throw Stop{false, "Unsupported Xenos shader instruction range."};
      auto& program = gpu_shader_programs[stage];
      if (immediate) {
        program.resize(shaderWords);
        for (uint32_t i = 0; i < shaderWords; ++i) program[i] = word(i + 3);
      } else {
        const auto shader = memory.ViewPhysical(source & 0x1FFFFFFC, shaderWords * sizeof(uint32_t));
        program.resize(shaderWords);
        for (uint32_t i = 0; i < shaderWords; ++i) program[i] = ReadBe32(shader, i * sizeof(uint32_t));
      }
      std::cout << std::format("Loaded {} shader words from a guest {} program.\n",
          program.size(), stage == 0 ? "vertex" : "pixel");
    } else if (opcode == kPm4Interrupt) {
      if (count != 1 || (word(1) & ~0x3Fu)) throw Stop{false, "Invalid GPU interrupt processor mask."};
      DispatchGpuInterrupt(word(1));
    } else if (opcode == kPm4Draw || opcode == kPm4DrawAuto) {
      const auto controlWord = opcode == kPm4Draw ? 2u : 1u;
      if (count < controlWord) throw Stop{false, "Xenos draw packet is missing its draw initiator."};
      if (opcode == kPm4Draw && word(1))
        throw Stop{false, "Xenos draw uses an unsupported visibility-query token."};
      ExecuteGpuDraw(word(controlWord), count - controlWord + 1, bytes, index);
    } else if (opcode == kPm4HostPresent) {
      if (count != 4 || word(1) != kPresentSignature || !draws_without_surface || !front_buffer_queued)
        throw Stop{false, "Invalid headless presentation command."};
      const auto physical = word(2), width = word(3), height = word(4);
      if (!width || !height || (physical & 0xFFF) || (GpuPacketRegister(kGpuFetchConstants + 1) >> 12) != physical >> 12)
        throw Stop{false, "Presentation command does not match the front buffer."};
#ifdef WRATHFALL_VULKAN_FIRST_FRAME
      if (renderer) {
        PresentFrame(physical, width, height);
        return packetWords;
      }
#endif
      memory.ViewPhysical(physical, 1);
      throw Stop{true, std::format("TU1 submitted a {}x{} front buffer at physical 0x{:08X}. Presentation is pending.",
          width, height, physical)};
    } else if (opcode == kPm4ShaderEvent) {
      if (count != 3) throw Stop{false, "Invalid Xenos EVENT_WRITE_SHD payload."};
      const auto event = word(1), address = word(2);
      auto value = word(3);
      if (event & 0x80000000) {
#ifdef WRATHFALL_VULKAN_FIRST_FRAME
        if (!renderer) throw Stop{false, "Xenos shader-event frame counters require a renderer."};
        value = gpu_frame_count;
#else
        throw Stop{false, "Xenos shader-event frame counters require a renderer."};
#endif
      }
      SetGpuPacketRegister(kGpuEventInitiator, event & 0x3F);
      WriteGpuMemoryWord(address, value);
      std::cout << std::format("GPU shader event {} wrote to guest physical 0x{:08X}.\n",
          event & 0x3F, address & 0x1FFFFFFC);
    } else if (opcode == kPm4EventWrite) {
      if (count != 1) throw Stop{false, "Unsupported Xenos EVENT_WRITE payload."};
      SetGpuPacketRegister(kGpuEventInitiator, word(1) & 0x3F);
    } else if (opcode == kPm4SetConstant || opcode == kPm4SetConstant2) {
      const auto selector = word(1);
      uint32_t start = selector & 0xFFFF;
      if (opcode == kPm4SetConstant) {
        constexpr std::array<uint32_t, 5> constantBases{0x4000, kGpuFetchConstants, 0x4900, 0x4908, 0x2000};
        const auto bank = (selector >> 16) & 0xFF;
        if (bank >= constantBases.size()) throw Stop{false, "Invalid Xenos constant bank."};
        start = constantBases[bank] + (selector & 0x7FF);
      }
      if (start >= kXenosRegisterCount || count - 1 > kXenosRegisterCount - start)
        throw Stop{false, "Xenos constant write exceeds the register bank."};
      for (uint32_t i = 0; i < count - 1; ++i) SetGpuPacketRegister(start + i, word(i + 2));
    } else if (opcode == kPm4ConditionalWrite) {
      if (count != 6) throw Stop{false, "Invalid Xenos COND_WRITE payload."};
      const auto mode = word(1), target = word(2);
      const auto value = mode & 0x10 ? ReadGpuMemoryWord(target) : GpuPacketRegister(target);
      if (CompareGpuWait(mode, value & word(4), word(3))) {
        const auto destination = word(5), result = word(6);
        if (mode & 0x100) WriteGpuMemoryWord(destination, result);
        else SetGpuPacketRegister(destination, result);
      }
    } else if (opcode == kPm4Wait) {
      if (count != 5) throw Stop{false, "Invalid Xenos WAIT_REG_MEM payload."};
      const auto mode = word(1), target = word(2), reference = word(3), compareMask = word(4);
      const auto read = [&] { return mode & 0x10 ? ReadGpuMemoryWord(target) : GpuPacketRegister(target); };
      auto value = read();
      for (int tick = 0; next_vblank && tick < 4 && !CompareGpuWait(mode, value & compareMask, reference); ++tick) {
        std::this_thread::sleep_until(*next_vblank);
        AdvanceVblank(Clock::now());
        value = read();
      }
      if (!CompareGpuWait(mode, value & compareMask, reference))
        throw Stop{false, std::format(
            "Xenos WAIT_REG_MEM needs progress, mode 0x{:X}, target 0x{:08X}, value 0x{:08X}, "
            "reference 0x{:08X}, mask 0x{:08X}.", mode, target, value, reference, compareMask)};
    } else if (opcode == kPm4RegRmw) {
      if (count != 3) throw Stop{false, "Invalid Xenos REG_RMW payload."};
      const auto info = word(1), target = info & 0x1FFF;
      const auto andMask = (info & 0x80000000) ? GpuPacketRegister(word(2) & 0x1FFF) : word(2);
      const auto orMask = (info & 0x40000000) ? GpuPacketRegister(word(3) & 0x1FFF) : word(3);
      SetGpuPacketRegister(target, (GpuPacketRegister(target) & andMask) | orMask);
    } else if (opcode == kPm4RegToMem) {
      if (count != 2) throw Stop{false, "Invalid Xenos REG_TO_MEM payload."};
      WriteGpuMemoryWord(word(2), GpuPacketRegister(word(1)));
    } else if (opcode == kPm4MemWrite) {
      if (count < 2) throw Stop{false, "Invalid Xenos MEM_WRITE payload."};
      const auto target = word(1);
      const auto destination = memory.ViewPhysical(target & 0x1FFFFFFC, (count - 1) * sizeof(uint32_t));
      for (uint32_t i = 0; i < count - 1; ++i) {
        const auto value = GpuSwap(word(i + 2), target);
        std::memcpy(destination.data() + i * sizeof(value), &value, sizeof(value));
      }
    } else {
      throw Stop{false, std::format("Unimplemented Xenos PM4 opcode 0x{:02X}, header 0x{:08X}, word {}, depth {}.",
          opcode, header, index, depth)};
    }
  }
  return packetWords;
}

uint32_t Runtime::ReadGpuMemoryWord(uint32_t address) const {
  uint32_t value;
  const auto source = memory.ViewPhysical(address & 0x1FFFFFFC, sizeof(value));
  std::memcpy(&value, source.data(), sizeof(value));
  return GpuSwap(value, address);
}

void Runtime::WriteGpuMemoryWord(uint32_t address, uint32_t value) {
  const auto destination = memory.ViewPhysical(address & 0x1FFFFFFC, sizeof(value));
  const auto swapped = GpuSwap(value, address);
  std::memcpy(destination.data(), &swapped, sizeof(swapped));
}

void Runtime::BuildGpuPresent(const PPCContext& ctx) {
  constexpr uint32_t kFetchWords = 6, kTextureBaseMask = 0xFFFFF000;
  constexpr uint32_t kRgba8 = 6, kRgb10A2 = 54;
  const auto descriptor = memory.View(ctx.r4.u32, kFetchWords * sizeof(uint32_t));
  const auto baseAndFormat = ReadBe32(descriptor, 4);
  const auto virtualAddress = baseAndFormat & kTextureBaseMask;
  const auto physical = memory.PhysicalAddress(virtualAddress);
  const auto format = Load(ctx.r9.u32);
  const auto colorSpace = Load(ctx.r10.u32);
  const auto width = Load(Load(ctx.r1.u32 + 84));
  const auto height = Load(Load(ctx.r1.u32 + 92));
  const auto size = ReadBe32(descriptor, 8);
  if (!graphics || !graphics->ring || !physical || (*physical & ~kTextureBaseMask) ||
      Load(ctx.r8.u32) != virtualAddress || (format != kRgba8 && format != kRgb10A2) || colorSpace ||
      width != (size & 0x1FFF) + 1 || height != ((size >> 13) & 0x1FFF) + 1)
    throw Stop{false, "Invalid or unsupported Xenos front buffer descriptor."};

  auto command = memory.View(ctx.r3.u32, kPresentWords * sizeof(uint32_t));
  constexpr auto fetchHeader = ((kFetchWords - 1) << 16) | kGpuFetchConstants;
  WriteBe32(command, fetchHeader);
  std::ranges::copy(descriptor, command.begin() + sizeof(uint32_t));
  WriteBe32(command, *physical | (baseAndFormat & ~kTextureBaseMask), 2 * sizeof(uint32_t));
  constexpr auto presentHeader = (kPm4Type3 << 30) | (3 << 16) | (kPm4HostPresent << 8);
  constexpr auto presentIndex = 1 + kFetchWords;
  const std::array payload{presentHeader, kPresentSignature, *physical, width, height};
  for (size_t i = 0; i < payload.size(); ++i)
    WriteBe32(command, payload[i], (presentIndex + i) * sizeof(uint32_t));
  for (size_t i = presentIndex + payload.size(); i < kPresentWords; ++i)
    WriteBe32(command, 0x80000000, i * sizeof(uint32_t));
  front_buffer_queued = true;
  std::cout << std::format("VdSwap queued a {}x{} front buffer descriptor.\n", width, height);
}

void Runtime::AdvanceVblank(Clock::time_point now) {
  if (!next_vblank || now < *next_vblank) return;
  const auto period = std::chrono::duration_cast<Clock::duration>(kVblankPeriod);
  *next_vblank += period * (1 + (now - *next_vblank) / period);
  vblank_interrupt_pending = true;
  DispatchGpuInterrupt(1u << 2, 0);
  vblank_interrupt_pending = false;
}

void Runtime::YieldAtGuestBoundary() {
  if (!next_vblank || shutting_down || current->irql >= 2 ||
      (interrupt_thread && current == &*interrupt_thread)) return;
  if ((++guest_boundary_count & 63) == 0 && Clock::now() >= guest_quantum_end) ParkFiber();
}

void Runtime::DispatchGpuInterrupt(uint32_t mask, uint32_t source) {
  const auto callback = graphics->interrupt;
  if (!callback.routine || !mask) return;
  if (!interrupt_thread) {
    interrupt_thread.emplace(this, kThreadLimit + 1, 0, 0, callback.routine, 0, 0x10000, 0);
    InitializeThread(*interrupt_thread);
    Store(interrupt_thread->thread - kPage, 0);
  }
  auto& thread = *interrupt_thread;
  auto* submittingThread = current;
  for (uint32_t cpu = 0; cpu < 6; ++cpu) {
    if (!(mask & (1u << cpu))) continue;
    thread.cpu = cpu;
    UpdateProcessor(thread);
    PPCContext ctx{};
    ctx.r13.u64 = thread.thread - kPage;
    ctx.r1.u64 = Load(thread.thread + 0x5C) - 0x100;
    ctx.r3.u64 = source;
    ctx.r4.u64 = callback.context;
    ctx.fpscr.loadFromHost();
    current = &thread;
    try {
      GuestAccessViolation violation{};
      if (!InvokeThread(*this, ctx, callback.routine, violation)) StopAfterAccessViolation(thread, ctx, violation);
      if (thread.irql) throw Stop{false, "The GPU startup interrupt failed to restore its IRQL."};
    } catch (...) {
      current = submittingThread;
      throw;
    }
    current = submittingThread;
    if (source) std::cout << std::format("Delivered the Xenos command interrupt on guest CPU {}.\n", cpu);
  }
}

uint32_t Runtime::GpuPacketRegister(uint32_t reg) const {
  if (reg >= kXenosRegisterCount) throw Stop{false, "GPU packet references an out-of-range register."};
  const auto it = gpu_registers.find(reg);
  return it == gpu_registers.end() ? 0 : it->second;
}

void Runtime::SetGpuPacketRegister(uint32_t reg, uint32_t value) {
  if (reg >= kXenosRegisterCount) throw Stop{false, "GPU packet references an out-of-range register."};
  gpu_registers[reg] = value;
  if (reg < kGpuScratchFirst || reg >= kGpuScratchFirst + kGpuScratchCount) return;
  const auto slot = reg - kGpuScratchFirst;
  if (GpuPacketRegister(kGpuScratchMask) & (1u << slot)) {
    const auto address = (GpuPacketRegister(kGpuScratchAddress) & 0x1FFFFFFF) + slot * sizeof(value);
    WriteBe32(memory.ViewPhysical(address, sizeof(value)), value);
  }
}

void Runtime::ExecuteGpuDraw(uint32_t control, uint32_t payloadWords, std::span<const uint8_t> commands,
                             uint32_t packetIndex) {
  const auto primitive = control & 0x3F;
  const auto source = (control >> 6) & 3;
  const auto vertices = control >> 16;
  const auto mode = GpuPacketRegister(kGpuModeControl) & kGpuEdramModeMask;
  const auto surface = GpuPacketRegister(kGpuSurfaceInfo);
  if (payloadWords != 1 || source != kAutoIndexSource || !vertices)
    throw Stop{false, "Unsupported Xenos draw packet layout."};
  SetGpuPacketRegister(kGpuDrawInitiator, control);
  if (mode != kGpuEdramCopyMode && !(surface & kGpuSurfacePitchMask) &&
      !MayExportGpuMemory(gpu_shader_programs[0]) && !MayExportGpuMemory(gpu_shader_programs[1])) {
    ++draws_without_surface;
    return;
  }
  std::cout << std::format(
      "GPU draw 0x{:08X}: mode {}, primitive {}, source {}, vertex count {}.\n",
      control, mode, primitive, source, vertices);
  std::cout << std::format(
      "EDRAM surface 0x{:08X}, color 0x{:08X}, depth 0x{:08X}, mask 0x{:08X}, "
      "program 0x{:08X}, copy 0x{:08X} to 0x{:08X}, fetch 0x{:08X}/0x{:08X}.\n",
      surface, GpuPacketRegister(kGpuColorInfo),
      GpuPacketRegister(kGpuDepthInfo), GpuPacketRegister(kGpuColorMask),
      GpuPacketRegister(kGpuProgramControl), GpuPacketRegister(kGpuCopyControl),
      GpuPacketRegister(kGpuCopyDestination), GpuPacketRegister(kGpuFetchConstants),
      GpuPacketRegister(kGpuFetchConstants + 1));
  if (!gpu_program_counter_read || !graphics_dpcs_initialized || !graphics->ring->read_index ||
      !graphics->edram_trained || !draws_without_surface || !front_buffer_queued ||
      gpu_me_program.size() != kMeInitWords - 1 ||
      gpu_shader_programs[0].empty() || gpu_shader_programs[1].empty())
    throw Stop{false, "The GPU draw reached the renderer boundary with incomplete startup state."};

#ifdef WRATHFALL_VULKAN_FIRST_FRAME
  if (renderer) {
    const auto isVideo = mode == kGpuEdramColorMode && primitive == kTriangleStrip && vertices == 4;
    if (frame_run == FrameRun::Follow && !draw_capture.empty() && isVideo) {
      CaptureGpuDraw(commands, packetIndex, draw_capture);
      throw Stop{true, "Captured the opening video draw and its shader programs."};
    }
    const auto captureRejected = [&](std::string_view reason) {
      if (frame_run == FrameRun::CaptureUnsupportedDraw) {
        CaptureGpuDraw(commands, packetIndex, draw_capture);
        throw Stop{true, std::format("Captured rejected Vulkan draw. {}", reason)};
      }
    };
    try {
      if (mode == kGpuEdramColorMode && primitive == kRectangleList &&
          TryClearZeroColorRectangles(surface, vertices)) return;
      if (isVideo) return RenderVideo(surface);
      if (primitive != kRectangleList || vertices != 3)
        throw Stop{false, "The Vulkan startup backend requires a three-vertex rectangle."};
      if (mode == kGpuEdramDepthMode) return RenderDepth(surface);
      if (mode == kGpuEdramCopyMode) return ResolveColor(surface);
      throw Stop{false, "Unsupported Vulkan startup draw mode."};
    } catch (const Stop& stop) {
      if (!stop.expected) captureRejected(stop.reason);
      throw;
    } catch (const std::runtime_error& error) {
      captureRejected(error.what());
      throw;
    }
  }
#endif
  if (!draw_capture.empty()) CaptureGpuDraw(commands, packetIndex, draw_capture);
  auto operation = "a draw";
  if (primitive == kRectangleList && vertices == 3) {
    if (mode == kGpuEdramCopyMode) operation = "an EDRAM resolve rectangle";
    if (mode == kGpuEdramDepthMode) operation = "a depth-only rectangle";
  }
  throw Stop{true, std::format("TU1 submitted {} that requires a renderer. The command is pending.",
      operation)};
}

#ifdef WRATHFALL_VULKAN_FIRST_FRAME
bool Runtime::TryClearZeroColorRectangles(uint32_t surface, uint32_t vertices) {
  const auto color = GpuPacketRegister(kGpuColorInfo);
  const auto format = (color >> 16) & 0xF;
  const auto address = GpuPacketRegister(kGpuFetchConstants);
  const auto fetch = GpuPacketRegister(kGpuFetchConstants + 1);
  const auto bytes = vertices * 7 * sizeof(uint32_t);
  if ((format > 1 && format != 5) || (address & 3) != 3 ||
      (fetch & 0x03FFFFFF) != (bytes | 2) || (GpuPacketRegister(kGpuColorMask) & 0xF) != 0xF ||
      GpuPacketRegister(0x2200) || GpuPacketRegister(0x2201) != 0x00010001 ||
      GpuPacketRegister(0x2202) || GpuPacketRegister(0x2204) != 0x00010000 ||
      GpuPacketRegister(0x2205) != 0x00010000 || (GpuPacketRegister(0x2302) & 1) ||
      GpuPacketRegister(0x2206) != 0x300 || GpuPacketRegister(0x2102) ||
      GpuPacketRegister(0x2080) || GpuPacketRegister(0x2081) || GpuPacketRegister(0x2082) != 0x20002000 ||
      GpuPacketRegister(0x200E) || GpuPacketRegister(0x200F) != 0x20002000)
    return false;
  return renderer->ClearZeroColorRectangles(surface & kGpuSurfacePitchMask, color & 0x7FF, (surface >> 16) & 3, format == 5,
      memory.ViewPhysical(address & 0x1FFFFFFC, bytes), gpu_shader_programs[0], gpu_shader_programs[1]);
}

void Runtime::RenderDepth(uint32_t surface) {
  constexpr uint32_t kDepthControl = 0x2200, kStencilReferenceMask = 0x210D, kVertexTransform = 0x2206;
  const auto address = GpuPacketRegister(kGpuFetchConstants);
  const auto fetch = GpuPacketRegister(kGpuFetchConstants + 1);
  const auto depth = GpuPacketRegister(kGpuDepthInfo);
  const auto stencil = GpuPacketRegister(kStencilReferenceMask);
  if (((surface >> 16) & 3) != 2 || (depth & ~0x7FF) || (address & 3) != 3 ||
      (fetch & 0x03FFFFFF) != ((21 << 2) | 2) || GpuPacketRegister(kDepthControl) != 0x8777 ||
      (stencil & 0xFF0000) != 0xFF0000 || GpuPacketRegister(kVertexTransform) != 0x300)
    throw Stop{false, "Unsupported register state for the Vulkan startup D24S8 draw."};
  const auto vertices = memory.ViewPhysical(address & 0x1FFFFFFC, 21 * sizeof(uint32_t));
  const auto pitch = surface & kGpuSurfacePitchMask;
  const auto width = std::bit_cast<float>(ReadBe32(vertices, 14 * sizeof(uint32_t))) + 0.5f;
  const auto height = std::bit_cast<float>(ReadBe32(vertices, 15 * sizeof(uint32_t))) + 0.5f;
  if (!std::isfinite(width) || !std::isfinite(height) || width < 1 || width > pitch ||
      height < 1 || height > 2048 || std::trunc(width) != width || std::trunc(height) != height)
    throw Stop{false, "Invalid guest depth rectangle dimensions."};
  renderer->DrawDepth({uint32_t(width), uint32_t(height), pitch, depth & 0x7FF, stencil & 0xFF,
      vertices, gpu_shader_programs[0]});
}

void Runtime::RenderVideo(uint32_t surface) {
  const auto color = GpuPacketRegister(kGpuColorInfo);
  const auto fetch = kGpuFetchConstants + 95 * 2;
  const auto vertex = GpuPacketRegister(fetch);
  constexpr uint32_t kVideoVertexBytes = 4 * 6 * sizeof(uint32_t);
  if ((surface & kGpuSurfacePitchMask) != kVideoWidth || ((surface >> 16) & 3) ||
      (color & ~0x7FFu) || GpuPacketRegister(kGpuColorMask) != 0xF ||
      GpuPacketRegister(0x2200) != 0x00700770 || GpuPacketRegister(0x2206) != 0x43F ||
      GpuPacketRegister(0x2201) != 0x00010001 || (vertex & 3) != 3 ||
      (GpuPacketRegister(fetch + 1) & 0x03FFFFFF) != (kVideoVertexBytes | 2))
    throw Stop{false, "Unsupported Xenos state for the opening video draw."};

  VideoDraw draw{kVideoWidth, kVideoHeight, color & 0x7FF, {},
      memory.ViewPhysical(vertex & 0x1FFFFFFC, kVideoVertexBytes),
      gpu_shader_programs[0], gpu_shader_programs[1], {}};
  for (uint32_t i = 0; i < draw.planes.size(); ++i) {
    const auto reg = kGpuFetchConstants + i * 6;
    const auto layout = GpuPacketRegister(reg);
    const auto format = GpuPacketRegister(reg + 1);
    const auto size = GpuPacketRegister(reg + 2);
    const uint32_t pitch = ((layout >> 22) & 0x1FF) * 32;
    const uint32_t width = (size & 0x1FFF) + 1, height = ((size >> 13) & 0x1FFF) + 1;
    if ((layout & ~(0x1FFu << 22)) != 0x4802 || (format & 0xFFF) != 2 ||
        GpuPacketRegister(reg + 3) != 0x00281400 || GpuPacketRegister(reg + 4) != 3 ||
        GpuPacketRegister(reg + 5) != 0xA00 || width != (kVideoWidth >> (i != 0)) ||
        height != (kVideoHeight >> (i != 0)) || width > pitch || (pitch & 255))
      throw Stop{false, "Unsupported Xenos texture layout for the opening video draw."};
    draw.planes[i] = {width, height, pitch, memory.ViewPhysical(format & 0x1FFFF000, pitch * height)};
  }
  for (uint32_t i = 0; i < draw.pixel_constants.size(); ++i)
    draw.pixel_constants[i] = GpuPacketRegister(0x4400 + i);
  renderer->DrawVideo(draw);
}

void Runtime::ResolveColor(uint32_t surface) {
  constexpr uint32_t kCopyPitch = 0x231A, kCopyInfo = 0x231B, kPixelCenter = 0x2302;
  const auto address = GpuPacketRegister(kGpuFetchConstants);
  const auto fetch = GpuPacketRegister(kGpuFetchConstants + 1);
  const auto control = GpuPacketRegister(kGpuCopyControl);
  const auto color = GpuPacketRegister(kGpuColorInfo);
  const auto destination = GpuPacketRegister(kGpuCopyDestination);
  const auto size = GpuPacketRegister(kCopyPitch);
  const auto width = size & 0x3FFF;
  const auto height = (size >> 16) & 0x3FFF;
  if (control != (1u << 20) || (color & ~0x7FF) || ((surface >> 16) & 3) ||
      (surface & kGpuSurfacePitchMask) != width || (address & 3) != 3 ||
      (fetch & 0x03FFFFFF) != ((6 << 2) | 2) || (destination & 0xE0000FFF) ||
      width != kVideoWidth || height != kVideoHeight)
    throw Stop{false, "Unsupported register state for the Vulkan startup color resolve."};
  const auto vertices = memory.ViewPhysical(address & 0x1FFFFFFC, 6 * sizeof(uint32_t));
  const auto halfPixel = (GpuPacketRegister(kPixelCenter) & 1) ? 0.0f : 0.5f;
  std::array<float, 3> x{}, y{};
  for (size_t i = 0; i < 3; ++i) {
    x[i] = std::bit_cast<float>(ReadBe32(vertices, i * 8)) + halfPixel;
    y[i] = std::bit_cast<float>(ReadBe32(vertices, i * 8 + 4)) + halfPixel;
  }
  if (*std::ranges::min_element(x) != 0 || *std::ranges::max_element(x) != float(width) ||
      *std::ranges::min_element(y) != 0 || *std::ranges::max_element(y) != float(height))
    throw Stop{false, "The guest EDRAM resolve rectangle does not cover the full front buffer."};
  const auto bytes = width * ((height + 31) & ~31u) * sizeof(uint32_t);
  renderer->Resolve({width, height, width, color & 0x7FF, GpuPacketRegister(kCopyInfo)},
      memory.ViewPhysical(destination, bytes));
  resolved_front_buffer = destination;
  std::cout << std::format("Wrote the tiled front buffer to guest physical 0x{:08X}.\n", destination);
}

void Runtime::PresentFrame(uint32_t physical, uint32_t width, uint32_t height) {
  const auto fetch = GpuPacketRegister(kGpuFetchConstants);
  const auto format = GpuPacketRegister(kGpuFetchConstants + 1);
  const auto size = GpuPacketRegister(kGpuFetchConstants + 2);
  const auto mapping = GpuPacketRegister(kGpuFetchConstants + 3);
  const auto pitch = ((fetch >> 22) & 0x1FF) * 32;
  if (resolved_front_buffer != physical || width != kVideoWidth || height != kVideoHeight ||
      (fetch & 0x80000003) != 0x80000002 || (format & 0x3F) != 6 || pitch != width ||
      (size & 0x1FFF) + 1 != width || ((size >> 13) & 0x1FFF) + 1 != height)
    throw Stop{false, "The guest front buffer is not the resolved tiled 720p RGBA8 texture."};
  const auto bytes = pitch * ((height + 31) & ~31u) * sizeof(uint32_t);
  renderer->Present(memory.ViewPhysical(physical, bytes), width, height, pitch, (format >> 6) & 3, (mapping >> 1) & 0xFFF);
  resolved_front_buffer.reset();
  ++gpu_frame_count;
}
#endif

void Runtime::CaptureGpuDraw(std::span<const uint8_t> commands, uint32_t packetIndex,
                             const std::filesystem::path& destination) const {
  if (!std::filesystem::create_directory(destination))
    throw std::runtime_error("GPU draw capture needs a new private directory.");

  const auto writeBytes = [&](std::string_view name, std::span<const uint8_t> bytes) {
    std::ofstream output(destination / name, std::ios::binary);
    output.exceptions(std::ios::badbit | std::ios::failbit);
    output.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    output.close();
  };
  writeBytes("command-buffer.pm4", commands);
  std::ofstream packet(destination / "draw-word.txt");
  packet.exceptions(std::ios::badbit | std::ios::failbit);
  packet << packetIndex << '\n';
  packet.close();
  constexpr std::array names{"startup.vs", "startup.ps"};
  for (size_t stage = 0; stage < names.size(); ++stage) {
    const auto& program = gpu_shader_programs[stage];
    std::vector<uint8_t> bytes(program.size() * sizeof(uint32_t));
    for (size_t i = 0; i < program.size(); ++i) WriteBe32(bytes, program[i], i * sizeof(uint32_t));
    writeBytes(names[stage], bytes);
  }

  std::ofstream registers(destination / "registers.tsv");
  registers.exceptions(std::ios::badbit | std::ios::failbit);
  registers << "register\tvalue\n";
  for (uint32_t reg = 0; reg < kXenosRegisterCount; ++reg) {
    if (const auto entry = gpu_registers.find(reg); entry != gpu_registers.end())
      registers << std::format("0x{:04X}\t0x{:08X}\n", reg, entry->second);
  }
  registers.close();

  for (uint32_t group = 0; group < 32; ++group) {
    const auto reg = kGpuFetchConstants + group * 6;
    if ((GpuPacketRegister(reg) & 3) == 2) continue;
    for (uint32_t slot = group * 3; slot < group * 3 + 3; ++slot) {
      const auto vertexAddress = GpuPacketRegister(kGpuFetchConstants + slot * 2);
      const auto vertexSize = (GpuPacketRegister(kGpuFetchConstants + slot * 2 + 1) >> 2) & 0xFFFFFF;
      if ((vertexAddress & 3) == 3 && vertexSize && vertexSize <= 4096)
        writeBytes(std::format("vertex-fetch-{}.bin", slot),
            memory.ViewPhysical(vertexAddress & 0x1FFFFFFC, vertexSize * sizeof(uint32_t)));
    }
  }
}

GuestThread& Runtime::AddThread(uint32_t startup, uint32_t entry, uint32_t argument,
                                uint32_t stackSize, uint32_t flags) {
  if (threads.size() == kThreadLimit) throw Stop{false, "Reached the headless guest thread limit."};
  const auto id = static_cast<uint32_t>(threads.size()) + 1;
  auto& thread = threads.emplace_back(this, id, next_handle, startup, entry, argument, stackSize, flags);
  next_handle += 4;
  thread.suspend_count = flags & 1;
  const auto cpuMask = flags >> 24;
  thread.cpu = cpuMask ? std::countr_zero(cpuMask) : current ? current->cpu : 0;
  thread.base_priority = (flags & 0x20) ? 1 : 0;
  InitializeThread(thread);
  objects.emplace(thread.handle, WaitObject{WaitKind::Thread, 0});
  thread.fiber = CreateFiberEx(0x10000, 0x800000, FIBER_FLAG_FLOAT_SWITCH, FiberMain, &thread);
  if (!thread.fiber) throw std::runtime_error("Could not allocate the guest thread's host fiber.");
  return thread;
}

void Runtime::InitializeThread(GuestThread& thread) {
  const auto offset = (thread.id - 1) * kThreadStride;
  const auto pcr = kPcr + offset;
  thread.thread = kThread + offset;
  const auto staticTls = kTls + offset;
  thread.tls = staticTls + tu1.tls_static_size;
  const uint64_t tlsSize = uint64_t(tu1.tls_static_size) + tls_used.size() * 4;
  if (tlsSize > kThreadStride - (kTls - kPcr))
    throw std::runtime_error("TU1 TLS exceeds the guest thread region.");
  const auto stackSize = AlignUp(std::max(thread.stack_size, 0x4000u), kPage);
  if (stackSize > kStackStride - kPage) throw Stop{false, "Guest thread stack exceeds its address range."};
  const auto stackBottom = kStackBottom + (thread.id - 1) * kStackStride;
  const auto stackTop = stackBottom + static_cast<uint32_t>(stackSize);
  memory.Commit(pcr, kPage * 2);
  memory.Commit(stackBottom, static_cast<size_t>(stackSize));
  std::ranges::copy(tu1.TlsData(), memory.Commit(staticTls, static_cast<size_t>(tlsSize)).begin());
  Store(pcr, staticTls);
  Store(pcr + 0x34, pcr);
  Store(pcr + 0x70, stackTop);
  Store(pcr + 0x74, stackBottom);
  Store(pcr + 0x100, thread.thread);
  Store(pcr + 0x2A8, pcr + 0x100);
  memory.View(thread.thread, 1).front() = 6;
  Store(thread.thread + 0x5C, stackTop);
  Store(thread.thread + 0x60, stackBottom);
  Store(thread.thread + 0x64, stackTop - 0xF0);
  Store(thread.thread + 0x68, thread.tls);
  memory.View(thread.thread + 0x70, 1).front() = 8;
  Store(thread.thread + 0xC0, pcr + 0x100);
  Store(thread.thread + 0xC4, pcr + 0x100);
  Store(thread.thread + 0xD0, stackBottom - kPage);
  Store(thread.thread + 0x14C, thread.id);
  Store(thread.thread + 0x150, thread.entry);
  Store(thread.thread + 0x16C, thread.flags);
  memory.View(thread.thread + 0xBC, 1).front() = static_cast<uint8_t>(thread.suspend_count);
  UpdateProcessor(thread);
}

void Runtime::UpdateProcessor(const GuestThread& thread) {
  const auto pcr = thread.thread - kPage;
  memory.View(pcr + 0x10C, 1).front() = static_cast<uint8_t>(thread.cpu);
  Store(pcr + 0x110, 1u << thread.cpu);
  memory.View(thread.thread + 0xBF, 1).front() = static_cast<uint8_t>(thread.cpu);
}

void WINAPI Runtime::FiberMain(void* data) {
  auto& thread = *static_cast<GuestThread*>(data);
  auto& guest = *thread.runtime;
  try {
    PPCContext ctx{};
    const auto address = thread.startup ? thread.startup : thread.entry;
    ctx.r13.u64 = thread.thread - kPage;
    ctx.r1.u64 = guest.Load(thread.thread + 0x5C) - 0x100;
    ctx.r3.u64 = thread.startup ? thread.entry : thread.argument;
    ctx.r4.u64 = thread.startup ? thread.argument : 0;
    ctx.fpscr.loadFromHost();
    std::cout << std::format("Guest thread {} startup at 0x{:08X}, SP=0x{:08X}, PCR=0x{:08X}.\n",
        thread.id, address, ctx.r1.u32, ctx.r13.u32);
    if (thread.audio_slot) {
      guest.RunAudioClient(thread);
      throw ExitThread{0};
    }
    GuestAccessViolation violation{};
    if (!InvokeThread(guest, ctx, address, violation)) guest.StopAfterAccessViolation(thread, ctx, violation);
    throw ExitThread{ctx.r3.u32};
  } catch (const ExitThread& exit) {
    guest.SetThreadState(thread, ThreadState::Terminated);
    guest.Store(thread.thread + 4, 1);
    guest.Store(thread.thread + 0x140, exit.status);
    guest.memory.View(thread.thread + 0xBE, 1).front() = 1;
    guest.objects.at(thread.handle).state = 1;
    std::cout << std::format("Guest thread {} exited with 0x{:08X}.\n", thread.id, exit.status);
  } catch (const CancelThread&) {
  } catch (...) {
    guest.failure = std::current_exception();
  }
  thread.finished = true;
  SwitchToFiber(guest.dispatcher);
  std::terminate();  // Returning from a fiber entry terminates the host thread.
}

void Runtime::Run() {
  dispatcher = ConvertThreadToFiberEx(nullptr, FIBER_FLAG_FLOAT_SWITCH);
  if (!dispatcher) throw std::runtime_error("Could not initialize the headless guest scheduler.");
  active = this;
  try {
    tls_used.resize(tu1.tls_slots ? tu1.tls_slots : 1024);
    AddThread(0, kEntry, 0, std::max(tu1.stack_size, 0x10000u), 0);
    size_t next = 0;
    while (!failure) {
      auto wake = Clock::time_point::max();
      const auto now = Clock::now();
      AdvanceVblank(now);
      if (next_vblank) wake = *next_vblank;
      for (auto it = timers.begin(); it != timers.end();) {
        auto& timer = it->second;
        if (timer.due <= now) {
          objects.at(it->first).state = 1;
          if (!timer.period.count()) {
            it = timers.erase(it);
            continue;
          }
          timer.due += timer.period * (1 + (now - timer.due) / timer.period);
        }
        wake = std::min(wake, timer.due);
        ++it;
      }
      const size_t count = threads.size();
      for (size_t offset = 0; offset < count; ++offset) {
        auto& thread = threads[(next + offset) % count];
        if (Ready(thread)) {
          next = thread.id;
          current = &thread;
          thread.started = true;
          SetThreadState(thread, ThreadState::Running);
          guest_quantum_end = Clock::now() + std::chrono::milliseconds(2);
          SwitchToFiber(thread.fiber);
          break;
        }
      }
      if (current) {
        current = nullptr;
        continue;
      }
      for (const auto& thread : threads) {
        if (!thread.finished && !thread.suspend_count && thread.deadline)
          wake = std::min(wake, *thread.deadline);
      }
      if (wake == Clock::time_point::max())
        throw Stop{false, "No runnable guest threads remain before the offline checkpoint."};
      std::this_thread::sleep_until(wake);
    }
  } catch (...) {
    failure = std::current_exception();
  }
  shutting_down = true;
  for (auto& thread : threads) {
    if (thread.started && !thread.finished) {
      current = &thread;
      SwitchToFiber(thread.fiber);  // Resume only to unwind its suspended host stack.
    }
  }
  current = nullptr;
  active = nullptr;
  if (!ConvertFiberToThread()) throw std::runtime_error("Could not release the headless guest scheduler.");
  std::rethrow_exception(failure);
}

void Runtime::ParkFiber() {
  if (interrupt_thread && current == &*interrupt_thread)
    throw Stop{false, "The GPU startup interrupt attempted a blocking guest wait."};
  SetThreadState(*current, !current->wait.objects.empty() || current->waiting_lock || current->deadline
                              ? ThreadState::Waiting : ThreadState::Ready);
  SwitchToFiber(dispatcher);
  if (shutting_down) throw CancelThread{};
}

bool Runtime::Ready(GuestThread& thread) {
  if (thread.finished || thread.suspend_count) return false;
  if (thread.waiting_lock) {
    if (Load(thread.waiting_lock + 24)) return false;
    thread.waiting_lock = 0;
  }
  if (!thread.wait.objects.empty()) {
    if (const auto result = TryAcquire(thread.wait, thread)) {
      thread.wait_result = *result;
    } else if (thread.deadline && Clock::now() >= *thread.deadline) {
      thread.wait_result = kTimeout;
    } else {
      return false;
    }
    thread.wait = {};
    thread.deadline.reset();
  } else if (thread.deadline) {
    if (Clock::now() < *thread.deadline) return false;
    thread.deadline.reset();
  }
  return true;
}

uint32_t Runtime::CreateThread(const PPCContext& ctx) {
  const auto output = ctx.r3.u32, threadId = ctx.r5.u32, startup = ctx.r6.u32;
  const auto entry = ctx.r7.u32, argument = ctx.r8.u32, flags = ctx.r9.u32;
  if (!FindFunction(entry) || (startup && !FindFunction(startup))) return kInvalid;
  const auto cpuMask = flags >> 24;
  if ((flags & ~((kGuestCpuMask << 24) | 0xE1u)) || (cpuMask && !std::has_single_bit(cpuMask)))
    throw Stop{false, std::format("Unsupported guest thread flags 0x{:08X}.", flags)};
  if (output) memory.View(output, 4);
  if (threadId) memory.View(threadId, 4);
  const auto& thread = AddThread(startup, entry, argument, ctx.r4.u32, flags);
  if (output) Store(output, flags & 0x80 ? thread.thread : thread.handle);
  if (threadId) Store(threadId, thread.id);
  std::cout << std::format("Guest thread {} created T{}, XAPI 0x{:08X}, entry 0x{:08X}, flags 0x{:08X}.\n",
      current->id, thread.id, startup, entry, flags);
  ParkFiber();
  return 0;
}

uint32_t Runtime::ResumeThread(uint32_t handle, uint32_t output) {
  const auto* object = FindObject(handle);
  if (!object || object->kind != WaitKind::Thread) return kInvalidHandle;
  const auto thread = std::ranges::find(threads, ObjectHandle(handle), &GuestThread::handle);
  const auto previous = thread->suspend_count;
  if (output) Store(output, previous);
  if (previous) {
    --thread->suspend_count;
    memory.View(thread->thread + 0xBC, 1).front() = static_cast<uint8_t>(thread->suspend_count);
  }
  return 0;
}

bool Runtime::CloseObject(uint32_t handle) {
  if (handle == kCurrentThreadHandle) return false;
  auto* object = FindObject(handle);
  if (!object) return false;
  const auto original = ObjectHandle(handle);
  if (original == handle) object->closed = true;
  else object_aliases.erase(handle);
  if (object->closed && std::ranges::none_of(object_aliases,
      [original](const auto& alias) { return alias.second == original; })) {
    timers.erase(original);
    listeners.erase(original);
  }
  return true;
}

uint32_t Runtime::DuplicateObject(uint32_t handle, uint32_t output, uint32_t options) {
  constexpr uint32_t kCloseSource = 1, kSameAccess = 2;
  if ((options & ~(kCloseSource | kSameAccess)) || (!output && !(options & kCloseSource))) return kInvalid;
  if (output) Store(output, 0);
  if (!FindObject(handle)) return kInvalidHandle;
  if (output) {
    object_aliases.emplace(next_handle, ObjectHandle(handle));
    Store(output, next_handle);
    next_handle += 4;
  }
  if (options & kCloseSource) CloseObject(handle);
  return 0;
}

std::string Runtime::ReadAnsiString(uint32_t address) {
  if (!address) return {};
  const auto data = memory.View(address, 8);
  const auto length = ReadBe32(data) >> 16;
  if (!length) return {};
  const auto bytes = memory.View(ReadBe32(data, 4), length);
  return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

uint32_t Runtime::Controller(std::string_view name, uint32_t index, uint32_t flags, uint32_t guest) {
  constexpr uint32_t kAnyUser = 1u << 30;
  const bool readState = name == "XamInputGetState", setState = name == "XamInputSetState";
  if (!guest && !readState) return ERROR_BAD_ARGUMENTS;
  if ((!setState && (flags & 0xFF) && !(flags & XINPUT_FLAG_GAMEPAD)) || frame_run != FrameRun::Windowed)
    return ERROR_DEVICE_NOT_CONNECTED;
  if ((index & 0xFF) == 0xFF || (!setState && (flags & kAnyUser))) index = 0;
  if (index >= XUSER_MAX_COUNT) return ERROR_DEVICE_NOT_CONNECTED;
  static const auto module = LoadLibraryExW(L"xinput1_4.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (!module) return ERROR_DEVICE_NOT_CONNECTED;
  if (readState) {
    static const auto get = reinterpret_cast<decltype(&XInputGetState)>(GetProcAddress(module, "XInputGetState"));
    XINPUT_STATE state{};
    const auto status = get ? get(index, &state) : ERROR_DEVICE_NOT_CONNECTED;
    if (status == ERROR_SUCCESS && guest) {
      auto bytes = memory.View(guest, 16);
      WriteBe32(bytes, state.dwPacketNumber);
      WriteGamepad(bytes.subspan(4), state.Gamepad);
    }
    return status;
  }
  if (setState) {
    static const auto set = reinterpret_cast<decltype(&XInputSetState)>(GetProcAddress(module, "XInputSetState"));
    const auto motors = Load(guest);
    XINPUT_VIBRATION vibration{static_cast<WORD>(motors >> 16), static_cast<WORD>(motors)};
    return set ? set(index, &vibration) : ERROR_DEVICE_NOT_CONNECTED;
  }
  static const auto getCaps = reinterpret_cast<decltype(&XInputGetCapabilities)>(
      GetProcAddress(module, "XInputGetCapabilities"));
  XINPUT_CAPABILITIES caps{};
  const auto status = getCaps ? getCaps(index, flags & XINPUT_FLAG_GAMEPAD, &caps) : ERROR_DEVICE_NOT_CONNECTED;
  if (status == ERROR_SUCCESS) {
    auto bytes = memory.View(guest, 20);
    bytes[0] = caps.Type;
    bytes[1] = caps.SubType;
    WriteGuestHalf(bytes, 2, caps.Flags);
    WriteGamepad(bytes.subspan(4), caps.Gamepad);
    WriteGuestHalf(bytes, 16, caps.Vibration.wLeftMotorSpeed);
    WriteGuestHalf(bytes, 18, caps.Vibration.wRightMotorSpeed);
  }
  return status;
}

uint32_t Runtime::CreateNotificationListener(uint64_t mask) {
  constexpr uint64_t kSystemNotifications = 1;
  const auto handle = next_handle;
  auto [it, inserted] = listeners.try_emplace(handle);
  if (!inserted) throw std::logic_error("Notification listener handle already exists.");
  auto& notifications = it->second;
  if (!sent_startup_input_notification && (mask & kSystemNotifications)) {
    notifications.emplace_back(0x12, 0);  // Input devices have been enumerated.
    notifications.emplace_back(0x13, 0);  // Input device configuration is available.
    sent_startup_input_notification = true;
  }
  objects.emplace(handle, WaitObject{WaitKind::XamListener, !notifications.empty()});
  next_handle += 4;
  return handle;
}

uint32_t Runtime::ReadNotification(uint32_t handle, uint32_t match, uint32_t outputId, uint32_t outputValue) {
  if (outputValue) Store(outputValue, 0);
  if (!outputId) return 0;
  Store(outputId, 0);
  if (!FindObject(handle)) return 0;
  const auto it = listeners.find(ObjectHandle(handle));
  if (it == listeners.end()) return 0;
  auto& queue = it->second;
  const auto item = match ? std::ranges::find_if(queue, [match](const auto& notification) {
    return notification.first == match;
  }) : queue.begin();
  if (item == queue.end()) return 0;
  Store(outputId, item->first);
  if (outputValue) Store(outputValue, item->second);
  queue.erase(item);
  objects.at(it->first).state = !queue.empty();
  return 1;
}

uint32_t Runtime::ReadOfflineProfile(const PPCContext& ctx) {
  const auto xuidCount = ctx.r5.u32, xuids = ctx.r6.u32;
  const auto count = ctx.r7.u32, ids = ctx.r8.u32, sizePtr = ctx.r9.u32, output = ctx.r10.u32;
  if (count < 1 || count > 32 || !ids || !sizePtr || xuidCount > 1 || bool(xuidCount) != bool(xuids))
    return ERROR_INVALID_PARAMETER;
  const auto size = Load(sizePtr);
  if (size && !output) return ERROR_INVALID_PARAMETER;
  constexpr uint32_t kReadHeader = 8, kSetting = 40;
  const auto keys = memory.View(ids, count * sizeof(uint32_t));
  uint32_t needed = kReadHeader + count * kSetting;
  for (uint32_t i = 0; i < count; ++i) {
    const auto key = ReadBe32(keys, i * sizeof(uint32_t));
    const auto type = key >> 28;
    if (type == 4 || type == 6) needed += (key >> 16) & 0xFFF;
  }
  if (!output || size < needed) {
    if (!size) Store(sizePtr, needed);
    return ERROR_INSUFFICIENT_BUFFER;
  }
  return CompleteXamRequest(Load(ctx.r1.u32 + 0x54), ERROR_NO_SUCH_USER, 0);
}

uint32_t Runtime::CompleteXamRequest(uint32_t overlapped, uint32_t status, uint32_t length) {
  if (!overlapped) return status;
  const auto result = memory.View(overlapped, 28);
  if (ReadBe32(result, 16)) throw Stop{false, "Guest XAM completion callbacks require APC delivery."};
  const auto handle = ReadBe32(result, 12);
  auto* event = handle ? FindObject(handle) : nullptr;
  if (handle && (!event || (event->kind != WaitKind::NotificationEvent && event->kind != WaitKind::SynchronizationEvent)))
    return ERROR_INVALID_HANDLE;
  WriteBe32(result, status);
  WriteBe32(result, length, 4);
  WriteBe32(result, current->handle, 8);
  WriteBe32(result, status, 24);
  if (event) event->state = 1;
  return ERROR_IO_PENDING;
}

std::filesystem::path Runtime::ResolveDiscPath(uint32_t root, std::string_view path) {
  if (disc_root.empty()) return {};
  std::string name(path);
  std::ranges::replace(name, '/', '\\');
  std::filesystem::path base = disc_root;
  std::string_view relative = name;
  if (root && root != 0xFFFFFFFD) {
    const auto parent = disc_handles.find(root);
    if (parent == disc_handles.end() || !parent->second.directory || relative.starts_with('\\')) return {};
    base = parent->second.path;
  } else {
    if (relative.starts_with("\\??\\")) relative.remove_prefix(4);
    constexpr std::array roots{std::string_view("game:"), std::string_view("d:"),
        std::string_view("\\Device\\Cdrom0")};
    const auto mount = std::ranges::find_if(roots, [&](std::string_view candidate) {
      return relative.size() >= candidate.size() &&
          (relative.size() == candidate.size() || relative[candidate.size()] == '\\') &&
          _strnicmp(relative.data(), candidate.data(), candidate.size()) == 0;
    });
    if (mount == roots.end()) return {};
    relative.remove_prefix(mount->size());
    while (relative.starts_with('\\')) relative.remove_prefix(1);
  }
  if (std::ranges::any_of(relative, [](unsigned char ch) {
        return ch < 0x20 || ch > 0x7E || std::string_view(":*?\"<>|").find(ch) != std::string_view::npos;
      })) return {};
  for (const auto& component : std::filesystem::path(relative)) {
    if (component.empty() || component == L".") continue;
    if (component == L"..") {
      if (base == disc_root) return {};
      base = base.parent_path();
    } else {
      if (component.native().back() == L'.' || component.native().back() == L' ') return {};
      base /= component;
      const auto attributes = GetFileAttributesW(base.c_str());
      if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) return {};
    }
  }
  return base;
}

uint32_t Runtime::OpenDisc(uint32_t output, uint32_t access, uint32_t attributes, uint32_t io,
                           uint32_t disposition, uint32_t options) {
  if (!output || !attributes) return CompleteIo(io, kInvalid);
  memory.View(output, sizeof(uint32_t));
  if (io) memory.View(io, 8);
  Store(output, 0);
  constexpr uint32_t writeAccess = GENERIC_WRITE | GENERIC_ALL | DELETE | WRITE_DAC | WRITE_OWNER |
      FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA | FILE_WRITE_ATTRIBUTES;
  constexpr uint32_t kDirectoryOnly = 1, kNonDirectoryOnly = 0x40, kDeleteOnClose = 0x1000;
  if (disposition != 1 || (access & writeAccess) || (options & kDeleteOnClose))
    return CompleteIo(io, kReadOnlyMedia);
  const auto record = memory.View(attributes, 12);
  const auto name = ReadAnsiString(ReadBe32(record, 4));
  if (disc_root.empty())
    throw Stop{false, std::format("TU1 requested {}. Supply the extracted title folder with --disc.", name)};
  auto path = ResolveDiscPath(ReadBe32(record), name);
  if (path.empty()) return CompleteIo(io, options & kDirectoryOnly ? kPathNotFound : kNoSuchFile);
  const auto hostAttributes = GetFileAttributesW(path.c_str());
  if (hostAttributes == INVALID_FILE_ATTRIBUTES) return CompleteIo(io, kNoSuchFile);
  const bool directory = (hostAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
  if (directory && (options & kNonDirectoryOnly)) return CompleteIo(io, kFileIsDirectory);
  if (!directory && (options & kDirectoryOnly)) return CompleteIo(io, kNotDirectory);
  constexpr uint32_t kSynchronousAccess = 0x30;
  DiscHandle object{std::move(path), directory, (options & kSynchronousAccess) != 0};
  if (!directory) {
    object.stream.open(object.path, std::ios::binary);
    if (!object.stream) return CompleteIo(io, kAccessDenied);
  }
  disc_handles.emplace(next_handle, std::move(object));
  Store(output, next_handle);
  next_handle += 4;
  std::cout << std::format("Opened read-only disc {} {}.\n", directory ? "directory" : "file", name);
  return CompleteIo(io, 0, 1);  // FILE_OPENED.
}

uint32_t Runtime::QueryDiscDirectory(const PPCContext& ctx) {
  constexpr uint32_t kInfoLengthMismatch = 0xC0000004, kHeaderSize = 64;
  const auto io = ctx.r7.u32, output = ctx.r8.u32, size = ctx.r9.u32;
  const auto it = disc_handles.find(ctx.r3.u32);
  if (it == disc_handles.end()) return CompleteIo(io, kInvalidHandle);
  auto& handle = it->second;
  if (!handle.directory) return CompleteIo(io, kNotDirectory);
  if (ctx.r4.u32 || ctx.r5.u32)
    throw Stop{false, "Asynchronous disc directory queries require guest I/O completion."};
  if (!output || size < kHeaderSize) return CompleteIo(io, kInfoLengthMismatch);
  if (!handle.enumerated || Load(ctx.r1.u32 + 0x54)) {
    auto pattern = ReadAnsiString(ctx.r10.u32);
    if (pattern.empty()) pattern = "*";
    if (std::ranges::any_of(pattern, [](unsigned char ch) {
          return ch < 0x20 || ch > 0x7E || std::string_view("\\/:<>|").find(ch) != std::string_view::npos;
        })) return CompleteIo(io, kInvalid);
    handle.results.clear();
    handle.next_result = 0;
    handle.enumerated = true;
    WIN32_FIND_DATAW result{};
    const auto key = handle.path / std::filesystem::path(pattern);
    const auto search = FindFirstFileW(key.c_str(), &result);
    if (search != INVALID_HANDLE_VALUE) {
      try {
        do {
          const std::wstring_view name(result.cFileName);
          if (name != L"." && name != L".." && !(result.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
            handle.results.push_back(result);
        } while (FindNextFileW(search, &result));
      } catch (...) {
        FindClose(search);
        throw;
      }
      FindClose(search);
    }
    if (handle.results.empty()) return CompleteIo(io, kNoSuchFile);
  }
  if (handle.next_result >= handle.results.size()) return CompleteIo(io, kNoMoreFiles);
  const auto& result = handle.results[handle.next_result];
  const auto name = std::filesystem::path(result.cFileName).string();
  const auto recordSize = kHeaderSize + static_cast<uint32_t>(name.size());
  if (recordSize > size) return CompleteIo(io, kBufferTooSmall);
  const uint64_t fileSize = uint64_t(result.nFileSizeHigh) << 32 | result.nFileSizeLow;
  auto bytes = memory.View(output, recordSize);
  std::ranges::fill(bytes, 0);
  StoreQword(output + 8, FileTimeValue(result.ftCreationTime));
  StoreQword(output + 16, FileTimeValue(result.ftLastAccessTime));
  StoreQword(output + 24, FileTimeValue(result.ftLastWriteTime));
  StoreQword(output + 32, FileTimeValue(result.ftLastWriteTime));
  StoreQword(output + 40, fileSize);
  StoreQword(output + 48, AlignUp(fileSize, 2048));
  WriteBe32(bytes, result.dwFileAttributes & 0x37, 56);
  WriteBe32(bytes, static_cast<uint32_t>(name.size()), 60);
  std::memcpy(bytes.data() + kHeaderSize, name.data(), name.size());
  ++handle.next_result;
  return CompleteIo(io, 0, recordSize);
}

uint32_t Runtime::DiscInformation(uint32_t file, uint32_t io, uint32_t buffer, uint32_t size,
                                  uint32_t type, bool set) {
  constexpr uint32_t kInfoLengthMismatch = 0xC0000004, kFilePosition = 14;
  constexpr uint32_t kSectorInfo = 26, kNetworkOpenInfo = 34;
  const auto it = disc_handles.find(file);
  if (it == disc_handles.end()) return CompleteIo(io, kInvalidHandle);
  auto& handle = it->second;
  if (type == kFilePosition) {
    if (!buffer || size < sizeof(uint64_t)) return CompleteIo(io, kInfoLengthMismatch);
    if (set) {
      const auto position = LoadQword(buffer);
      if (position > INT64_MAX) return CompleteIo(io, kInvalid);
      handle.position = position;
    } else {
      StoreQword(buffer, handle.position);
    }
    return CompleteIo(io, 0, sizeof(uint64_t));
  }
  if (set) return CompleteIo(io, kReadOnlyMedia);
  if (type == kSectorInfo) return CompleteIo(io, kInvalid);  // Extracted files have no optical sector address.
  if (type != kNetworkOpenInfo)
    throw Stop{false, std::format("Unimplemented read-only disc information class {}.", type)};
  constexpr uint32_t kInfoSize = 56;
  if (!buffer || size < kInfoSize) return CompleteIo(io, kInfoLengthMismatch);
  WIN32_FILE_ATTRIBUTE_DATA data{};
  if (!GetFileAttributesExW(handle.path.c_str(), GetFileExInfoStandard, &data))
    return CompleteIo(io, kNoSuchFile);
  const uint64_t fileSize = uint64_t(data.nFileSizeHigh) << 32 | data.nFileSizeLow;
  auto bytes = memory.View(buffer, kInfoSize);
  std::ranges::fill(bytes, 0);
  StoreQword(buffer, FileTimeValue(data.ftCreationTime));
  StoreQword(buffer + 8, FileTimeValue(data.ftLastAccessTime));
  StoreQword(buffer + 16, FileTimeValue(data.ftLastWriteTime));
  StoreQword(buffer + 24, FileTimeValue(data.ftLastWriteTime));
  StoreQword(buffer + 32, AlignUp(fileSize, 2048));
  StoreQword(buffer + 40, fileSize);
  WriteBe32(bytes, data.dwFileAttributes & 0x37, 48);
  return CompleteIo(io, 0, kInfoSize);
}

uint32_t Runtime::ReadDisc(const PPCContext& ctx) {
  constexpr uint32_t kEndOfFile = 0xC0000011, kIoError = 0xC0000185, kPending = 0x103;
  const auto io = ctx.r7.u32, output = ctx.r8.u32, size = ctx.r9.u32;
  const auto it = disc_handles.find(ctx.r3.u32);
  if (it == disc_handles.end()) return CompleteIo(io, kInvalidHandle);
  auto& handle = it->second;
  if (handle.directory) return CompleteIo(io, kFileIsDirectory);
  if (ctx.r5.u32 & ~1u) throw Stop{false, "Disc I/O APC completion is pending."};
  WaitObject* event = nullptr;
  if (ctx.r4.u32) {
    event = FindObject(ctx.r4.u32);
    if (!event) return CompleteIo(io, kInvalidHandle);
    if (event->kind != WaitKind::NotificationEvent && event->kind != WaitKind::SynchronizationEvent)
      return CompleteIo(io, kTypeMismatch);
  }
  const auto offset = ctx.r10.u32 ? LoadQword(ctx.r10.u32) : UINT64_MAX;
  const auto position = offset == UINT64_MAX || offset == UINT64_MAX - 1 ? handle.position : offset;
  if (position > INT64_MAX || (size && !output)) return CompleteIo(io, kInvalid);
  if (!handle.synchronous && !event) throw Stop{false, "Asynchronous disc read requires an I/O completion event."};
  uint32_t status = 0, count = 0;
  if (size) {
    const auto bytes = memory.View(output, size);
    handle.stream.clear();
    handle.stream.seekg(static_cast<std::streamoff>(position));
    handle.stream.read(reinterpret_cast<char*>(bytes.data()), bytes.size());
    count = static_cast<uint32_t>(handle.stream.gcount());
    if (handle.stream.bad() || (!count && !handle.stream.eof())) status = kIoError;
    else if (!count) status = kEndOfFile;
    handle.position = position + count;
  }
  CompleteIo(io, status, count);
  if (event) event->state = 1;
  return handle.synchronous ? status : kPending;
}

uint32_t Runtime::RegisterAudioClient(uint32_t descriptor, uint32_t output) {
  if (!descriptor || !output || ((descriptor | output) & 3)) return kInvalid;
  const auto record = memory.View(descriptor, 8);
  const auto callback = ReadBe32(record);
  if (!FindFunction(callback)) return kInvalid;
  const auto entry = std::ranges::find_if(audio_clients, [](const auto& client) { return !client; });
  if (entry == audio_clients.end()) return kNoMemory;
  const auto slot = static_cast<uint32_t>(entry - audio_clients.begin());
  const auto argument = kAudioCallbackArgs + slot * sizeof(uint32_t);
  const auto handle = memory.View(output, sizeof(uint32_t));
  auto& thread = AddThread(0, callback, argument, 0x10000, 0);
  thread.audio_slot = slot;
  Store(argument, ReadBe32(record, 4));
  entry->emplace(thread.id, callback, argument);
  WriteBe32(handle, kAudioClientHandle | slot);
  std::cout << std::format("Registered XAudio render client {} with callback 0x{:08X} on guest thread {}.\n",
      slot, callback, thread.id);
  return 0;
}

void Runtime::RunAudioClient(GuestThread& thread) {
  using AudioFrameDuration = std::chrono::duration<int64_t, std::ratio<kAudioSamples, 48000>>;
  const auto& client = audio_clients[*thread.audio_slot];
  while (client && client->thread_id == thread.id) {
    PPCContext ctx{};
    ctx.r13.u64 = thread.thread - kPage;
    ctx.r1.u64 = Load(thread.thread + 0x5C) - 0x100;
    ctx.r3.u64 = client->argument;
    ctx.fpscr.loadFromHost();
    GuestAccessViolation violation{};
    if (!InvokeThread(*this, ctx, client->callback, violation)) StopAfterAccessViolation(thread, ctx, violation);
    thread.deadline = Clock::now() + std::chrono::duration_cast<Clock::duration>(AudioFrameDuration(1));
    ParkFiber();
  }
}

void Runtime::SubmitAudioFrame(AudioClient& client, uint32_t address) {
  const auto frame = memory.View(address, client.pcm.size() * sizeof(uint32_t));
  for (size_t channel = 0; channel < kAudioChannels; ++channel) {
    for (size_t sample = 0; sample < kAudioSamples; ++sample) {
      const auto value = ReadBe32(frame, (channel * kAudioSamples + sample) * sizeof(uint32_t));
      client.pcm[sample * kAudioChannels + channel] = std::bit_cast<float>(value);
    }
  }
  if (++client.submitted_frames == 1)
    std::cout << "Captured the first XAudio render frame as interleaved 48 kHz PCM.\n";
}

bool Runtime::CanAcquire(const WaitObject& object, const GuestThread& thread) {
  if (object.guest_event) return Load(object.guest_event + 4) != 0;
  if (object.kind != WaitKind::Mutant) return object.state != 0;
  if (object.owner && object.owner != thread.thread) return false;
  if (object.state >= INT32_MAX) throw Stop{false, "Guest mutant recursion overflow."};
  return true;
}

void Runtime::ConsumeWaitObject(WaitObject& object, const GuestThread& thread) {
  if (object.guest_event) {
    if (object.kind == WaitKind::SynchronizationEvent) Store(object.guest_event + 4, 0);
  } else if (object.kind == WaitKind::Mutant) {
    object.owner = thread.thread;
    ++object.state;
  } else if (object.kind == WaitKind::Semaphore) {
    --object.state;
  } else if (object.kind == WaitKind::SynchronizationEvent || object.kind == WaitKind::SynchronizationTimer) {
    object.state = 0;
  }
}

std::optional<uint32_t> Runtime::TryAcquire(GuestWait wait, const GuestThread& thread) {
  const auto available = [&](const WaitObject* object) { return CanAcquire(*object, thread); };
  if (wait.all) {
    // The cooperative scheduler cannot switch threads between the check and consumption.
    if (!std::ranges::all_of(wait.objects, available)) return std::nullopt;
    for (auto* object : wait.objects) ConsumeWaitObject(*object, thread);
    return 0;
  }
  const auto selected = std::ranges::find_if(wait.objects, available);
  if (selected == wait.objects.end()) return std::nullopt;
  ConsumeWaitObject(**selected, thread);
  return static_cast<uint32_t>(selected - wait.objects.begin());
}

WaitObject& Runtime::GuestEvent(uint32_t address) {
  if (!address || (address & 3)) throw Stop{false, "Invalid guest event address."};
  const auto event = memory.View(address, kEventSize);
  if (event[0] > 1) throw Stop{false, std::format("Unsupported direct wait object type {} at 0x{:08X}.",
      event[0], address)};
  const auto kind = event[0] == 0 ? WaitKind::NotificationEvent : WaitKind::SynchronizationEvent;
  auto& object = guest_events.insert_or_assign(address, WaitObject{kind, 0, 0, false, address}).first->second;
  return object;
}

uint32_t Runtime::WaitForObject(WaitObject& object, uint32_t address, bool alertable, uint32_t timeout) {
  const std::array objects{&object};
  const auto location = object.guest_event ? "event" : "handle";
  return WaitForObjects({objects}, alertable, timeout, std::format("{} 0x{:08X}", location, address));
}

uint32_t Runtime::WaitForGuestObjects(uint32_t count, uint32_t addresses, uint32_t type,
                                     bool alertable, uint32_t timeout, bool direct) {
  constexpr uint32_t kWaitLimit = 64, kWaitAll = 0, kWaitAny = 1;
  if (!count || count > kWaitLimit || !addresses || (addresses & 3) || type > kWaitAny) return kInvalid;
  const auto pointers = memory.View(addresses, count * sizeof(uint32_t));
  std::array<WaitObject*, kWaitLimit> objects{};
  for (uint32_t i = 0; i < count; ++i) {
    const auto address = ReadBe32(pointers, i * sizeof(uint32_t));
    if (direct && (!address || (address & 3))) return kInvalid;
    auto* object = direct ? &GuestEvent(address) : FindObject(address);
    if (!object) return kInvalidHandle;
    if (type == kWaitAll && std::find(objects.begin(), objects.begin() + i, object) != objects.begin() + i)
      return kInvalid;
    objects[i] = object;
  }
  return WaitForObjects({std::span(objects).first(count), type == kWaitAll}, alertable, timeout,
      std::format("{} of {} guest {}", type == kWaitAll ? "all" : "any", count, direct ? "events" : "handles"));
}

uint32_t Runtime::WaitForObjects(GuestWait wait, bool alertable, uint32_t timeout, const std::string& description) {
  if (const auto result = TryAcquire(wait, *current)) return *result;
  std::optional<Clock::time_point> deadline;
  if (timeout) {
    const auto delay = ReadDelay(timeout);
    if (!delay.count()) return kTimeout;
    deadline = Clock::now() + delay;
  }
  if (alertable) throw Stop{false, "Blocking alertable guest waits require APC delivery."};
  auto& thread = *current;
  thread.wait = wait;
  thread.deadline = deadline;
  std::cout << std::format("Guest thread {} parked on {}.\n", thread.id, description);
  try {
    ParkFiber();
  } catch (...) {
    thread.wait = {};
    thread.deadline.reset();
    throw;
  }
  std::cout << std::format("Guest thread {} resumed its wait on {} (0x{:08X}).\n",
      thread.id, description, thread.wait_result);
  return thread.wait_result;
}

Runtime::Interval Runtime::ReadDelay(uint32_t address) {
  const auto ticks = DelayTicks(LoadQword(address));
  if (ticks > 100000000) throw Stop{false, "Guest wait deadline exceeds the smoke-test budget."};
  return Interval(static_cast<int64_t>(ticks));
}

int CaptureAccessViolation(EXCEPTION_POINTERS* fault, GuestAccessViolation& violation) {
  const auto* record = fault->ExceptionRecord;
  if (record->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || record->NumberParameters < 2)
    return EXCEPTION_CONTINUE_SEARCH;
  violation = {record->ExceptionInformation[1], reinterpret_cast<uintptr_t>(record->ExceptionAddress)};
  return EXCEPTION_EXECUTE_HANDLER;
}

void Runtime::StopAfterAccessViolation(const GuestThread& thread, const PPCContext& ctx,
                                      const GuestAccessViolation& violation) {
  const auto memoryBase = reinterpret_cast<uintptr_t>(memory.base());
  if (violation.address >= memoryBase && violation.address - memoryBase <= UINT32_MAX) {
    const auto address = static_cast<uint32_t>(violation.address - memoryBase);
    std::fprintf(stderr, "Guest memory fault at 0x%08X, PPC LR 0x%08X.\n",
        address, static_cast<uint32_t>(ctx.lr));
  } else {
    const auto module = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    std::fprintf(stderr, "Host memory fault at 0x%llX, image RVA 0x%llX, PPC LR 0x%08X.\n",
        static_cast<unsigned long long>(violation.address), static_cast<unsigned long long>(violation.instruction - module),
        static_cast<uint32_t>(ctx.lr));
  }
  throw Stop{false, std::format("Guest thread {} faulted.", thread.id)};
}

bool InvokeThread(Runtime& guest, PPCContext& ctx, uint32_t address, GuestAccessViolation& violation) {
  __try {
    guest.Invoke(ctx, address);
    return true;
  } __except (CaptureAccessViolation(GetExceptionInformation(), violation)) {
    return false;
  }
}
}  // namespace

void InvokeGuest(PPCContext& ctx, uint8_t* base, uint32_t address) {
  if (!active || active->memory.base() != base) throw std::logic_error("Guest dispatch without an active runtime.");
  active->Invoke(ctx, address);
}

uint64_t ReadGuestTimeBase() {
  if (!active) throw std::logic_error("Guest time read without an active runtime.");
  return active->TimeBase();
}

uint32_t ReadDeviceRegister(uint32_t address) {
  if (!active) throw std::logic_error("Device register read without an active runtime.");
  return active->ReadDeviceRegister(address);
}

void WriteDeviceRegister(uint32_t address, uint32_t value) {
  if (!active) throw std::logic_error("Device register write without an active runtime.");
  active->WriteDeviceRegister(address, value);
}

void InvokeImport(std::string_view name, PPCContext& ctx, uint8_t* base) {
  if (!active || active->memory.base() != base) throw std::logic_error("Import dispatch without an active runtime.");
  active->Import(name, ctx);
}

int Smoke(const std::filesystem::path& path, const std::filesystem::path& capture,
          const std::filesystem::path& shaders, const std::filesystem::path& frame, FrameRun mode,
          const std::filesystem::path& disc) {
  Runtime guest(path, capture, shaders, frame, mode, disc);
  std::cout << std::format("Mapped TU1 image, {} function entries, {} function imports, and {} data imports.\n",
      guest.mapped_functions, guest.function_imports, guest.variable_imports);
  try {
    guest.Run();
  } catch (const Stop& stop) {
    std::cout << (stop.expected ? "PASS " : "STOP ") << stop.reason << '\n';
    return stop.expected ? 0 : 2;
  }
  return 2;
}
}  // namespace wrathfall::xenon

void WrathFallReadGpuProgramCounter(PPCRegister& r7) {
  using namespace wrathfall::xenon;
  if (!active) throw std::logic_error("GPU register read without an active runtime.");
  r7.u64 = active->ReadGpuProgramCounter(r7.u32 + kGpuProgramCounterOffset);
}

#define TU1_IMPORT(name) \
  PPC_FUNC(__imp__##name) { wrathfall::xenon::InvokeImport(#name, ctx, base); }
#include "tu1_import_bindings.inc"
#undef TU1_IMPORT

int wmain(int argc, wchar_t** argv) {
  using namespace wrathfall::xenon;
  std::filesystem::path disc;
  if (argc >= 4 && std::wstring_view(argv[argc - 2]) == L"--disc") {
    disc = argv[argc - 1];
    argc -= 2;
  }
  const bool captureDraw = argc == 4 && std::wstring_view(argv[2]) == L"--capture-first-draw";
  const bool captureVideo = argc == 5 && std::wstring_view(argv[2]) == L"--capture-video-draw";
  const bool captureUnsupported = argc == 5 && std::wstring_view(argv[2]) == L"--capture-unsupported-draw";
  const bool verifyVideo = argc == 3 && std::wstring_view(argv[1]) == L"--verify-vulkan-video";
  const bool verifyClear = argc == 3 && std::wstring_view(argv[1]) == L"--verify-vulkan-menu-clear";
  const bool followFrames = argc == 5 && std::wstring_view(argv[2]) == L"--vulkan-continue";
  const bool secondFrame = argc == 5 && std::wstring_view(argv[2]) == L"--vulkan-second-frame";
  const bool renderFrame = followFrames || secondFrame ||
      (argc == 5 && std::wstring_view(argv[2]) == L"--vulkan-first-frame");
  const bool windowed = argc == 4 && std::wstring_view(argv[2]) == L"--vulkan-live";
  if (argc != 2 && !captureDraw && !captureVideo && !captureUnsupported && !verifyVideo && !verifyClear &&
      !renderFrame && !windowed) {
    std::cerr << "Usage: wrathfall_tu1_smoke <verified default-tu1.xex> "
                 "[--capture-first-draw <new private directory> | "
                 "--capture-video-draw <private shader directory> <new private directory> | "
                 "--capture-unsupported-draw <private shader directory> <new private directory> | "
                 "--vulkan-first-frame/--vulkan-second-frame/--vulkan-continue "
                 "<private shader directory> <new RGBA file> | "
                 "--vulkan-live <private shader directory>] [--disc <original extracted disc directory>]\n"
                 "       wrathfall_tu1_smoke --verify-vulkan-presentation\n"
                 "       wrathfall_tu1_smoke --verify-vulkan-video <private shader directory>\n"
                 "       wrathfall_tu1_smoke --verify-vulkan-menu-clear <private shader directory>\n";
    return 1;
  }
  std::cout << std::unitbuf;
  try {
    if (verifyVideo) {
#ifdef WRATHFALL_VULKAN_FIRST_FRAME
      VulkanFirstFrame::VerifyVideoColor(argv[2]);
      return 0;
#else
      throw std::runtime_error("Configure WRATHFALL_XENOS_SHADER_SOURCE_DIR to enable the Vulkan video test.");
#endif
    }
    if (verifyClear) {
#ifdef WRATHFALL_VULKAN_FIRST_FRAME
      VulkanFirstFrame::VerifyColorClear(argv[2]);
      return 0;
#else
      throw std::runtime_error("Configure WRATHFALL_XENOS_SHADER_SOURCE_DIR to enable the Vulkan menu clear test.");
#endif
    }
    if (argc == 2 && std::wstring_view(argv[1]) == L"--verify-vulkan-presentation") {
#ifdef WRATHFALL_VULKAN_FIRST_FRAME
      VulkanFirstFrame::VerifyHiddenPresentation();
      return 0;
#else
      throw std::runtime_error("Configure WRATHFALL_XENOS_SHADER_SOURCE_DIR to enable the Vulkan presentation test.");
#endif
    }
    const std::filesystem::path capture = captureDraw ? argv[3] : (captureVideo || captureUnsupported) ? argv[4] : L"";
    const std::filesystem::path shaders = renderFrame || windowed || captureVideo || captureUnsupported ? argv[3] : L"";
    const std::filesystem::path frame = renderFrame ? argv[4] : L"";
    auto mode = FrameRun::FirstFrame;
    if (windowed) mode = FrameRun::Windowed;
    if (followFrames || captureVideo) mode = FrameRun::Follow;
    if (captureUnsupported) mode = FrameRun::CaptureUnsupportedDraw;
    if (secondFrame) mode = FrameRun::SecondFrame;
    return Smoke(argv[1], capture, shaders, frame, mode, disc);
  } catch (const std::exception& error) {
    std::cerr << "TU1 smoke error: " << error.what() << '\n';
    return 3;
  }
}
