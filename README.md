# mdkobo

A small Windows viewer that renders 3D models with Win32 and Vulkan.

It shows a textured cube (OBJ format) that is embedded in the executable as a resource. If you pass a glTF file on the command line, it also shows that model in the same scene. A mode argument hides the built-in cube so that only the glTF model is shown.

## Features

- Plain Win32 API and Vulkan 1.0 (no framework)
- Built-in cube model
  - The model (OBJ), texture (TGA), and shaders are embedded in the executable as resources
  - Loads OBJ models, merges duplicate vertices, and draws them with an index buffer (triangle and quad faces; quads are split into two triangles)
  - Loads TGA textures (32-bit, uncompressed or RLE-compressed)
- glTF 2.0 models (`.gltf` and `.glb`), loaded by the `mdkgltf` DLL with the [Microsoft glTF SDK](https://github.com/microsoft/glTF-SDK)
  - Reads meshes (positions, normals, `TEXCOORD_0`, indices), materials, and the node hierarchy
  - Triangle strips and fans are converted to triangle lists
  - Vertex data shared by several primitives is read once and uploaded to the GPU once
  - Each node is drawn with its world matrix, and each primitive with its material's base color
- Both models use the same shaders and pipeline. The model matrix and base color are passed as push constants
- Models are drawn at the positions and sizes stored in the model data (they may overlap)
- GLSL shaders are compiled to SPIR-V at build time
- Mouse controls to orbit the camera around a target point, move (pan) the target point, and zoom in and out
- Frame rate display in the title bar, and a key to turn vertical sync on or off
- Handles window resizing and minimizing (the swapchain is recreated, and the aspect ratio follows the window)

## Requirements

- Windows 10 / 11 (x64)
- A GPU and driver that support Vulkan

## Build prerequisites

| Prerequisite | Notes |
| --- | --- |
| Visual Studio 2022 | "Desktop development with C++" workload (toolset v143) |
| [Vulkan SDK](https://vulkan.lunarg.com/) 1.4.357.0 | Expected at the default install path `C:\VulkanSDK\1.4.357.0` |
| [GLM](https://github.com/g-truc/glm) | Placed in `thirdparty\glm` next to this repository (see below) |
| [Microsoft glTF SDK](https://github.com/microsoft/glTF-SDK) | Placed in `glTF-SDK` next to this repository and built for x64 Debug and Release (see below) |
| [CMake](https://cmake.org/) | Needed to build the glTF SDK |

### Directory layout

GLM and the glTF SDK are not included in this repository. Put them next to the repository folder:

```
any-folder\
├─ mdkobo\              <- this repository
│   ├─ mdkobo.sln
│   ├─ mdkobo\
│   └─ mdkgltf\
├─ glTF-SDK\
│   ├─ GLTFSDK\Inc\
│   └─ Build\GLTFSDK\Debug\GLTFSDK.lib, Release\GLTFSDK.lib
└─ thirdparty\
    └─ glm\
        └─ glm\glm.hpp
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

### Changing the Vulkan SDK location

If you installed a different version of the Vulkan SDK, or installed it somewhere else, change `VulkanSDKDir` in `mdkobo\mdkobo.vcxproj`:

```xml
<PropertyGroup Label="UserMacros">
  <VulkanSDKDir>C:\VulkanSDK\1.4.357.0</VulkanSDKDir>
</PropertyGroup>
```

## Building

Open `mdkobo.sln` in Visual Studio and build the `Debug` or `Release` configuration for the `x64` platform. The solution builds `mdkgltf` first, because `mdkobo` depends on it.

To build from the command line:

```bat
msbuild mdkobo.sln /p:Configuration=Release /p:Platform=x64
```

The output is written to `x64\Debug\` or `x64\Release\`:

| File | Contents |
| --- | --- |
| `mdkobo.exe` | The viewer |
| `mdkgltf.dll` | glTF loader. Keep it in the same folder as `mdkobo.exe` |

> The x86 (Win32) configurations are not supported.

## Running

```bat
mdkobo.exe [mode] [model.gltf | model.glb]
```

| Argument | Meaning |
| --- | --- |
| `mode` | `0`: do not show the built-in cube (it is still loaded; only its display is turned off)<br>Other values: show the built-in cube (default when omitted is `1`) |
| `model.gltf` / `model.glb` | glTF model to show. If it is omitted or cannot be loaded, no glTF model is shown |

Examples:

```bat
mdkobo.exe                       :: built-in cube only
mdkobo.exe 1 model.gltf          :: built-in cube and the glTF model
mdkobo.exe 0 model.gltf          :: the glTF model only
```

The glTF file is the second argument, so pass a mode before it.

Close the window to exit.

### Mouse and keyboard controls

| Action | Effect |
| --- | --- |
| Drag with the left button | Orbit the camera around the target point (the origin at startup) |
| Drag with the middle button | Move the target point across the screen (pan). The point under the cursor follows the cursor |
| Mouse wheel | Move the camera closer to or farther from the target point (the field of view stays at 45°) |
| `V` key | Turn vertical sync on or off (on at startup) |

### Frame rate

The title bar shows the frame rate and the frame time, averaged every 0.5 seconds, together with the vertical sync state and the present mode in use. For example:

```
MDKOBO - 60.0 fps (16.68 ms) - VSync ON (FIFO)
```

- With vertical sync on, the swapchain uses `FIFO`, so the frame rate is limited to the display's refresh rate.
- With vertical sync off, the swapchain uses `MAILBOX` if available, otherwise `IMMEDIATE` (which may show tearing), so the frame rate shows how fast the scene can be drawn. The CPU and GPU then run at full load, so turn vertical sync back on when you finish measuring.

### Using the Vulkan validation layer

The validation layer is not enabled in code. To use it, set these environment variables before starting the program:

```bat
set VK_LOADER_LAYERS_ENABLE=*validation
set VK_KHRONOS_VALIDATION_DEBUG_ACTION=VK_DBG_LAYER_ACTION_LOG_MSG
set VK_KHRONOS_VALIDATION_LOG_FILENAME=%CD%\validation.txt
x64\Debug\mdkobo.exe
```

## Source overview

| File | Contents |
| --- | --- |
| `mdkobo\mdkobo.cpp` | Entry point (takes the mode and the glTF file name from the command line) and message loop |
| `mdkobo\mdkview.cpp` / `.h` | `CMDKView`: window, mouse and keyboard controls, Vulkan device, swapchain (with vertical sync switching), frame rendering, and frame rate display |
| `mdkobo\mdkscene.cpp` / `.h` | `CMDKScene`: loading the cube and the glTF model into GPU buffers, textures, pipeline, and drawing. Each model can be shown or hidden with `SetModelVisible` |
| `mdkobo\mdkobo.rc` / `resource.h` | Resources (icon, version information, model, texture, shaders) |
| `mdkobo\res\scene.vert` / `scene.frag` | GLSL shaders shared by all models (compiled to SPIR-V with `glslc` at build time) |
| `mdkobo\res\cube.txt` | Cube model (OBJ format, with a `.txt` extension) |
| `mdkobo\res\Cube.tga` | Cube texture |
| `mdkgltf\mdkgltf.cpp` / `.h` | `CMDKglTF` (DLL): loads glTF with the glTF SDK and returns materials, meshes, shared vertex data, and nodes as plain structures, so that `mdkobo` does not need to link the glTF SDK |

## Known limitations

- glTF textures are not used yet. Materials use only the base color factor (metallic, roughness, emissive, and alpha are ignored).
- glTF primitives without normals are drawn with ambient light only.
- glTF points and lines are not drawn. Animations, skins, morph targets, and cameras are not supported.
- Models can be shown or hidden only at startup (with the mode argument). There is no key or menu to switch them while running.
- Texture mipmaps are not generated.
- The built-in OBJ loader uses 16-bit indices, so OBJ models with more than 65,536 unique vertices are not displayed correctly.
- The initial camera position and the light are fixed in the code.

## License

This project is licensed under the [MIT License](LICENSE). Some parts are based on code from [opengl-tutorial.org](https://www.opengl-tutorial.org/); see [LICENSE](LICENSE) for details. The Microsoft glTF SDK is used under the MIT License and is not included in this repository.
