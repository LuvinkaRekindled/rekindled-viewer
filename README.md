<img align="left" width="110" height="110" src="branding/rekindled/rekindled-icon.svg" alt="Rekindled Viewer icon"/>

# Rekindled Viewer

**[Features](doc/FEATURES.md)** &middot; **[Download](https://sl-op.com/rekindled)** &middot; **[Build](#building)**

**Rekindled** is a viewer for Second Life and OpenSim worlds, built on **[Firestorm](https://www.firestormviewer.org)** ([Firestorm source](https://github.com/FirestormViewer/phoenix-firestorm)). Everything Firestorm gives you stays: its interface, RLVa, the radar, and the developer and debug tools. What changes is the engine underneath: a new renderer that talks to the graphics card through Vulkan only.

> **Status:** the beta is now available, with prebuilt releases for Windows and Linux: [sl-op.com/rekindled](https://sl-op.com/rekindled). Please do not report problems with this viewer to the Firestorm project.

<br clear="left"/>

## Donate to Luvinka

Rekindled is free. If you'd like to chip in, donations go in-world: the Donate button on [sl-op.com/rekindled](https://sl-op.com/rekindled/#donate) opens the payment box in your Second Life viewer. You can also support Luvinka on Patreon: [patreon.com/Luvinka](https://patreon.com/Luvinka).

## What is different from Firestorm

The main points are below. [The full list](doc/FEATURES.md) also covers accessibility, building tools and the Firestorm bugs fixed here.

- **Vulkan only, no OpenGL.** The old OpenGL drawing code is gone. A graphics card needs Vulkan 1.3 with descriptor indexing (bindless sampled images, at least 1024 slots), multi-draw indirect, indirect first instance and buffer device addresses. A card without them gets a plain message at start-up; there is no fallback path. The Windows release also needs a CPU with AVX2.
- **Draws come from scene tables, not draw lists.** Geometry, materials and textures live in persistent GPU tables addressed by bindless handles. The render worker draws from those rows with indirect draws and GPU occlusion culling, instead of the per-pass draw lists the main thread used to build every frame.
- **New shaders.** The stock shader set is replaced by native GLSL 460 programs, compiled to SPIR-V at start-up and cached on disk. They live in `indra/newview/app_settings/shaders/native/`, listed in its `manifest.txt`.
- **Built for many cores.** A render thread records for the GPU, a shared worker pool does visibility, shadow preparation, avatar animation, palettes and texture work, and audio has its own thread.
- **Avatars in crowds.** Each avatar's pose is a job on the pool and overlaps with the rest of the update; hidden or far avatars update less often; rigged meshes that bake to the same data share one buffer; rigged draws are merged by memory block.
- **Optional ray tracing** on cards with ray tracing hardware: ray traced sun shadows with soft edges, ray traced reflections and ray traced water. It is off by default.
- **Upscaling:** AMD FidelityFX FSR 3.1 (experimental). It runs on any supported card and works best on a dedicated one.
- **Accessibility:** screen reading through NVDA, the Windows voice or speech-dispatcher, keyboard access to nearby people, objects and pie menus, and an auto-walk key.
- **Audio:** OpenAL Soft replaces FMOD, with optional HRTF.
- **Faster loading:** shader and pipeline caches, and a decoded texture disk cache with BC7 compression.

How much faster it is depends on the scene, the crowd and the machine, so there is no single figure here: the measurements we have come from a few machines, different scenes and different days, and they cannot be added up. The design notes and measurements are not part of this repository.

## Recommended

- Turn on Preferences > Graphics > Hardware Settings > Compression to save VRAM.
- Try Preferences > Graphics > Vulkan > Upscaling at 67%. Hit OK to save it, then restart the viewer.
- If you're getting more FPS than you need, try turning on Vsync to keep your GPU and CPU cooler in Preferences > Graphics > Rendering.
- To see the world sooner after a teleport, press Ctrl+Alt+Shift+S (Show Debug Settings) and change `TeleportArrivalDelay` from 2 to 0.5. On a slower computer or connection you may see more of the place still appearing after you land; set it back to 2 if that bothers you.

## Versions

Rekindled has its own version, written like `0.99.01` (major.minor.patch, the minor and the patch with two digits), followed by a build number (the number of commits), and it shows the Firestorm version it is based on in parentheses: `0.99.01.1351 (Firestorm 7.2.5)`. The version is in `indra/newview/VIEWER_VERSION_REKINDLED.txt`; the Firestorm version it is based on stays in `indra/newview/VIEWER_VERSION_FS.txt`.

## Building

Rekindled builds like Firestorm does, with a few extra pieces. Step by step instructions for your platform:

- [Windows](doc/building_windows.md)
- [Linux](doc/building_linux.md)

Windows and Linux are the platforms Rekindled is built and tested on: the Windows release is built with Visual Studio 2022, the Linux release on Ubuntu with GCC 14. macOS is not supported.

Configure with the open-source configuration, then turn the Vulkan renderer on:

```
autobuild configure -c ReleaseFS_open -A 64
cd build-vc170-64     # Linux: build-linux-x86_64
cmake . -DUSE_VULKAN:BOOL=ON -DVULKAN_SDK_DIR=<Vulkan SDK root>     # Linux: see its page
cd ..
autobuild build -A 64 -c ReleaseFS_open --no-configure
```

### What you need besides Firestorm's usual toolchain

| What | Needed for | Where from | How the build finds it |
|---|---|---|---|
| **Vulkan SDK** (LunarG), including the static glslang and SPIRV-Tools libraries | the renderer (required) | [vulkan.lunarg.com](https://vulkan.lunarg.com) | `-DVULKAN_SDK_DIR=<root>` or the `VULKAN_SDK` environment variable |
| **OpenAL Soft**, as an autobuild package | audio (required) | downloaded for you (Windows: 1.24.3 from [3p-openal-soft](https://github.com/LuvinkaRekindled/3p-openal-soft); Linux: 1.24.2) | named in `autobuild.xml`; nothing to set |
| **AMD FidelityFX SDK v1.1.4** (MIT), built to static libraries | the FSR upscaler (optional) | [FidelityFX SDK](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK) | Windows: `-DFFX_SDK_DIR=<root>`; the exact build flags are in `indra/llrender/CMakeLists.txt`. Linux: the SDK's own build files are Windows only, so `indra/llrender/ffx-linux/` builds the libraries with GCC (its `CMakeLists.txt` explains it; `patch_sdk.py` changes the copy of the SDK it compiles) from a Windows build of the SDK's shaders, and `-DFFX_LINUX_DIR=<folder>` tells the viewer where they are. Without it the build still works, without FSR |
| **NVIDIA DLSS SDK** | the neural rendering option (local builds only, optional) | [NVIDIA DLSS](https://github.com/NVIDIA/DLSS) | `-DREKINDLED_LOCAL_NVIDIA=ON -DDLSS_SDK_DIR=<root>`. Never part of a release build; you take NVIDIA's terms on yourself |
| **NVDA controller client** (LGPL 2.1) | speaking through the NVDA screen reader (Windows, optional) | `controllerClient.zip` from [NV Access](https://www.nvaccess.org) | nothing links against it: put `nvdaControllerClient.dll` (x64) beside the viewer, or set the `NVDA_CONTROLLER_DIR` environment variable to its folder before making the installer |

The defaults of `DLSS_SDK_DIR` and `FFX_SDK_DIR` in `indra/llrender/CMakeLists.txt` are folders on the original build machine: set them for yours. A few developer-only diagnostics in the code (live debug keys, crash and trace logs, dumps) also read or write fixed paths on that machine; they are not needed to build or run the viewer.

This repository has been built from a working tree with local copies of the SDKs above. A from-scratch build on another machine has not been tried, so expect to find gaps in these notes.

## Running

On Linux, screen reading needs `speech-dispatcher` and a voice for it, such as `espeak-ng`.

The viewer always draws with Vulkan. The `RK_VK_*` environment variables and the `RK*` settings are developer switches for diagnostics and measuring; the defaults are what the viewer is meant to run with.

## License

Firestorm and the Second Life viewer it derives from are available under the GNU Lesser General Public License, version 2.1 (see `LICENSE`). Third-party components keep their own licenses. Rekindled is an independent derivative and is not an official Firestorm or Linden Lab product. See the [Third-Party Viewer Policy](https://secondlife.com/corporate/third-party-viewers) for the rules that apply to viewers for Second Life.
