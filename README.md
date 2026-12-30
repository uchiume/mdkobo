# mdkobo

A small Windows viewer that renders 3D models with Win32 and Vulkan.

It shows a textured cube (glTF format) that is embedded in `mdkgltf.dll` as a resource. If you pass a glTF file on the command line, it also shows that model in the same scene. A mode argument hides the built-in cube so that only the glTF model is shown.

This repository also contains [mdkvr](#mdkvr-vr-viewer), a VR viewer built with OpenXR, and [MDKApp](#mdkapp-node-tree-viewer), a viewer that shows the node tree of the models next to the 3D view. Both use the same Vulkan renderer and glTF loader.

## Features

- Plain Win32 API and Vulkan 1.1 (no framework)
- The Vulkan renderer (`mdkvulkan.dll`) is shared with [mdkvr](#mdkvr-vr-viewer), the VR viewer in this repository. mdkobo uses its window API (`Init` and `Draw`), and mdkvr its VR API (`InitStereo` and `DrawStereo`)
- Built-in cube model
  - The model (`Cube.gltf`, `Cube.bin`) and its texture (`Cube.png`; `Cube.dds` is also embedded) are resources of `mdkgltf.dll`, and are loaded with the same glTF loader as files (`CMDKglTF::LoadglTFResource`)
  - The shaders are resources of `mdkvulkan.dll`
- glTF 2.0 models (`.gltf` and `.glb`), loaded by the `mdkgltf` DLL with the [Microsoft glTF SDK](https://github.com/microsoft/glTF-SDK)
  - Reads meshes (positions, normals, `TEXCOORD_0`, indices), materials, and the node hierarchy
  - Reads node-level `MSFT_lod` (the `ids` of the lower LOD nodes and the `MSFT_screencoverage` values in `extras`)
  - Reads [`KHR_node_visibility`](https://github.com/KhronosGroup/glTF/tree/main/extensions/2.0/Khronos/KHR_node_visibility): a node with `"visible": false` is not drawn, and neither are its descendants, even those with `"visible": true`. A node without the extension is visible. The extension is only read; files are not written. In MDKApp, nodes can also be shown and hidden while running (see [MDKApp](#mdkapp-node-tree-viewer))
  - Triangle strips and fans are converted to triangle lists
  - Reads meshes compressed with `KHR_draco_mesh_compression` (decoded with [Draco](https://github.com/google/draco)). The decoded vertices are in Draco's order, and triangles that the encoder removed (degenerate triangles) are not restored
  - Vertex data and indices shared by several primitives are read once and uploaded to the GPU once
  - Each node is drawn with its world matrix, and each primitive with its material's base color and base color texture
  - Materials with the alpha mode `BLEND` are drawn transparent (see [Transparency](#transparency))
  - Several glTF files can be shown together (see [Running](#running))
  - Plays the first animation of each file in a loop (translation, rotation, scale, and skins; see [Animation](#animation))
  - Texture images: PNG (decoded to RGBA with [LodePNG](https://github.com/lvandeve/lodepng)) and DDS (DXT1, DXT3, DXT5, uploaded compressed as BC1, BC2, BC3 with the mipmaps in the file, read in the same way as `loadDDS` in the [opengl-tutorial](https://www.opengl-tutorial.org/beginners-tutorials/tutorial-5-a-textured-cube/)). The format is detected from the image data, so a DDS file can be referenced from `uri`
- GPU-driven rendering
  - The vertices and indices of all models are stored in one vertex buffer and one index buffer in device-local memory (VRAM). If a buffer does not fit in VRAM, it is placed in main memory instead, which the GPU reads over PCIe (see [GPU memory](#gpu-memory))
  - Per-object data (model matrix, base color, bounding sphere, draw command) is stored in a storage buffer
  - Objects with the same geometry are drawn as instances of one indirect draw command (see [Instanced drawing](#instanced-drawing))
  - A compute shader counts the instances of each indirect draw command, and the commands are drawn with one `vkCmdDrawIndexedIndirect` per texture (`multiDrawIndirect`)
  - Both models use the same shaders
- Level of detail with `MSFT_lod`, selected on the GPU by screen coverage (see [Level of detail (MSFT_lod)](#level-of-detail-msft_lod))
- Frustum culling on the GPU (see [Frustum culling](#frustum-culling))
- Two-pass occlusion culling on the GPU (see [Occlusion culling](#occlusion-culling))
- Models are drawn at the positions and sizes stored in the model data (they may overlap)
- GLSL shaders are compiled to SPIR-V at build time
- Mouse controls to orbit the camera around a target point, move (pan) the target point, and zoom in and out
- Frame rate and culling statistics in the title bar, and keys to turn vertical sync, LOD switching, frustum culling, and occlusion culling on or off
- Handles window resizing and minimizing (the swapchain is recreated, and the aspect ratio follows the window)

## Requirements

- Windows 10 / 11 (x64)
- A GPU and driver that support Vulkan 1.1 with these features:

| Feature | Required | Notes |
| --- | --- | --- |
| `multiview` (Vulkan 1.1) | Yes | The scene is drawn with a multiview render pass with one view (the same render pass draws both eyes in mdkvr). The program stops with an error if it is not supported |
| `drawIndirectFirstInstance` | Yes | The start of each indirect draw's instance list is passed as `firstInstance`. The program stops with an error if it is not supported |
| `multiDrawIndirect` | No | Without it, the indirect draws are issued one at a time |
| `VK_EXT_sampler_filter_minmax` (for `D32_SFLOAT` and `R32_SFLOAT`) | No | Needed to build the depth pyramid. Without it, occlusion culling is not available (`Occlusion N/A` in the title bar) |
| `textureCompressionBC` | No | Needed for DDS textures. Without it, DDS textures are drawn white |
| `VK_EXT_memory_budget` | No | Used to decide whether the vertex and index buffers fit in VRAM. Without it, a buffer is placed in main memory only when the allocation in VRAM fails |

## Build prerequisites

| Prerequisite | Notes |
| --- | --- |
| Visual Studio 2022 | "Desktop development with C++" workload (toolset v143) |
| [Vulkan SDK](https://vulkan.lunarg.com/) (1.4.357.0 tested) | Found through the `VULKAN_SDK` environment variable, which the SDK installer sets |
| [GLM](https://github.com/g-truc/glm) | Placed in `thirdparty\glm` next to this repository (see below) |
| [LodePNG](https://github.com/lvandeve/lodepng) | Placed in `thirdparty\lodepng` next to this repository (see below). `lodepng.cpp` is compiled into `mdkgltf` |
| [Microsoft glTF SDK](https://github.com/microsoft/glTF-SDK) | Placed in `glTF-SDK` next to this repository and built for x64 Debug and Release (see below) |
| [Draco](https://github.com/google/draco) (1.5.9 tested) | Placed in `thirdparty\draco` next to this repository and built for x64 Debug and Release (see below) |
| [OpenXR SDK Source](https://github.com/KhronosGroup/OpenXR-SDK-Source) | Needed only for `mdkvr`. Placed in `OpenXR` next to this repository, with the static loader built for x64 Debug and Release (see below) |
| [CMake](https://cmake.org/) | Needed to build the glTF SDK, Draco, and the OpenXR loader |
| [C++/WinRT](https://www.nuget.org/packages/Microsoft.Windows.CppWinRT/) NuGet package (3.1.261203.4) | Needed only for `MDKApp`. Listed in `MDKApp\packages.config` and restored into `packages\` next to `mdkobo.sln` (not stored in the repository). Visual Studio restores it when it builds the solution |

### Directory layout

GLM, LodePNG, the glTF SDK, Draco, and the OpenXR SDK are not included in this repository. Put them next to the repository folder:

```
any-folder\
├─ mdkobo\              <- this repository
│   ├─ mdkobo.sln
│   ├─ mdkobo\          (the desktop viewer)
│   ├─ mdkvr\           (the VR viewer)
│   ├─ MDKApp\          (the viewer with the node tree)
│   ├─ packages\        (NuGet packages for MDKApp, restored by Visual Studio)
│   ├─ mdkvulkan\       (the Vulkan renderer DLL)
│   └─ mdkgltf\         (the glTF loader DLL)
├─ OpenXR\
│   └─ build\
│       ├─ include\openxr\    (openxr.h, openxr_platform.h)
│       └─ src\loader\Debug\openxr_loaderd.lib, Release\openxr_loader.lib
├─ glTF-SDK\
│   ├─ GLTFSDK\Inc\
│   └─ Build\GLTFSDK\Debug\GLTFSDK.lib, Release\GLTFSDK.lib
└─ thirdparty\
    ├─ draco\
    │   ├─ src\
    │   └─ build\Debug\draco.lib, Release\draco.lib (and draco\draco_features.h)
    ├─ glm\
    │   └─ glm\glm.hpp
    └─ lodepng\
        └─ lodepng.cpp, lodepng.h
```

### Building the glTF SDK

Build the SDK into its `Build` folder with the Visual Studio 2022 generator, in both Debug and Release:

```bat
cd any-folder
git clone https://github.com/microsoft/glTF-SDK.git
cd glTF-SDK
cmake -S . -B Build -G "Visual Studio 17 2022" -A x64
cmake --build Build --config Debug --target GLTFSDK
cmake --build Build --config Release --target GLTFSDK
```

### Building Draco

Build the `draco` static library into its `build` folder in both Debug and Release (`mdkgltf` also uses the generated `build\draco\draco_features.h`):

```bat
cd any-folder\thirdparty
git clone --depth 1 --branch 1.5.9 https://github.com/google/draco.git
cd draco
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Debug --target draco
cmake --build build --config Release --target draco
```

### Building the OpenXR loader (mdkvr only)

Build the OpenXR loader as a static library (the default, `DYNAMIC_LOADER=OFF`) into the `OpenXR\build` folder in both Debug and Release:

```bat
cd any-folder
git clone https://github.com/KhronosGroup/OpenXR-SDK-Source.git OpenXR
cd OpenXR
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Debug --target openxr_loader
cmake --build build --config Release --target openxr_loader
```

### Vulkan SDK location

The `mdkvulkan` project uses the Vulkan SDK in the folder given by the `VULKAN_SDK` environment variable (the include files, `vulkan-1.lib`, and `glslc.exe`). The Vulkan SDK installer sets this variable, so usually nothing has to be changed. `mdkobo` itself does not use the Vulkan SDK. In `mdkvulkan\mdkvulkan.vcxproj` it is used as `$(VULKAN_SDK)\Include`, `$(VULKAN_SDK)\Lib`, and `$(VULKAN_SDK)\Bin\glslc.exe`.

If the variable is not set, the build stops with the error "The VULKAN_SDK environment variable is not set". After installing the SDK or changing the variable, restart Visual Studio so that it sees the new value.

## Building

Open `mdkobo.sln` in Visual Studio and build the `Debug` or `Release` configuration for the `x64` platform. The solution builds `mdkgltf`, `mdkvulkan`, and then `mdkobo`, `mdkvr`, and `MDKApp`, because they depend on `mdkvulkan` and `mdkvulkan` depends on `mdkgltf`.

To build from the command line, restore the NuGet package for `MDKApp` once, then build:

```bat
msbuild mdkobo.sln /t:restore /p:RestorePackagesConfig=true
msbuild mdkobo.sln /p:Configuration=Release /p:Platform=x64
```

The output is written to `x64\Debug\` or `x64\Release\`:

| File | Contents |
| --- | --- |
| `mdkobo.exe` | The desktop viewer |
| `mdkvr.exe` | The VR viewer (the OpenXR loader is linked statically) |
| `MDKApp.exe` | The viewer with the node tree |
| `mdkvulkan.dll` | Vulkan renderer (with the shaders as resources). Keep it in the same folder as the executables |
| `mdkgltf.dll` | glTF loader (with the built-in cube as resources). Keep it in the same folder as the executables |

> The x86 (Win32) configurations are not supported.

## Running

```bat
mdkobo.exe [mode] [model.gltf | model.glb ...]
```

| Argument | Meaning |
| --- | --- |
| `mode` | `0`: do not show the built-in cube (it is still loaded; only its display is turned off)<br>Other values: show the built-in cube (default when omitted is `1`) |
| `model.gltf` / `model.glb` | glTF models to show. Several files can be given, and all of them are shown together, each at the position stored in its file (up to 31 files). A file that cannot be loaded is skipped. If none is given, no glTF model is shown |

Examples:

```bat
mdkobo.exe                       :: built-in cube only
mdkobo.exe 1 model.gltf          :: built-in cube and the glTF model
mdkobo.exe 0 model.gltf          :: the glTF model only
mdkobo.exe 0 a.gltf b.glb        :: two glTF models together
```

The glTF files start at the second argument, so pass a mode before them.

When a glTF file is given, the initial view is fitted to the models that are shown: the camera looks at the center of their bounding box, from the default direction, at the distance where the whole box is on the screen. (With a mode other than `0` the built-in cube is included.) The clipping distances and the zoom range follow the size of the models. Without a glTF file, the camera starts at (4, 3, -3) and looks at the origin.

Close the window to exit.

### Mouse and keyboard controls

| Action | Effect |
| --- | --- |
| Drag with the left button | Orbit the camera around the target point (at startup, the center of the models, or the origin without a glTF file) |
| Drag with the middle button | Move the target point across the screen (pan). The point under the cursor follows the cursor |
| Mouse wheel | Move the camera closer to or farther from the target point (the field of view stays at 45°) |
| `V` key | Turn vertical sync on or off (on at startup) |
| `L` key | Turn LOD switching on or off (on at startup). When off, only LOD 0 (the most detailed level) is drawn |
| `F` key | Turn frustum culling on or off (on at startup) |
| `O` key | Turn occlusion culling on or off (on at startup when supported) |

### Title bar

The title bar shows the frame rate and the frame time, averaged every 0.5 seconds, the vertical sync state and the present mode in use, and the culling states and statistics of the previous frame. For example:

```
MDKOBO - 60.0 fps (16.65 ms) - VSync ON (FIFO) - LOD ON, Frustum ON, Occlusion ON: 868/1201 drawn, 0 other LOD, 6 outside, 327 occluded, 649 draws (743 cmds), 0.36M tris
```

| Item | Meaning |
| --- | --- |
| `868/1201 drawn` | Objects drawn / all objects (an object is one primitive of one node; the built-in cube is one object) |
| `0 other LOD` | Objects that were not drawn because another LOD level of their group was selected (or the whole group was below the last screen coverage value) |
| `6 outside` | Objects that were outside the view frustum and were not drawn |
| `327 occluded` | Objects that were hidden behind other objects and were not drawn |
| `649 draws` | Indirect draw commands that drew at least one instance, in the early and late passes together |
| `743 cmds` | Indirect draw commands in one pass (one for each combination of geometry and texture, and one for each transparent object) |
| `0.36M tris` | Triangles drawn |
| `1.91 GB of geometry in main memory` | Shown only when the vertex or index buffer did not fit in VRAM: the size of the buffers placed in main memory (see [GPU memory](#gpu-memory)) |

- With vertical sync on, the swapchain uses `FIFO`, so the frame rate is limited to the display's refresh rate.
- With vertical sync off, the swapchain uses `MAILBOX` if available, otherwise `IMMEDIATE` (which may show tearing), so the frame rate shows how fast the scene can be drawn. The CPU and GPU then run at full load, so turn vertical sync back on when you finish measuring.

### GPU memory

The small buffers that the GPU reads and writes every frame (object data, indirect draw commands, instance lists, visibility) are created first in VRAM. Then the vertex buffer and the index buffer are created, in this order, each in VRAM if it fits:

- With `VK_EXT_memory_budget`, a buffer is placed in VRAM only if the heap's current usage plus the buffer plus 128 MiB (kept for the depth pyramid and other later allocations) stays within the budget reported by the driver. On Windows an allocation above the budget may still succeed, but the driver then moves memory between VRAM and main memory, which is slower and causes stutters.
- Otherwise the buffer is placed in host-visible main memory and written directly (no staging copy). The GPU reads it over PCIe, so drawing is slower than from VRAM, but large models can be shown on GPUs with little VRAM.

For example, a model with 64 million vertices needs a 1.91 GiB vertex buffer (32 bytes per vertex) and does not fit in a 2 GB GPU; it is then drawn with the vertex buffer in main memory and the index buffer in VRAM. Where each buffer was placed is written to the debugger output (`OutputDebugString`), together with the VRAM budget and usage.

### Level of detail (MSFT_lod)

Nodes with the [`MSFT_lod`](https://github.com/KhronosGroup/glTF/tree/main/extensions/2.0/Vendor/MSFT_lod) extension are drawn with the level of detail that fits their size on the screen. The node with the extension is LOD 0 (the most detailed level), and the nodes in its `ids` are LOD 1, 2, and so on. The LOD nodes themselves are not part of the scene hierarchy. Each LOD node is drawn under the same parent as the original node, with its own transform. The specification does not say what happens to the children, so one of these two ways is used:

| Case | What an LOD node replaces | Typical source |
| --- | --- | --- |
| An LOD node has children, or the original node has no mesh | The original node and all its descendants. The LOD node is drawn with its own children. An `MSFT_lod` inside the replaced subtree is not used | Babylon.js samples |
| The original node has a mesh, and none of its LOD nodes has children | Only the mesh of the original node. Its children are drawn as usual, and their own `MSFT_lod` switch separately | [mdklod](https://github.com/uchiume/mdklod) output |

The levels are switched by the `MSFT_screencoverage` values in the node's `extras`, as in the example of the specification. With the values `[0.5, 0.2, 0.01]`, LOD 0 is drawn when the screen coverage is 0.5 or more, LOD 1 from 0.2 to 0.5, LOD 2 from 0.01 to 0.2, and nothing below 0.01. A value of 0 as the last value means that the last level is always drawn. The number of levels is the smaller of the number of LOD nodes plus one and the number of values. A node without `MSFT_screencoverage` is drawn with LOD 0 only, as by a viewer that does not support the extension.

The specification does not define the screen coverage, so it is computed as in Babylon.js (`useLODScreenCoverage`): the projected area of the bounding sphere divided by the screen area, `π (r / d)² · P00 · P11 / 4`, where `r` is the radius, `d` is the distance from the camera to the center, and `P00`, `P11` are the scale factors of the projection. The sphere is the bounding sphere of all objects of LOD 0 in the group, so all levels of a group switch at the same time.

The selection runs in the culling compute shader for every object, before the frustum and occlusion tests, in both the early and the late pass. Objects of a level that is not selected are counted as `other LOD` in the title bar. The `L` key turns the switching off to compare with LOD 0.

Tested with the `MSFT_lod` samples of Babylon.js (`msft-lod.gltf`, `MSFT_lod_test.gltf`, and `MSFT_lod_complex_hierarchy.gltf`): the levels switch when zooming in and out, and LOD nodes with child hierarchies are drawn in place of the original node. Files made by mdklod were tested too, including a mesh node with a mesh child, where both nodes switch their own levels.

### Frustum culling

Objects outside the view frustum are not drawn. As in the `computecullandlod` example of [Sascha Willems' Vulkan examples](https://github.com/SaschaWillems/Vulkan), the culling compute shader tests the bounding sphere of each object against the six planes of the frustum (left, right, bottom, top, near, and far) and does not draw the objects that are completely outside one of them. The frustum (its view matrix, the slopes of its four sides, and the near and far distances) is computed on the CPU from the view and projection matrices every frame and passed to the shader in a uniform buffer, and the planes are built from it in the shader. (In mdkvr the same code computes one frustum that contains the frusta of both eyes.)

The test runs in both the early and the late pass, before the occlusion test, and works whether occlusion culling is on or off. It is conservative (an object is culled only when its whole bounding sphere is outside), so the image is the same as with culling off.

With `jet.glb` (747 objects), the camera starts inside the model, and 437 objects are culled as outside; the triangles drawn go down from 0.39 to 0.19 million (with occlusion culling on).

### Instanced drawing

Objects that use the same geometry (the same vertex data and the same indices) and the same texture are drawn as instances of one indirect draw command. Each instance still has its own model matrix, base color, and bounding sphere, so instances are culled one by one and can have different materials. The geometry is detected in two forms of glTF files:

- Several nodes use the same mesh (the usual form of instancing in glTF).
- Primitives of different meshes use the same accessors (for example, the same box in several meshes with different materials).

How it works:

1. When the scene is built, the objects are grouped by geometry and texture. Each group gets one indirect draw command and a range in an instance list, and the commands are filled with `instanceCount = 0`.
2. At the start of every frame, the commands are copied from that template, so `instanceCount` starts from 0 again.
3. For every object to draw, the culling compute shader adds 1 to `instanceCount` of its command (an atomic add) and writes the object index to the command's instance list. The early and late passes have their own commands and their own half of the instance list.
4. The command's `firstInstance` is the start of its instance list, so the vertex shader reads the object index from the list with `gl_InstanceIndex` and then reads the object data.

Geometry that is stored twice in a file (different accessors that point to the same data, or copies of the same data) is not detected, and is drawn with separate commands.

With `station2.gltf` (1,200 objects that use 742 different meshes), the 1,201 objects including the built-in cube are drawn with 743 indirect draw commands instead of 1,201. The frame time on a GeForce GT 1030 was about the same as with a file of the same scene without instancing (about 1.36 ms with vertical sync off), because the scene is small and the commands were already issued with one `vkCmdDrawIndexedIndirect` call.

### Occlusion culling

Objects that are hidden behind other objects are not drawn. The test runs on the GPU in two passes every frame, so objects do not pop in late when the camera moves:

1. **Early pass:** a compute shader selects the objects that were visible in the previous frame, and they are drawn.
2. **Depth pyramid:** a compute shader builds a depth pyramid (Hi-Z) from the depth buffer of the early pass. Each texel holds the farthest depth of its area (a `MAX` reduction sampler from `VK_EXT_sampler_filter_minmax`).
3. **Late pass:** a compute shader projects the bounding sphere of every object with the current camera and compares it with the depth pyramid. The visible objects that were not drawn in the early pass are drawn, and the visibility is stored for the next frame.

The test is conservative: an object is culled only when its whole bounding sphere is behind the depth pyramid, so the image is the same as with culling off. Objects whose bounding sphere crosses the near plane are always drawn.

With `jet10.gltf` (747 objects, 0.59 million triangles), 353 objects were culled from the initial view, and the triangles drawn went down to 0.42 million. On a GeForce GT 1030, the frame time did not change at this size (about 1.8 ms with culling on or off), because the hidden parts were already cheap to reject by the depth test and the culling has a small fixed cost. The benefit is expected for much larger models, where vertex processing takes most of the frame time.

### Transparency

Objects whose material has the alpha mode `BLEND` are drawn transparent, with the alpha of the base color times the alpha of the base color texture. Objects with a base color alpha of 0 (fully transparent) are not drawn at all.

- The transparent objects are drawn at the end of the late pass, after all opaque objects, from the farthest to the nearest. They are sorted on the CPU every frame by the distance from the camera (in mdkvr, from the midpoint of the eyes) to the center of their bounding sphere.
- They are tested against the depth buffer but not written to it, so they do not hide each other. Each object is drawn twice, first its back faces and then its front faces.
- Each transparent object has its own indirect draw command, so it can be drawn in any order. It is culled like the opaque objects, but never hides other objects.

The order is decided for whole objects, so transparent objects that intersect, or complex shapes that overlap themselves, may be blended in the wrong order.

### Animation

If a glTF file has animations, its first one is played in a loop, from its first keyframe to its last, in both mdkobo and mdkvr. When several files are shown, the animation of each file is played at the same time, and each one loops over its own length. Switching between animations is not available yet.

- `translation`, `rotation`, and `scale` are animated, with `STEP`, `LINEAR` (spherical linear interpolation for rotations), and `CUBICSPLINE` interpolation. Morph target `weights` are not animated. Nodes written with a `matrix`, which glTF does not allow to animate, are animated too: when an animation targets one, its matrix is split into translation, rotation, and scale when the model is loaded (a shear, if any, is lost).
- The pose is updated at a fixed rate of 20 updates per second, while the frames are still drawn at the full frame rate. When at least 0.05 seconds have passed since the last update, the pose at the current time is computed. Otherwise nothing is done, and the frame is drawn with the previous pose.
- Only the objects that can move are updated: the objects of the animated nodes and of their descendants, which are found when the model is loaded. Their model matrices and bounding spheres are computed on the CPU (`CMDKglTF::ApplyAnimation` and `CMDKScene::UpdateAnimation`), and copied into the per-object storage buffer at the start of the next frame. Frames without an update copy nothing.
- LOD nodes move when an ancestor of the original node is animated. When the original node itself is animated, its LOD nodes move only if the animation also targets them (mdklod adds these channels). The bounding sphere used to select the level stays where it was when the model was loaded. The view fitted to the model at startup does not follow the animation either.

#### Skins

Meshes with a skin (`JOINTS_0` and `WEIGHTS_0`, up to four joints per vertex) are moved by their joints, with the same 20 updates per second.

- When the pose changes, the CPU computes the joint matrices (joint world matrix × inverse bind matrix), and the compute shader `skin.comp` moves the skinned vertices at the start of the next frame. It writes them into a part of the vertex buffer reserved for skinned shapes, so drawing and culling are the same as for other objects. Frames without an update do no skinning.
- The skinned vertices are in the model space of the glTF file, as glTF specifies: the transform of the node that holds the mesh is not used.
- Each pair of vertex data and skin is skinned once, even if several primitives or nodes use it.
- The bounding sphere for culling is computed on the CPU from the bounds of the vertices of each joint, moved by that joint, so that it contains the skinned shape in any pose.
- Normals are rotated by the blended joint matrix, without the inverse transpose, so they are slightly off when a joint has a non-uniform scale.

### Using the Vulkan validation layer

The validation layer is not enabled in code. To use it, set these environment variables before starting the program:

```bat
set VK_LOADER_LAYERS_ENABLE=*validation
set VK_KHRONOS_VALIDATION_DEBUG_ACTION=VK_DBG_LAYER_ACTION_LOG_MSG
set VK_KHRONOS_VALIDATION_LOG_FILENAME=%CD%\validation.txt
x64\Debug\mdkobo.exe
```

To also check the synchronization (barriers), add:

```bat
set VK_KHRONOS_VALIDATION_VALIDATE_SYNC=true
```

## Source overview

| File | Contents |
| --- | --- |
| `mdkobo\mdkobo.cpp` | Entry point (takes the mode and the glTF file names from the command line) and message loop |
| `mdkobo\mdkview.cpp` / `.h` | `CMDKView`: window, mouse and keyboard controls (camera), frame rate measurement, and the title bar display. It draws through `CMDKVulkan` and does not use Vulkan itself |
| `mdkobo\mdkobo.rc` / `resource.h` | Resources (icon, version information) |
| `version.h` | Version number shared by `mdkobo.exe`, `mdkvr.exe`, `MDKApp.exe`, and `mdkvulkan.dll` |
| `mdkvulkan\mdkvulkan.cpp` / `.h` | `CMDKVulkan` (DLL, shared with mdkvr): Vulkan device, swapchain (with vertical sync switching), the early and late multiview render passes, and frame recording. The window API (`Init`, `Draw`) draws one view directly into the swapchain images; the VR API (`InitStereo`, `DrawStereo`, used by mdkvr) draws both eyes. The header has no Vulkan types, so that `mdkobo` does not need the Vulkan SDK |
| `mdkvulkan\mdkscene.cpp` / `.h` | `CMDKScene`: loading the built-in cube and the glTF model (both through `CMDKglTF`) into the shared GPU buffers, textures, the graphics and compute pipelines, culling, the depth pyramid (one for each view), and indirect drawing. Each model can be shown or hidden with `SetModelVisible` |
| `mdkvulkan\mdkvulkan.rc` / `resource.h` | Resources of the DLL (shaders, version information) |
| `mdkvulkan\res\scene.vert` / `scene.frag` | GLSL shaders shared by all models (compiled to SPIR-V with `glslc` at build time). The matrices are selected by `gl_ViewIndex` (always 0 in mdkobo) |
| `mdkvulkan\res\cull.comp` | Compute shader for the early and late culling passes (LOD selection, frustum culling, and occlusion culling). It counts the instances of the indirect draw commands and writes the instance lists |
| `mdkvulkan\res\depthreduce.comp` | Compute shader that builds one mip level of the depth pyramid |
| `mdkvulkan\res\skin.comp` | Compute shader that moves the vertices of a skinned shape with its joint matrices when the pose changes |
| `mdkgltf\mdkgltf.cpp` / `.h` | `CMDKglTF` (DLL): loads glTF from a file or from the DLL's resources with the glTF SDK and returns materials, meshes, shared vertex data and indices, nodes (with `MSFT_lod`), textures, decoded images (PNG and DDS), skins, and animations as plain structures, so that `mdkobo` does not need to link the glTF SDK. `ApplyAnimation` sets the nodes to the pose of an animation at a given time. The single instance keeps every model it has loaded, and `SelectModel` chooses the one that the getters and `ApplyAnimation` use |
| `mdkgltf\mdkgltf.rc` | Resources of the DLL (the built-in cube). The resource type is `GLTF` and the name is the file name, so that the `uri`s in `Cube.gltf` find the other files |
| `mdkgltf\res\Cube.gltf` / `Cube.bin` | Built-in cube model |
| `mdkgltf\res\Cube.png` / `Cube.dds` | Built-in cube texture (`Cube.gltf` uses `Cube.png`) |

## mdkvr (VR viewer)

`mdkvr.exe` is a VR viewer built with OpenXR. It shows the same scene as mdkobo (the built-in cube and an optional glTF model) on an HMD, rendered by the same `mdkvulkan.dll` and loaded by the same `mdkgltf.dll`. The OpenXR flow follows the official sample [hello_xr](https://github.com/KhronosGroup/OpenXR-SDK-Source/tree/main/src/tests/hello_xr), but uses only the Win32 API, without the sample's platform and graphics plugin layers.

- Stereo rendering with Vulkan multiview: both eyes are drawn by each draw call into 2-layer images, then submitted to the OpenXR runtime as a projection layer
- Vulkan instance and device created through `XR_KHR_vulkan_enable2`, on the GPU the runtime selects
- View updated from the per-eye poses returned by `xrLocateViews` every frame
- Companion window on the desktop showing the left and right eye images side by side
- The same GPU-driven rendering as mdkobo, for both eyes:
  - Occlusion culling with a depth pyramid for each eye. An object is culled only when it is hidden from both eyes
  - Frustum culling with one frustum that contains the frusta of both eyes (including asymmetric fields of view), because both eyes use one culling result
  - `MSFT_lod` levels selected from the midpoint of the eyes, so that both eyes draw the same level
- The same animation playback as mdkobo (see [Animation](#animation))
- An emulation mode that runs without an HMD or OpenXR runtime

Not available yet: anti-aliasing (MSAA; the depth pyramids are built from a single-sample depth buffer), and controller rendering and input.

### Requirements

The same GPU features as mdkobo (see [Requirements](#requirements)), and an OpenXR runtime that supports `XR_KHR_vulkan_enable2` (for example SteamVR), set as the active runtime, with a compatible HMD. The runtime and HMD are not needed in emulation mode.

### Running

```bat
mdkvr.exe [mode] [model.gltf | model.glb ...]
```

| Argument | Meaning |
| --- | --- |
| `mode` | Omitted or `0`: render to the HMD through OpenXR. Any other value (e.g. `1`): emulation mode, without a VR device |
| `model.gltf` / `model.glb` | glTF models to show together with the built-in cube. Several files can be given, as in mdkobo. If none is given or none can be loaded, only the cube is shown |

The glTF files start at the second argument, so pass a mode before them, for example `mdkvr.exe 1 model.gltf`.

The scene is neither moved nor scaled: the built-in cube (a 2 m cube centered at the origin) and the glTF model are drawn at the position and size stored in the file, in meters, as in mdkobo. With an HMD the origin is the center of the tracking space on the floor, so the cube surrounds you and a model may overlap it.

The `O`, `F`, and `L` keys turn occlusion culling, frustum culling, and LOD switching on or off, as in mdkobo, while the companion window or the emulation window has the focus. The title bar shows the same statistics as mdkobo, without the VSync state, because with an HMD the OpenXR runtime (`xrWaitFrame`) sets the frame rate.

**With an HMD (mode 0):** start your OpenXR runtime, make sure the HMD is detected, and run `mdkvr.exe`. The app uses the `STAGE` reference space (floor at y = 0); if the runtime does not provide it, it falls back to `LOCAL`, shifted down by 1.6 m. If no runtime or HMD is available, the app shows an "OpenXR Error" message and exits.

**Without an HMD (emulation mode):** run `mdkvr.exe 1`. The OpenXR calls are replaced by `*_Emu()` functions in `mdkvview.cpp`, and `mdkvulkan.dll` creates the Vulkan instance and device by itself. The Vulkan rendering is the same as with an HMD:

- Each eye is rendered at 512 x 512
- The head is at (4, 3, -3) and looks at the origin, the same as the initial view of mdkobo without a glTF file; the eyes are 65 mm apart, with a 90-degree field of view
- The left and right images are shown side by side in the window, synchronized to the monitor refresh rate

These values are constants at the top of the emulation section in `mdkvview.cpp`.

### Source files

| File | Contents |
| --- | --- |
| `mdkvr\mdkvr.cpp` | Entry point (takes the mode and the glTF file names from the command line) and message loop |
| `mdkvr\mdkvview.cpp` / `.h` | Window, OpenXR instance, session, swapchains and frame loop, eye poses and projection matrices, and emulation mode. It implements `IMDKVulkanCreator` so that `mdkvulkan.dll` creates the Vulkan instance and device through the OpenXR runtime |
| `mdkvr\mdkvr.rc` / `resource.h` | Resources (icon, version information) |

## MDKApp (node tree viewer)

`MDKApp.exe` shows the same scene as mdkobo, with the node tree of the loaded models on the left side of the window. The tree is a XAML `TreeView` hosted in the Win32 window with [UWP XAML Islands](https://learn.microsoft.com/windows/apps/desktop/modernize/xaml-islands/host-standard-control-with-xaml-islands-cpp) (`Windows.UI.Xaml`, the XAML that comes with Windows), written with C++/WinRT. The 3D view is a child window that `mdkvulkan.dll` draws into, as in mdkobo.

- The tree has one item for each model (`model 0` is the built-in cube, then the files in the order given), with its root nodes under it. Each node shows its index, its name, and its mesh, if any
- The child items of a node are created when the node is expanded, so that a model with many nodes opens quickly
- Clicking an item shows it on the line above the tree
- Each item has a check box that shows or hides it while running. The check box of a model shows or hides the whole model. The check box of a node starts with the node's `KHR_node_visibility` value (checked when the file does not have it). As in `KHR_node_visibility`, clearing the check box of a node also hides its descendants, but their own check boxes do not change: when the node is checked again, each descendant goes back to its own state. A node with `MSFT_lod` hides its LOD nodes with it (the LOD nodes are not in the tree, because they are not part of the scene hierarchy)
- The renderer hides the objects of hidden nodes in the culling compute shader (`cull.comp`), with one bit per object, so that hiding nodes does not rebuild the scene. The API is `CMDKVulkan::SetNodeVisible` and `SetModelVisible`
- The 3D view has the same mouse controls and initial view as mdkobo, and plays the first animation of each model in the same way
- The tree is read from `CMDKglTF`, which `mdkvulkan.dll` loads the models into. Because `CMDKglTF` is a single instance in the process, MDKApp sees the same models as the renderer

Not available yet: selecting a node in the 3D view (or highlighting the objects of a selected node), the keyboard controls and the title bar statistics of mdkobo, and changing the width of the tree.

### Requirements

The same GPU features as mdkobo (see [Requirements](#requirements)), and Windows 10 version 1903 or later, which XAML Islands needs. No runtime has to be installed, other than the Visual C++ runtime that mdkobo also needs.

### Running

```bat
MDKApp.exe [mode] [model.gltf | model.glb ...]
```

The arguments are the same as for mdkobo (see [Running](#running)).

| Input | Action |
| --- | --- |
| Left drag in the 3D view | Rotate the camera around the target point |
| Middle drag in the 3D view | Move the target point |
| Mouse wheel | In the 3D view: move toward or away from the target point. In the tree: scroll |
| Click in the tree / arrow keys | Select and expand nodes |
| Check box in the tree | Show or hide the model or the node (and its descendants) |

The mouse wheel goes to the side that was clicked last.

### Source files

| File | Contents |
| --- | --- |
| `MDKApp\MDKApp.cpp` | Entry point, the main window and its menu, the XAML Island with the node tree, the 3D child window, and the message loop. The loop gives keyboard messages to the XAML Island first (`IDesktopWindowXamlSourceNative2::PreTranslateMessage`), and draws a frame when there are no messages |
| `MDKApp\MDKCamera.cpp` / `.h` | `CMDKCamera`: the mouse controls of the 3D view (the same calculations as `CMDKView` in mdkobo) |
| `MDKApp\MDKApp.rc` / `Resource.h` | Resources (icons, menu, About dialog, version information) |
| `MDKApp\app.manifest` | Declares the tested Windows version (`maxversiontested`), which XAML Islands needs |
| `MDKApp\packages.config` | The C++/WinRT NuGet package |

## Known limitations

- Materials use only the base color factor and the base color texture (with `TEXCOORD_0`). Metallic, roughness, normal, occlusion, and emissive maps are ignored. The alpha mode `MASK` is drawn as opaque.
- All textures use the same sampler (linear, repeat); the glTF `samplers` are not used. JPEG images and the `MSFT_texture_dds` extension are not supported (a DDS file can be referenced directly from `uri`).
- glTF primitives without normals are drawn with ambient light only.
- glTF points and lines are not drawn. Morph targets and cameras are not supported. Skins use only `JOINTS_0` and `WEIGHTS_0` (`JOINTS_1` and `WEIGHTS_1` are ignored).
- In mdkobo and mdkvr, models can be shown or hidden only at startup (with the mode argument), and nodes only with `KHR_node_visibility` in the file. There is no key or menu to switch them while running (MDKApp has check boxes in its tree). `KHR_animation_pointer`, which can animate `visible`, is not supported.
- The camera fit at startup (and the model bounds) includes nodes hidden with `KHR_node_visibility`.
- Texture mipmaps are not generated (DDS textures use the mipmaps in the file).
- The light is fixed in the code: one directional light (from the upper front in the initial view) and ambient light. The shader also supports point and spot lights with the parameters of `KHR_lights_punctual` (`CMDKVulkan::SetLights`), but lights in glTF files are not read yet.
- `MSFT_lod` on materials is not supported. When an LOD level replaces a whole subtree, an `MSFT_lod` on a node inside it (nested LODs) is ignored, and that node is drawn with its LOD 0.
- LOD levels switch at the exact screen coverage values, without hysteresis, so an object near a threshold may switch back and forth while the camera moves.
- Every combination of geometry and texture has its own indirect draw command, and commands whose instances are all culled are issued with `instanceCount = 0`. The commands are not compacted (for example with `vkCmdDrawIndexedIndirectCount`).

## License

This project is licensed under the [MIT License](LICENSE). Some parts are based on code from [opengl-tutorial.org](https://www.opengl-tutorial.org/) and [niagara](https://github.com/zeux/niagara); see [LICENSE](LICENSE) for details. The dependencies (Vulkan SDK, GLM, LodePNG, Microsoft glTF SDK, Draco, OpenXR SDK) are not included in this repository; obtain and use them under their own licenses.
