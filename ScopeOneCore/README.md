# ScopeOneCore

`ScopeOneCore` is the reusable C++ runtime library behind the ScopeOne desktop app, headless mode (`ScopeOne --headless`), Python client, napari plugin, and MCP server.

The desktop application consumes `ScopeOneCore` through its installed CMake package (`scopeone::ScopeOneCore`).

---

## Architecture Overview

```mermaid
flowchart TB
    subgraph Clients
        GUI["Desktop GUI (Qt)"]
        PY["scopeone (Python)"]
        NAPARI["napari-scopeone"]
        MCP["ScopeOneMcpServer"]
    end

    subgraph Core["ScopeOneCore"]
        API["LocalApiServer\n(Socket / Named Pipe + Shared Memory)"]
        FACADE["ScopeOneCore Facade\nImageWorkspace · ImageSceneModel · ExperimentDocument"]
        PIPE["ProcessingPipeline\nCPU · CUDA · ONNX · Python Workers"]
        HW["HardwareRuntime"]
        WRITER["ScopeWriter\nOME-TIFF · OME-Zarr · TIFF · Binary"]
    end

    subgraph Providers["Hardware Providers"]
        SOP["ScopeOneProvider\n(DriverHost, 1 process / device)"]
        MMP["MicroManagerProvider\n(MMCore + isolated multi-cam DriverHost)"]
    end

    GUI --> FACADE
    PY --> API
    NAPARI --> PY
    MCP --> API
    API --> FACADE
    FACADE --> PIPE
    FACADE --> HW
    FACADE --> WRITER
    HW --> SOP
    HW --> MMP
```

---

## Source Layout

```text
ScopeOneCore/
├── include/scopeone/        # Core facade and public models consumed by the app
├── sdk/                     # Driver SDK headers (sdk/include/scopeone/) and scopeone::DriverSDK
├── internal/                # Private headers used only while building ScopeOneCore
├── src/                     # C++ implementations (processing in src/processing, CUDA in src/cuda, ONNX in src/inference)
├── python/scopeone/         # External Python client and processing module SDK
├── python/napari-scopeone/  # napari acquisition dock built on scopeone
├── cmake/                   # CMake package configuration templates
├── external/                # Third-party dependencies and device adapter sources
├── build/                   # Generated build tree (do not edit)
└── install/                 # Generated local install consumed by the app (do not edit)
```

### Placement Rules

| Location | What belongs here | Visibility |
| --- | --- | --- |
| `sdk/include/scopeone/` | Minimal driver contract (`Driver`, `Device`, `Hub`, `Camera`, `SignalSource`, `Daq`, `ImageFrame`). Headers keep the `scopeone/` prefix and include only Qt and other SDK headers. | Public via `scopeone::DriverSDK` (linked with `--no-undefined` on Linux; drivers cannot see other Core headers or link Core) |
| `include/scopeone/` | Public Core facade (`ScopeOneCore.h`), runtime models (`ExperimentDocument.h`, `ImageSceneModel.h`, `ImageWorkspace.h`, `LocalApiServer.h`), and processing module descriptors (`ProcessingTypes.h`). | Public via `scopeone::ScopeOneCore` |
| `internal/` | Core-only managers, algorithms, processing modules, and DriverHost contracts. | Private to `ScopeOneCore` (not installed; external code must not include) |
| `src/` | Implementations for both public classes (`ScopeOneCore`, `ImageSceneModel`, `ExperimentDocument`) and internal managers. | Compiled into `ScopeOneCore` |
| Top-level `src/` | Desktop widgets and Qt UI coordination. | Outside `ScopeOneCore` |

---

## Namespace Conventions

| Namespace | Purpose | Examples |
| --- | --- | --- |
| `scopeone::core` | Stable Core-facing types, public facades, and `DriverSDK.h` types | `ScopeOneCore`, `ExperimentDocument`, `ImageSceneModel`, `Driver`, `Camera`, `ImageFrame` |
| `scopeone::core::internal` | Core-only managers, processing modules, and built-in devices | `HardwareRuntime`, `MicroManagerProvider`, `ScopeOneProvider`, `RecordingManager`, `IscatModule`, `SignalSourceManager` |
| `scopeone::core::internal::driverhost` | Shared DriverHost message framing | Versioned request, response, and event envelopes |
| `scopeone::core::internal::cuda` / `inference` | CUDA and ONNX processing modules (`src/cuda`, `src/inference`) | `CudaInvertModule`, `CudaFrequencyFilterModule` |
| `scopeone::ui` | Desktop application widgets and UI coordination (outside Core) | `MainWindow`, `PreviewWidget`, `DhmTool`, `ToolRegistry` |

