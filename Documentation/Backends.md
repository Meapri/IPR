# Backends and Building

IPR shares `IPRCore` across four GPU backends. Each backend executes the pass schedule produced by `FrameBuilder`, selecting specialized GPU paths (such as tile shaders or programmable blending) when the hardware supports them and falling back to general multi-pass forms otherwise.

## Metal (iOS and macOS)

- **Targets**: `IPRCore`, `IPRPlatform`, `IPR` (defined in [Package.swift](../Package.swift)).
- **Requirements**: Swift 6.0, C++20, Xcode with the Metal Toolchain, iOS 15+ or macOS 12+.
- **Capabilities**: Uses Metal render, compute, and blit encoders, imageblock/SIMD-accelerated separable blurs on Apple Silicon GPUs, IOSurface triple-buffered presentation (`SurfaceOutput`), and `HostView` (`UIView` / `NSView`).

```sh
swift build
swift test                           # set MTL_DEBUG_LAYER=1 to enable Metal validation
```

See [Example/Apple/README.md](../Example/Apple/README.md) for the interactive macOS lab app.

## Portable Core (CMake)

- **Targets**: `IPRCore`, `IPRClipper2`, and portable CTest suites (`Tests/Native`).
- **Requirements**: CMake 3.20+ and a C++20 compiler.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

## Vulkan (Android)

- **Targets**: `IPRVulkanResources` (standalone Vulkan resource wrappers), `IPRVulkan` (executor and SPIR-V shader pipelines), `IPRAndroid` (Android logging and `Bitmap` interop).
- **Requirements**: Android NDK 29+, CMake 3.22+, JDK 17+, Gradle 8.14+, Android SDK platform 36.
- **Execution model**: Synthesizes `VkImageMemoryBarrier` layout and access transitions directly from `FrameSchedule::transitions`, rasterizes vector paths on compute queues into shared atlases, handles `ANativeWindow` swapchain pre-rotation for 90°/180°/270° display transforms, and retires transient resources after submission fences signal.

Cross-compile and run the native and Vulkan GPU CTest suites on an Android device:

```sh
cmake -S . -B .build/android-arm64-debug \
  -DCMAKE_TOOLCHAIN_FILE="$ANDROID_HOME/ndk/29.0.14206865/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-26 -DANDROID_STL=c++_static \
  -DBUILD_TESTING=ON -DCMAKE_BUILD_TYPE=Debug
cmake --build .build/android-arm64-debug -j 8
python3 Scripts/Android/run-native-tests.py .build/android-arm64-debug \
  --adb "$ANDROID_HOME/platform-tools/adb" --serial DEVICE_SERIAL
```

See [Example/Android/README.md](../Example/Android/README.md) and [Tests/Vulkan/README.md](../Tests/Vulkan/README.md) for APK builds, validation layers, and standalone resource tests.

## Vulkan (Linux, Wayland)

- **Targets**: `IPRVulkan` and `IPRVulkanResources`, on by default on Linux (`IPR_VULKAN_WAYLAND`), and `ipr_wayland_smoke`.
- **Requirements**: CMake 3.20+, a C++20 compiler, `glslc` and the Vulkan loader. Vulkan-Headers come from the system, from `IPR_VULKAN_HEADERS`, or from a pinned download. The smoke test also needs `wayland-client`, `wayland-scanner`, `wayland-protocols` and `IPR_LAYER_SHELL_XML`.

```sh
cmake -S . -B .build-linux -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build .build-linux
ctest --test-dir .build-linux --output-on-failure
Tests/Wayland/run-nested.sh .build-linux OUT_DIR   # isolated headless Hyprland; captures into OUT_DIR
```

`vulkan::WindowOutput` presents to a `wl_surface` the host created and gave a role:

```cpp
auto output = std::make_shared<vulkan::WindowOutput>(*device);
renderer.setOutput(output);
output->attachWayland(display, surface, widthPx, heightPx);   // after acknowledging the first configure
output->resizeWayland(widthPx, heightPx);                     // the next frame replaces the swapchain
output->detachWayland();                                      // before unmapping or destroying the surface
```

- **Pacing**: a frame is drawn only by `renderIfNeeded()`, and only when a redraw is pending. Call it once per `wl_surface.frame` callback. FIFO is the default; a host paced by frame callbacks can choose `VK_PRESENT_MODE_MAILBOX_KHR`, which does not wait for the queue a second time and costs one more image.
- **Transparency**: swapchains are `PRE_MULTIPLIED` where the surface supports it. Glass over a transparent part of the surface draws its fill, shadow and rim only, because a client cannot read what lies below its surface. A vibrant filter maps what is already drawn, so over a transparent part it draws nothing: use plain colors there.
- **Compositor-owned glass**: where the compositor draws a panel's glass, `BackdropLayer::setEnabled(false)` on the panel's own glass layer skips its capture and filters. Backdrops above it, such as a lens, keep working.
- **Hiding**: `detachWayland()` destroys the swapchain and has the renderer free its images and buffers (`LayerRenderer::releaseDeviceMemory()`). Pipelines stay, so showing again compiles nothing.
- **Pipeline cache**: `Device::Options::pipelineCachePath`, by default `$XDG_CACHE_HOME/uiui-linux/ipr-vk-pipeline.cache` or the same under `~/.cache`. It is saved when the device is destroyed, a surface is detached or `prepare()` finishes; a process that may be killed calls `Device::savePipelineCache()` once its pipelines exist.
- **Lifetime**: destroy the device before `main` returns, not from a static destructor.

## WebGPU (Browser and Native Dawn)

- **Target**: `IPRWebGPU` (`Source/Platform/WebGPU`), coded against `webgpu.h` with embedded WGSL shaders generated by `Scripts/embed-shaders.py`.
- **Execution model**: Runs Core's general pass forms over explicit render/compute/copy encoders, a ring-buffered upload arena for uniforms and dynamic vertices, and lazy pipeline creation.
- **Browser build**: Uses Emscripten (`Scripts/fetch-emsdk.py`) with Dawn's `emdawnwebgpu` port (`Scripts/fetch-dawn.py`).
- **Native build (Dawn)**: Configure with `-DIPR_WEBGPU=ON` to build `IPRWebGPU` and its headless GPU test suite (`Tests/WebGPU`) against local Dawn binaries fetched into `External/`.

```sh
python3 Scripts/fetch-dawn.py
cmake -S . -B .build/webgpu-release -DCMAKE_BUILD_TYPE=Release -DIPR_WEBGPU=ON
cmake --build .build/webgpu-release
ctest --test-dir .build/webgpu-release --output-on-failure
```

## WebGL 2.0 (Browser Fallback)

- **Target**: `IPRWebGL` (`Source/Platform/WebGL`), using GLSL ES 3.00 (`#version 300 es`) shaders embedded by `Scripts/embed-shaders.py`.
- **Execution model**: Provides broad browser fallback when `navigator.gpu` is unavailable. Compute passes used by other backends (such as SDF generation, path rasterization, luminance reduction, and separable blur) execute as full-screen fragment passes over offscreen framebuffers with UBO-backed uniforms.

Build both WebGPU and WebGL 2 browser artifacts (pass `--backend webgl` to build WebGL 2 only):

```sh
python3 Scripts/fetch-emsdk.py
python3 Scripts/fetch-dawn.py        # required for WebGPU only
python3 Scripts/build-browser.py
```

See [Example/Web/README.md](../Example/Web/README.md) for serving and running the browser demo.
