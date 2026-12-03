# Offline TU1 Vulkan depth replay

These tools load a private capture from `wrathfall_tu1_smoke --capture-first-draw`. They run without a game window.

1. Check out [Xenia](https://github.com/xenia-project/xenia/tree/95a5c3ee250f80c3b9d139658649d9ff6db3eec) at `95a5c3ee250f80c3b9d139658649d9ff6db3eec` into a directory called `xenia` alongside this file. Initialize its submodules.
2. Apply `xenia-windows-clang.patch` inside that checkout. This selects the Windows aligned allocator under Clang.
3. Copy `xenia-build-version.h` to `xenia/build/version.h`. Configure this directory with x64 `clang-cl` and Ninja from a Visual Studio Developer Command Prompt, then build both probe executables.
4. Run `wrathfall_xenos_probe <capture>/startup.vs <capture>/startup-vs` and `wrathfall_xenos_probe <capture>/startup.ps <capture>/startup-ps`.
5. Run `wrathfall_vulkan_pipeline_probe <capture>/startup-vs.spv <capture>/startup-ps.spv <capture>/vertex-fetch-0.bin`.

The replay uses a float depth attachment, 4× MSAA, and a sample-zero resolve. It reconstructs the fourth rectangle vertex from the captured three vertices. The shader, vertex bytes, and depth readback stay private. The probe has no runtime integration and requires a Vulkan 1.3 device with 4× depth rendering and depth clamp.