- Code in `src/` implementing a public type stays in `scopeone::core`; code implementing an `internal/` header stays in `scopeone::core::internal`.
- The Python package `scopeone` is an external client package, not an embedded mirror of the C++ namespace.
- `scopeone::ScopeOneCore` is a CMake alias target, while `scopeone::core::ScopeOneCore` is the C++ type:

```cmake
find_package(ScopeOneCore CONFIG REQUIRED)
target_link_libraries(MyApp PRIVATE scopeone::ScopeOneCore)
```

```cpp
#include <scopeone/ScopeOneCore.h>
#include <scopeone/ExperimentDocument.h>

scopeone::core::ScopeOneCore core;
```

---

## Build

For full-stack development (MMCore, Core, drivers, and GUI), use the repository scripts (`./scripts/build.ps1` on Windows or `./scripts/build.sh` on Linux/macOS). To build `ScopeOneCore` standalone from the `ScopeOneCore` directory:

```bash
cmake -S . -B build
cmake --build build --config Release --parallel
cmake --install build --config Release
```

### Key Outputs

- **Build tree (`build/`):** `ScopeOneCore` shared/import library (`.dll`/`.lib` on Windows, `.so` on Linux, `.dylib` on macOS), `ScopeOne_DriverHost` executable, and `ScopeOneCoreConfig.cmake`.
- **Local install (`install/`):** Installed library and `ScopeOne_DriverHost` under `install/bin` (or `install/lib`), CMake package config under `install/lib/cmake/ScopeOneCore/ScopeOneCoreConfig.cmake`.
- Drivers are built by the top-level `drivers` project and installed under `drivers/`.

---

## Core and SDK API

The installed headers in `include/scopeone/` and `sdk/include/scopeone/` are the source of truth for the public API. External callers should enter through these headers and `scopeone::core::ScopeOneCore` rather than internal managers:

- **`ScopeOneCore.h`** — Main facade for hardware, acquisition, processing, recording, and frame graph.
- **`ProcessingPipeline.h`, `ExperimentDocument.h`, `ImageSceneModel.h`** — Core-owned runtime models and services.
- **`LocalApiServer.h` & `ImageWorkspace.h`** — Local API server and Core-owned open image documents (allowing images to be opened, processed, and saved without a GUI window).
- **`DriverSDK.h`** — Umbrella header for the public driver contract (`Camera.h`, `DaqDevice.h`, `Device.h`, `Driver.h`, `HardwareCapabilities.h`, `HardwareTypes.h`, `ImageFrame.h`, `SignalSource.h`), exported via `scopeone::DriverSDK`.
- **`ProcessingTypes.h`** — `ProcessingModule` base class and module/parameter descriptors.
- **`DriverManifest.h`, `SharedFrame.h`, `DhmReconstruction.h`** — Driver discovery/manifest helpers and application-level utilities (not part of the driver contract).
- **`scopeone_core_export.h`** — DLL import/export macros (normally included indirectly).

### Configuration & Pre-Init Discovery

- `HardwareConfiguration` reads and edits `.cfg` files while preserving untouched lines and their order.
- The Hardware Configuration dialog edits ScopeOne devices, roles, and light sources and writes them on **Apply**. Changing devices reloads the configuration; otherwise `ScopeOneCore::reloadRoles` updates roles and light sources without restarting devices.
- The preset editor saves group/preset changes immediately and updates both providers. Micro-Manager devices remain editable in Micro-Manager.
- Drivers can expose pre-initialization properties via `Driver::preInitProperties`. `describeDriver` (`DriverManifest.h`) runs DriverHost's `--describe` mode to query device names and default/allowed values without starting the device.

### Hardware Providers & DriverHost

- **`ScopeOneProvider`** loads `ScopeOneDevice` entries from the `.cfg` file. Each device runs in its own isolated `DriverHost` process with its `ScopeOneProperty` lines as pre-init properties. A device the driver gives an id registers as `<label>.<id>` (for example `Example Microscope.zstage`), and a device with the empty id as `<label>`.
- **`MicroManagerProvider`** runs Micro-Manager device adapters. Single-camera configurations run in-process; multi-camera configurations isolate each camera in its own `DriverHost` process so two cameras of the same model never share one vendor library.
- **Unique labels:** Device labels must be unique across the entire `.cfg` file (as in Micro-Manager). A `ScopeOneDevice` that reuses a Micro-Manager device label is skipped and reported.
- **`HardwareRuntime` routing:** All internal Core subsystems reach hardware exclusively through `HardwareRuntime`, which routes per-device calls to the owning provider and handles cross-provider queries (all cameras, default stages/shutter, and frame delivery to live view, live processing, and recording).
- **Zero-copy handoff:** Providers publish `ImageFrame` objects through `Camera::FrameSink`. The sink copies a frame before returning, allowing drivers to wrap camera SDK buffers directly via `QByteArray::fromRawData`. Frame delivery and pausing policies belong to Core and stay outside the driver SDK.

