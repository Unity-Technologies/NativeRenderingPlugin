# Insta360StreamPlugin

Stream dual-fisheye video from an Insta360 camera into Unity on Windows. The sample scene uses a sphere with front and back stream textures.

## Pipeline

Native workers decode H.264/H.265 and enqueue frames in bounded per-stream queues. At frame end, a Unity render-thread callback uploads frames on Direct3D 11 or 12. The C# component registers textures and replaces them when the decoded dimensions change.

On Windows Direct3D 12, Enable Zero Copy prioritizes D3D12VA in Auto mode for NV12 output. Direct copies to Unity require 8-bit NV12 and a decode configuration where FFmpeg 8.1 uses separate reference textures. Other configurations use CPU-staged uploads. If a direct copy fails permanently, only that stream switches to CPU-staged uploads until it is restarted.

## Build and run

1. Install Visual Studio 2022 with C++ support and restore the project's Direct3D 12 NuGet package.
2. Place Insta360 Camera SDK 2.2.4 in `PluginSource/third_party/CameraSDK` and FFmpeg 8.1 LGPL shared in `PluginSource/third_party/ffmpeg`, or set `INSTA360_SDK_DIR` and `FFMPEG_DIR` to the corresponding roots. Building requires neither CUDA Toolkit nor NPP.
3. Build the native Visual Studio solution for x64. Run `PluginSource/scripts/deploy_plugins.ps1` to deploy the plugin and runtime libraries, including CameraSDK.dll and FFmpeg's avcodec-62.dll, avutil-60.dll and swscale-9.dll. The native test harness uses `PluginSource/CMakeLists.txt`.
4. Open UnityProject and its sample scene. Assign the dual-fisheye material to the sphere renderer and the component's Skybox Material field. Choose the decoder backend, resolution and bitrate in the Inspector. Enable Video Save to record. An empty recording path uses Unity's persistent data directory.

## Roadmap

The default NV12 output uploads full-resolution R8 luma and half-resolution RG16 interleaved UV. Hardware NV12 and software YUV420P decoding bypass `sws_scale`. `FishEyeSkybox.shader` flips the image vertically and converts it to RGB using the reported BT.709, BT.601 or BT.2020 matrix and limited or full range. Select RGBA under Output Format for the legacy path.

Possible next steps include lens calibration and stitching metadata, gyro stabilization and live audio playback.

## Licenses

Project code uses MIT. Unity sample code is subject to the Unity Companion License. The Insta360 SDK has separate terms. The specified FFmpeg shared build uses LGPL. Preserve its notices and comply with its redistribution terms when shipping the DLLs.
