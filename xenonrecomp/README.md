# WrathFall XenonRecomp

This workspace develops a XenonRecomp runtime for the Xbox 360 title `43430817`, media `11DFADD6`, with TU1 `0.0.1.5`. The CMake project builds the patched-image preflight and guest ABI check with XenonRecomp and Windows APIs.

## Build

Use the x64 Visual Studio Developer Command Prompt with Clang and Ninja. Check out [Hedge-dev’s XenonRecomp](https://github.com/hedge-dev/XenonRecomp) at `ddd128bcca99fe8bfbb99bea583c972351fa6ace` with its submodules. Set `XENONRECOMP_SOURCE_DIR` to that checkout. Apply `xenonrecomp-tu1.patch` once from this project directory.

```text
git -C "<checkout>" apply "<WrathFall XenonRecomp directory>/xenonrecomp-tu1.patch"
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl -DXENONRECOMP_SOURCE_DIR=<checkout>
cmake --build build --target wrathfall_xenon_preflight wrathfall_xenon_abi_check XenonAnalyse XenonRecomp
ctest --test-dir build --output-on-failure
```

## Inspect TU1

Pass the original disc executable and matching title-update patch as separate files. Use a new directory under `private` for each run.

```text
build\wrathfall_xenon_preflight.exe <default.xex> <default.xexp> private\tu1
build\upstream\XenonAnalyse\XenonAnalyse.exe private\tu1\default-tu1.xex private\tu1\switches.toml
```

The preflight checks both input hashes, applies TU1 with XenonRecomp’s XEX patcher, and verifies the resulting title, media, version, and entry point. It prints the named import inventory and writes the patched image and the following files into the private directory.

| File | Contents |
| --- | --- |
| `counter-branches.tsv` | Calls and unlinked branches through the PowerPC counter register |
| `branch-classification.tsv` | Classification and evidence for every unlinked branch |
| `xenon-switches.toml` | Bounds-checked compiler switch targets in XenonRecomp’s format |
| `inline-switches-review.toml` | Verified inline target arrays whose selector bounds still need review |

TU1 has 101 compiler switches with verified bounds. At `0x826EA4C0`, two callers pass zero and the other two guard the unsigned selector at 9. At `0x828B7110`, the initial path and loop backedge both guard the unsigned selector at 28. The export at `0x829AE830` has 19 entries, the range permitted by its unsigned compare.

Seventeen byte-indexed dispatch sites reference runtime-populated tables. Three more sites index a callback table supplied by the caller, and two get the callback address from an argument register. These sites are omitted from the compiler switch export.

## Generate TU1 C++

Run the preflight first, then copy the TU1 config next to the patched XEX and switch export. Use a fresh generated directory for each run.

```text
copy tu1-codegen.toml private\tu1\tu1-codegen.toml
mkdir private\tu1\generated
build\upstream\XenonRecomp\XenonRecomp.exe private\tu1\tu1-codegen.toml "<checkout>\XenonUtils\ppc_context.h"
```

The generator patch makes the C++ switch read the same unsigned 32-bit register value as the guest compare and index. It skips verified switch tables and embedded exception records whose `.pdata` flags and pointers identify them as data. The TU1 config supplies eight function ranges and the addresses of all eight register save and restore routines.

Offline verification covers all 101 switches, their 3,008 case destinations, and 236 helper entry points. Opcode fixtures exercise counted branches, carry, big-endian update loads and stores, scalar reciprocal square root estimates, and VMX packing, saturation, and bounds compares. The scalar estimate and two-lane D3D half-float fixtures use reference values from the ReXGlue SDK. [ReXGlue SDK](https://github.com/rexglue/rexglue-sdk)

## Runtime work

The ABI check covers sparse 32-bit guest memory, big-endian loads and stores, and XenonRecomp’s indirect function table. The preflight recognizes 288 named function imports and classifies all 1,242 unlinked counter-register branch sites.

The verified TU1 generation emits no unresolved direct-branch placeholders, unsupported-opcode diagnostics, or fallback debug traps. All 18 previously unresolved sites jump to their original destinations inside six functions.

### Offline entry-point smoke test

Regenerate TU1 C++ with the current generator patch. Configure the private C++ directory and the matching XEX to enable the entry test.

```text
cmake -S . -B build "-DWRATHFALL_TU1_GENERATED_DIR=<private TU1 directory>/generated" "-DWRATHFALL_TU1_XEX=<private TU1 directory>/default-tu1.xex"
cmake --build build --target wrathfall_tu1_smoke wrathfall_xenon_abi_check
ctest --test-dir build -R xenon_ --output-on-failure
```

The headless smoke target maps the verified XEX, binds its 288 function import slots, and runs the TU1 entry with a guest stack, processor control region, and TLS. Kernel and XAM handlers cover the operations used during bootstrap, including dynamic XAM export lookup. Guest time-base reads and the performance-frequency import share a 50 MHz clock. The thread layout and clock use Xenia as a reference. [Thread layout](https://raw.githubusercontent.com/xenia-project/xenia/master/src/xenia/kernel/xthread.h) · [Guest clock](https://github.com/xenia-project/xenia/blob/master/src/xenia/emulator.cc)

The smoke test verifies that four guest workers ran the XAPI startup wrapper, entered the game's worker routine, and parked on guest events. The XAM and kernel video-mode queries both report 1280 × 720 progressive at 60 Hz in the Xbox 360's 48-byte big-endian structure. This sets the reported display mode. Game frame timing is independent of this query. [Xenia video-mode implementation](https://github.com/xenia-project/xenia/blob/master/src/xenia/kernel/xboxkrnl/xboxkrnl_video.cc)

TU1 continues past the query, receives its first physical allocation of 4,800 bytes, and calls `VdInitializeEngines`. The headless implementation validates the callback and microcode pointers and records their addresses. TU1 then registers a graphics interrupt callback and publishes its device pointer in a guest kernel global. [Xenia video exports](https://github.com/xenia-project/xenia/blob/master/src/xenia/kernel/xboxkrnl/xboxkrnl_video.cc)

The runtime answers the `ExGetXConfigSetting` query for `XCONFIG_USER_VIDEO_FLAGS` (category 3, setting `0xA`) with the widescreen value `0x00010000` for the 720p profile. It writes four big-endian bytes and reports the size as a big-endian 16-bit value when the guest requests it. [XConfig field reference](https://github.com/xenia-canary/xenia-canary/blob/canary_experimental/src/xenia/kernel/xconfig.h) · [XConfig query ABI](https://github.com/xenia-canary/xenia-canary/blob/canary_experimental/src/xenia/kernel/xboxkrnl/xboxkrnl_xconfig.cc)

`VdSetSystemCommandBufferGpuIdentifierAddress` stores an aligned, mapped guest address or clears it on null. `MmGetPhysicalAddress` translates TU1's 32 KiB ring, then `VdInitializeRingBuffer` validates that it fits in one live physical allocation and starts its read index at zero. `VdEnableRingBufferRPtrWriteBack` records the physical destination and block size parameter. The smoke test checks that TU1 initialized the writeback word through its guest alias and set a nonzero GPU identifier address. The headless command processor advances the read index and publishes writeback after executing each complete submission. [Xenia video exports](https://github.com/xenia-project/xenia/blob/master/src/xenia/kernel/xboxkrnl/xboxkrnl_video.cc) · [Xenia command processor](https://github.com/xenia-project/xenia/blob/master/src/xenia/gpu/command_processor.cc)

TU1 calls Xbox kernel ordinal `0x1DF`, labeled `KiApcNormalRoutineNop` in the import table, with a 19-word Type 3 PM4 `ME_INIT` packet at guest link register `0x82998AD8`. The headless handler checks the opcode and payload length, preserves the buffer, and returns zero. Xenia's video code notes a possible `VdVerifyMEInitCommand` role. The handler models TU1's observed use of the export and leaves hardware command execution for the GPU runtime. [Xenia video exports](https://github.com/xenia-project/xenia/blob/master/src/xenia/kernel/xboxkrnl/xboxkrnl_video.cc) · [Xenia PM4 command processor](https://github.com/xenia-project/xenia/blob/master/src/xenia/gpu/command_processor.cc)

The XenonRecomp instruction hook routes TU1's read of Xenos `CP_PROG_COUNTER` at `0x7FC8112C` to the headless runtime. The handler verifies that TU1 copied the validated packet byte for byte into its GPU ring and reports an idle counter of zero. TU1 initializes two graphics DPC structures and parks two graphics workers on guest events. GPU command submission then goes through normal big-endian MMIO writes to the Xenos ring write-pointer register. [Xenia Xenos MMIO mapping](https://github.com/xenia-project/xenia/blob/master/src/xenia/gpu/graphics_system.cc)

The synchronous headless command processor handles the observed startup PM4 packets, including indirect buffers, shader loads, bin predicates, and shader completion writes. It verifies that the 24 initial zero-pitch draws have no shaders that can export to memory. TU1 continues through EDRAM setup and queues a 1280 × 720 front buffer via `VdSwap`. The default CPU-only smoke check verifies dispatch and draw state, then leaves the first depth-only rectangle pending for a renderer. Earlier missing imports, unmapped branches, and memory faults fail the test. [Xenia command processor](https://github.com/xenia-project/xenia/blob/master/src/xenia/gpu/command_processor.cc) · [Xenia rasterization checks](https://github.com/xenia-project/xenia/blob/master/src/xenia/gpu/draw_util.cc)

For offline renderer work, pass `--capture-first-draw <new private directory>` after the patched XEX argument. It records both shaders as big-endian microcode, the GPU register state, the first vertex fetch, and the command buffer with the pending draw's word index. Keep those files local with the TU1 data.

The private shader probe translates the captured programs using Xenia's shader translator. In the captured 482-word command batch, word 238 is the depth draw, word 382 converts an EDRAM color surface to the 1280 × 720 front buffer, and word 409 requests presentation of that same buffer. [Xenia shader translator](https://github.com/xenia-project/xenia/tree/95a5c3ee250f80c3b9d139658649d9ff6db3eec/src/xenia/gpu)

### Offline Vulkan first frame

Set `WRATHFALL_XENOS_SHADER_SOURCE_DIR` to the same pinned Xenia checkout with its Vulkan-Headers submodule. Use the private shader probe to translate the captured `startup.vs` into `startup-vs.spv` in the capture directory. Keep the original capture alongside the SPIR-V so the runtime can check that it matches TU1's live shader instructions.

```text
cmake -S . -B build "-DWRATHFALL_XENOS_SHADER_SOURCE_DIR=<Xenia checkout>"
cmake --build build --target wrathfall_tu1_smoke
build\wrathfall_tu1_smoke.exe private\tu1\default-tu1.xex --vulkan-first-frame private\first-draw private\first-frame.rgba
```

The optional backend executes the startup depth rectangle in Vulkan using D24S8 and 4× MSAA. The validated rectangle covers all sample positions and writes constant depth and stencil, so each pixel's readback value can be packed into its four Xenos EDRAM sample locations. The command processor delivers the guest graphics interrupt on the requested CPU, then dispatches Xenia's RGBA8 resolve shader into the title's tiled front buffer. `VdSwap` consumes that buffer. A Vulkan untile pass loads the native front-buffer image and reads it back. The exporter applies the image view's channel swizzle to the readback and writes 3,686,400 bytes of row-major RGBA8. A separate pattern checks tile addresses and color channel ordering with nonzero values.

The expected first TU1 startup image is opaque black. The offline check requires every pixel to match and waits for GPU ring writeback before saving the frame. The Vulkan startup backend requires a Vulkan 1.3 device with D24S8, 4× MSAA and sample-zero depth/stencil resolve. [Xenia resolve shader](https://github.com/xenia-project/xenia/blob/95a5c3ee250f80c3b9d139658649d9ff6db3eec/src/xenia/gpu/shaders/resolve_fast_32bpp_1x2xmsaa.xesli) · [Vulkan image readback](https://docs.vulkan.org/refpages/latest/refpages/source/vkCmdCopyImageToBuffer.html)

### Vulkan video startup

```text
build\wrathfall_tu1_smoke.exe --verify-vulkan-presentation
build\wrathfall_tu1_smoke.exe private\tu1\default-tu1.xex --capture-video-draw private\first-draw private\video-draw --disc "<extracted original Xbox 360 disc folder>"
wrathfall_xenos_probe private\video-draw\startup.vs private\first-draw\video-vs --video-uv
wrathfall_xenos_probe private\video-draw\startup.ps private\first-draw\video-ps --video-uv
build\wrathfall_tu1_smoke.exe --verify-vulkan-video private\first-draw
build\wrathfall_tu1_smoke.exe private\tu1\default-tu1.xex --vulkan-second-frame private\first-draw private\first-frame.rgba --disc "<extracted original Xbox 360 disc folder>"
build\wrathfall_tu1_smoke.exe private\tu1\default-tu1.xex --vulkan-continue private\first-draw private\first-frame.rgba --disc "<extracted original Xbox 360 disc folder>"
```

Copy the video capture's `startup.vs` and `startup.ps` into the shader directory under the names `video.vs` and `video.ps`. The `--video-uv` setting retains the texture coordinates between the translated shaders. The patterned video test checks the translated shaders against the expected YUV conversion. Keep the captures and translated shaders with your local build.

The renderer uploads the loading video's three linear 8-bit planes with their guest row pitches. It executes TU1's vertex and pixel programs and returns their RGBA output to Xenos EDRAM. The guest resolves and presents the result through its original command stream. The runtime delivers 60 Hz vertical blank interrupts so TU1 can complete its display queue. Both headless commands above save the first two completed 1280×720 frames after GPU ring writeback. The second capture adds `-2` to the output filename stem. Use a different output filename for each run. [Vulkan rendering attachments](https://docs.vulkan.org/refpages/latest/refpages/source/VkRenderingAttachmentInfo.html) · [Xenia vertical blank interrupts](https://github.com/xenia-project/xenia/blob/95a5c3ee250f80c3b9d139658649d9ff6db3eec/src/xenia/gpu/graphics_system.cc)

The presentation test feeds synthetic pixels to the same Vulkan compositor used by the title. It verifies color channel order with a GPU readback, then presents to a hidden Win32 swapchain before and after resizing. The diagnostic `--vulkan-live <private shader directory> --disc <extracted disc folder>` mode opens the WrathFall window for the supported startup draws. [Vulkan Win32 surface](https://docs.vulkan.org/refpages/latest/refpages/source/VK_KHR_win32_surface.html) · [Vulkan queue presentation](https://docs.vulkan.org/refpages/latest/refpages/source/vkQueuePresentKHR.html)

`ExRegisterTitleTerminateNotification` reads the guest callback and priority from the big-endian registration record. The runtime stores registrations for the current title and removes them by callback address. TU1 registers callback `0x829F0698` at guest LR `0x829F0880`. Callback dispatch during title shutdown remains pending. [Xenia kernel implementation](https://github.com/xenia-project/xenia/blob/master/src/xenia/kernel/xboxkrnl/xboxkrnl_modules.cc)

The worker at `0x829EC6D0` parks in `KeWaitForMultipleObjects` until one of its three guest events is signaled. TU1 sets the third event and the worker receives wait index 2 before continuing into audio initialization. The scheduler also supports waiting for all supplied guest events. It consumes synchronization events when the wait succeeds and keeps notification events signaled.

TU1 submits an audio buffer through the guest XAudio callback. The runtime converts its big-endian samples to interleaved 48 kHz PCM in memory. Host playback and XMA decoding remain pending. The read-only disc mount exposes the extracted original files under `game:\` and `D:\`. TU1 reads the content index, the English coalesced configuration, and the global shader cache through that mount. Offline input polling returns the disconnected-controller status. The windowed path maps gamepad state and vibration through Windows XInput. The offline runtime offers the title no connected Xbox network.

The physical allocator supports 4 KiB, 64 KiB, and 16 MiB Xbox pages. It honors the requested physical bounds and guest address alignment. The `0xA`, `0xC`, and biased `0xE` banks and the low physical-memory window at `0x7F000000` share backing storage through Windows placeholder mappings. `MmGetPhysicalAddress` translates addresses within live allocations in those windows. `MmSetAddressProtect` changes the requested guest pages across every alias, and `MmQueryAddressProtect` reports the guest cache flags for each page. The ABI check verifies translation through all four aliases, interior offsets, and allocation boundaries alongside coherent writes, overlap prevention, subrange protection, and zeroing on reuse. Freeing a guest allocation removes access through its aliases and makes the range reusable. Windows retains the backing page commitment until the runtime closes. [Xbox memory layout in Xenia](https://github.com/xenia-project/xenia/blob/master/src/xenia/memory.cc) · [Windows mapping and commit behavior](https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-createfilemappinga#parameters)

The headless scheduler runs guest threads cooperatively on Windows fibers. Each guest thread has its own stack, processor control region, and TLS values. The scheduler switches threads at startup, waits, and explicit yields. It models guest affinity and base-priority changes as thread metadata and publishes waitable timer expirations to the guest. APC delivery and general guest exception dispatch remain pending. [Windows fibers](https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-createfiberex)

### Offline title-menu checkpoint

TU1 submits 153 frames of the loading sequence and loads the front-end assets. The Vulkan backend handles the observed 32-bit and 64-bit zero-color rectangles, including multisampled targets. The title menu and gameplay still need validation.

```bat
build\wrathfall_tu1_smoke.exe --verify-vulkan-menu-clear private\first-draw
build\wrathfall_tu1_smoke.exe private\tu1\default-tu1.xex --capture-unsupported-draw private\first-draw private\next-draw --disc "<extracted original Xbox 360 disc folder>"
```

The clear check exercises sample boundaries, EDRAM tile wrapping, and rejection of a batch with an unsupported vertex. The second command runs without a window and saves the first rejected renderer draw in a new private directory. Keep these captures and the files generated from your own disc and title update in `private`. [Building the shader tools](graphics-reference/BUILD.md)