---

## Driver and Processing Boundaries

- **Drivers (`../drivers`):** Includes NI-DAQmx, Serial, Example Camera, and PMT drivers. Every ScopeOne device runs in an isolated `DriverHost` process so vendor libraries (such as NI-DAQmx) are never loaded into ScopeOne. Serial JSON profiles under `drivers/Serial/profiles` act as standalone drivers (identified by their `properties` object, with no shared library). External drivers link `scopeone::DriverSDK` and declare `id`, `name`, `version`, `scopeOneApi`, and `kind` in their manifest (incompatible manifests are rejected before loading). Micro-Manager adapters remain under Micro-Manager and are not wrapped as ScopeOne drivers.
- **Python processing modules:** Loaded from user scripts registered via `addPythonScript` (persisted in settings). Core runs each pipeline step in its own Python worker process.
- **CUDA & ONNX modules:** Built into Core. CUDA is enabled when `nvcc` is found and `SCOPEONE_ENABLE_CUDA` is on. ONNX inference is always built using the official ONNX Runtime NuGet package downloaded into `external/` (GPU package when CUDA is enabled, CPU otherwise; override with `ONNXRUNTIME_ROOT`). All built-in processing methods and DHM reconstruction live in Core.
- **Desktop tool windows:** Scale, Stage Mosaic, DHM Reconstruction, Scanning & DAQ Control, and Signal Monitor live in the desktop app, consuming `ScopeOneCore` and `ToolContext` (`src/tools/ToolContext.h`).

---

## Processing Modules

Processing modules come from providers, the processing counterpart of the hardware providers. A provider says whose algorithm a module is and is named after it: a library (`opencv`, `onnx` for ONNX Runtime), ScopeOne's own algorithms (`scopeone`, such as iSCAT, background calibration and the CUDA kernels of ScopeOne), or the user's scripts (`python`). A library added later, such as a GPU deconvolution library, is one more provider named after the library. Each provider translates its library's terms into module descriptors in one place, so the GUI, the Local API, Python and MCP see only ScopeOne's terms. A module id is the provider id, a dot and the operation, such as `opencv.median_blur`, and the versions of one operation from different providers are offered side by side, each with its provider in the list. A provider that cannot run on the computer reports why and offers no modules.

Where a module runs is its parameter `device`, not its provider. A module can have one implementation on the CPU and one on the GPU under the same id; Core then offers one module whose Device lists the devices of this computer, and the same module added twice, once on each device, compares them.

Every C++ processing method is a `ProcessingModule` that self-registers with its provider at the end of its `.cpp` file:

```cpp
SCOPEONE_REGISTER_PROCESSING_MODULE(
    GaussianBlurModule,
    "opencv",
    QStringLiteral("opencv.gaussian_blur"),
    QStringLiteral("Gaussian Blur"),
    1,
    {integerParameter("kernel_size", "Kernel size", 3, 1, 99, 2),
     realParameter("sigma", "Sigma", 0.0, 0.0, 100.0, 0.1, 2)})
```

- Parameters are declared with `integerParameter`, `realParameter`, `booleanParameter`, and `choiceParameter` (`internal/processing/ProcessingParameters.h`).
- A provider built into Core is added once with `addBuiltInProcessingProvider` (see `processing/ProcessingModuleRegistry.cpp`). A GPU implementation of a module registers with `SCOPEONE_REGISTER_PROCESSING_MODULE_ON(Module, provider, GPU, available, ...)` under the id of the module (see `processing/modules/MedianBlurModule.cpp`, `cuda/CudaGaussianBlurModule.cpp`). A module whose descriptor depends on the computer, such as the ONNX Runtime execution providers, calls `addBuiltInProcessingModule` with a function that makes it when the registry is built (see `inference/OnnxInferenceModule.cpp`).
- CMake globs Core sources by folder, so adding a new module requires only adding its source file. The processing list is sorted alphabetically by name.

