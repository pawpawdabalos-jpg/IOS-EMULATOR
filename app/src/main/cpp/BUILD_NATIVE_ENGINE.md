# Building the LOKO2K Native C++17 Engine (libloko2k_engine.so)

This cloud Android build container does **not** include Android NDK or CMake (`/opt/android/sdk/ndk` and `/opt/android/sdk/cmake` are absent), so `externalNativeBuild` is intentionally omitted from `app/build.gradle.kts` to guarantee the APK compiles cleanly.

## Local NDK Integration Steps
1. Install **Android NDK r26+** and **CMake 3.22.1+** via Android Studio SDK Manager.
2. Add the following blocks inside `android { ... }` in `app/build.gradle.kts`:
   ```kotlin
   defaultConfig {
     ndk {
       abiFilters += listOf("arm64-v8a")
     }
     externalNativeBuild {
       cmake {
         cppFlags += "-std=c++17"
       }
     }
   }
   externalNativeBuild {
     cmake {
       path = file("src/main/cpp/CMakeLists.txt")
       version = "3.22.1"
     }
   }
   ```
3. Rebuild on an ARM64 Android 14+ device. `EmulatorBridge.isNativeLoaded` will automatically flip to `true` and invoke `libloko2k_engine.so` over JNI.

## Missing Subsystems Required to Boot NBA 2K26 Arcade Edition
Executing a commercial Apple Arcade title on Android requires substantial engineering beyond the starter NDK layer included here:
- **FairPlay DRM**: App Store / Apple Arcade IPAs ship encrypted (`LC_ENCRYPTION_INFO_64 cryptid != 0`) and cannot run without a decrypted Mach-O executable.
- **Full ARM64 / ARM64e Execution**: Complete A64, NEON/ASIMD, FP16, atomics, PAC stripping, signal/exception handling, and a JIT (e.g., Dynarmic) or native hypervisor-compatible execution layer.
- **dyld Dynamic Linker**: Segment mapping, rebase/bind opcodes, lazy symbol stubs, TLS, and Objective-C class/protocol/selector registration (`objc_msgSend`).
- **Apple Private & Public Frameworks**: Clean-room shims for Foundation, CoreFoundation, CoreGraphics, CoreText, UIKit, QuartzCore, AudioToolbox/AVFoundation, GameController, and Apple Arcade GameKit/entitlements.
- **Metal -> Vulkan Translation**: Translating Metal Shading Language / AIR bytecode to SPIR-V, plus mapping `MTLDevice`, `MTLCommandQueue`, `MTLRenderPipelineState`, argument buffers, and IOSurface/CAMetalLayer swapchains to Vulkan.