---

## CUDA Modules

CUDA modules provide GPU-accelerated counterparts to CPU processing steps. They are compiled into Core when CUDA is enabled and register as the GPU implementation of a `scopeone` module, with the id and parameter keys of its CPU implementation when it has one, so one module runs on either device.

`CudaModule` handles host↔device transfers: it uploads frames into a 2D float `GpuImage`, invokes `processDevice`, and converts the result back to 8-bit or 16-bit output.

### Implementation Rules

- **Clean NVCC boundary:** Launch kernels through plain C++ functions in a module-local `*Kernels.h` header (no Qt or CUDA types) so `.cpp` files compile without `nvcc` and no shared headers change. Shared launch helpers (such as `synchronizeKernel`) live in `CudaKernelLaunch.h`.
- **Memory layout:** Frames are pitched 2D float images by default. Pass `GpuMemoryLayout::Contiguous` to the `CudaModule` constructor when a library requires contiguous memory (e.g., cuFFT).
- **Resizing & signed outputs:** Override `outputSize` for binning/cropping/scaling modules. Override `outputMapping` (`value * scale + offset`, clamped to bit depth) for signed results such as Difference of Gaussians or background subtraction (setting offset to half the max value so zero maps to mid-range).
- **Libraries:** `CUDA::cufft` is linked by default (see `CudaFrequencyFilterModule` for plan/scratch-buffer caching across frame size changes). Modules using NPP link the needed library (e.g., `CUDA::nppif`) alongside `CUDA::cufft` and add its DLL to `_cuda_runtime_dlls` for Windows packaging.
- **Error handling:** Return `false` from `processDevice` on a CUDA failure; Core reports `"CUDA processing failed"` for that frame.

<details>
<summary><strong>Complete 4-file CUDA module example (<code>CudaInvertModule</code>)</strong></summary>

```cpp
// internal/cuda/CudaInvertModule.h
#pragma once

#include "internal/cuda/CudaModule.h"

namespace scopeone::core::internal::cuda
{
    class CudaInvertModule : public CudaModule
    {
    public:
        QString id() const override { return QStringLiteral("scopeone.invert"); }
        QString name() const override { return QStringLiteral("Invert"); }
        QVariantMap parameters() const override { return {}; }
        void setParameters(const QVariantMap&) override {}
        std::unique_ptr<ProcessingModule> createRuntime() const override
        {
            return std::make_unique<CudaInvertModule>();
        }

    protected:
        bool processDevice(const GpuImage& input, GpuImage& output, int bitDepth) override;
    };
}
```

```cpp
// src/cuda/CudaInvertModule.cpp
#include "internal/cuda/CudaInvertModule.h"

#include "internal/cuda/CudaDevice.h"
#include "internal/cuda/CudaInvertKernels.h"
#include "internal/processing/ProcessingModuleRegistry.h"

namespace scopeone::core::internal::cuda
{
    bool CudaInvertModule::processDevice(const GpuImage& input, GpuImage& output, int bitDepth)
    {
        return detail::launchInvert(input.data(), input.pitchBytes(), output.data(), output.pitchBytes(),
                                    input.width(), input.height(), bitDepth >= 16 ? 65535.0f : 255.0f);
    }
}

SCOPEONE_REGISTER_PROCESSING_MODULE_ON(scopeone::core::internal::cuda::CudaInvertModule, "scopeone", GPU,
                                       scopeone::core::internal::cuda::isCudaDeviceAvailable,
                                       QStringLiteral("scopeone.invert"), QStringLiteral("Invert"), 1, {})
```

```cpp
// internal/cuda/CudaInvertKernels.h
#pragma once

#include <cstddef>

namespace scopeone::core::internal::cuda::detail
{
    bool launchInvert(const void* input, std::size_t inputPitch, void* output, std::size_t outputPitch,
                      int width, int height, float maxValue);
}
```

```cpp
// src/cuda/CudaInvertKernels.cu
#include "internal/cuda/CudaInvertKernels.h"
#include "internal/cuda/CudaKernelLaunch.h"

#include <cuda_runtime.h>

namespace
{
    __global__ void invertKernel(const float* input, std::size_t inputPitch, float* output,
                                 std::size_t outputPitch, int width, int height, float maxValue)
    {
        const int x = blockIdx.x * blockDim.x + threadIdx.x;
        const int y = blockIdx.y * blockDim.y + threadIdx.y;
        if (x >= width || y >= height)
        {
            return;
        }
        const auto* in = reinterpret_cast<const float*>(reinterpret_cast<const char*>(input) + y * inputPitch);
        auto* out = reinterpret_cast<float*>(reinterpret_cast<char*>(output) + y * outputPitch);
        out[x] = maxValue - in[x];
    }
}

namespace scopeone::core::internal::cuda::detail
{
    bool launchInvert(const void* input, std::size_t inputPitch, void* output, std::size_t outputPitch,
                      int width, int height, float maxValue)
    {
        const dim3 block(16, 16);
        const dim3 grid((width + block.x - 1) / block.x, (height + block.y - 1) / block.y);
        invertKernel<<<grid, block>>>(static_cast<const float*>(input), inputPitch,
                                      static_cast<float*>(output), outputPitch, width, height, maxValue);
        return synchronizeKernel();
    }
}
```

</details>

---

## Processing Data Flow

### Frame Graph & Live vs. Offline Processing

- `ImageFrame` is the unified frame model across preview, processing, recording, gallery, and the Local API.
- Raw live frames, processed live frames, static tool/gallery frames, external API frames, and session frame sources all flow through the Core frame graph. UI preview widgets keep only a render cache; callers should use `ScopeOneCore` frame facade methods rather than reading camera managers or preview caches directly.
- Processing recipes persist stable module IDs (not registry indices). Use `processFrameThrough(...)` to stop after a given module and `processFrameFrom(...)` to resume from a later stage after modifying a frame externally.
- **Real-time processing** consumes all camera streams or a single camera chosen via `setRealTimeProcessingSource(...)`.
- **Offline processing** uses isolated runtimes that never mutate live module buffers:
  - `requestImageProcessing(...)` processes a single image.
  - `requestRecordingSessionStackProcessing(...)` processes a full session stack with progress/cancellation into a new in-memory Gallery session.
  - `ScopeOneCore::requestRecordingSessionFrame(...)` asynchronously reads back saved OME-TIFF, OME-Zarr, TIFF, and binary recordings.
  - The Local API can list, open, activate, process, save, and close independent image windows backed by retained sessions.

### Experiment Documents & ScopeWriter

- `ExperimentPlan` is the single recording and MDA input contract.
- `ExperimentDocument` (schema version 2) extends the plan with actual event results, software/device provenance, output files, stable image layers, pixel-to-sensor transforms, markups, and sample-plane `pixelSizeUm` calibration.
- Documents are validated strictly and round-tripped via `experimentDocumentToJson(...)`, `saveExperimentDocument(...)`, and `loadExperimentDocument(...)`.
- All OME-TIFF (default), OME-Zarr, plain TIFF, and binary writing is delegated to `ScopeWriter`; ScopeOne owns acquisition orchestration, experiment documents, output naming, and reading.

---

## Local API Protocol

The Local API is owned by Core (`LocalApiServer`). The desktop window, Python client, `napari-scopeone`, and `ScopeOneMcpServer` all communicate with Core through it, and `ScopeOne --headless` runs Core and the Local API without a window.

- **Control endpoint:** `\\.\pipe\ScopeOne.Api.local` on Windows; `<tempdir>/ScopeOne.Api.local` on Linux/macOS.
- **Framing:** 4-byte unsigned little-endian payload length followed by up to 64 MiB of UTF-8 JSON.
- **Discovery & responses:** Send `{"type": "capabilities", "requestId": 1}` to list supported operations. Responses echo `requestId` when provided, returning `ok: true` on success or `ok: false` with an `error` string on failure.
- **Events:** Send `subscribe` to receive asynchronous event envelopes (`event`, `time`, `data`) on the same connection; events may arrive between a request and its response.
- **Shared-memory frames:** Frame requests return metadata over the control channel and write pixels into the shared memory of the connection, which `frame_mapping_info` names ([`SharedFrame.h`](include/scopeone/SharedFrame.h)).

See [`LocalApiServer.cpp`](src/LocalApiServer.cpp) for the server handlers and [`client.py`](python/scopeone/src/scopeone/client.py) for a reference client implementation.

---

## Related Documentation

- [Main ScopeOne README](../README.md) — Overview, installation, build instructions, and MCP setup
- [Driver SDK & Writing Drivers](../drivers/README.md) — Building isolated hardware drivers
- [Python Client (`scopeone`)](python/scopeone/README.md) — Python API, `@module` processing scripts, triggers, and hooks
- [napari Plugin (`napari-scopeone`)](python/napari-scopeone/README.md) — Live acquisition and recording inside napari
