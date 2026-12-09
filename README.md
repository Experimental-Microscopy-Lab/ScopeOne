<p align="center">
  <img src="resources/Scopeone_Logo.svg" width="400" alt="ScopeOne Logo">
</p>

<p align="center">
  <a href="https://github.com/Experimental-Microscopy-Lab/ScopeOne/actions/workflows/ci.yml"><img src="https://img.shields.io/github/actions/workflow/status/Experimental-Microscopy-Lab/ScopeOne/ci.yml?branch=main&style=flat-square&label=CI" alt="CI"></a>
  <a href="https://github.com/Experimental-Microscopy-Lab/ScopeOne/releases/latest"><img src="https://img.shields.io/github/v/release/Experimental-Microscopy-Lab/ScopeOne?style=flat-square" alt="Release"></a>
  <a href="https://pypi.org/project/scopeone/"><img src="https://img.shields.io/pypi/v/scopeone?style=flat-square&amp;logo=pypi&amp;label=scopeone" alt="scopeone on PyPI"></a>
  <!-- <a href="https://pypi.org/project/napari-scopeone/"><img src="https://img.shields.io/pypi/v/napari-scopeone?style=flat-square&amp;logo=pypi&amp;label=napari-scopeone" alt="napari-scopeone on PyPI"></a> -->
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-BSD--3--Clause-blue.svg?style=flat-square" alt="BSD 3-Clause License"></a>
  <!-- <a href="https://doi.org/10.48550/arXiv.2606.19384"><img src="https://img.shields.io/badge/arXiv-2606.19384-b31b1b.svg?style=flat-square" alt="Preprint DOI"></a> -->
</p>

<p align="center">
  <a href="#-key-features">Key Features</a> ·
  <a href="#-quick-start">Quick Start</a> ·
  <a href="#-python">Python</a> ·
  <a href="#-automation-and-ai-agents">Automation &amp; MCP</a> ·
  <a href="#-for-developers">Build from Source</a> ·
  <a href="#-tested-devices--systems">Tested Hardware</a>
</p>

**ScopeOne** is a high-performance open-source microscopy control platform built with C++ and Qt. It is designed as an extensible platform for advanced microscopy applications, including multi-camera live imaging, GPU-accelerated online processing, ONNX deep learning inference, and automated multi-dimensional experiments, while retaining full compatibility with the [Micro-Manager](https://micro-manager.org/) device ecosystem.

<p align="center">
  <img src="resources/MainWindow.png" width="720" alt="ScopeOne Main Window"><br>
  <sub>Graphical User Interface of ScopeOne</sub>
</p>

Built in close collaboration with optics and biology teams, ScopeOne aims to reduce duplicated effort and offer a practical, accessible, and extensible platform for the broader microscopy community. Issues and pull requests are warmly welcome!

---

## ✨ Key Features

- **Native desktop app:** Ready-to-run C++/Qt application with a fast built-in OpenGL 2D/3D viewer and persistent layouts, ready to start imaging out of the box.
- **Micro-Manager compatible & unified configuration:** Load existing `.cfg` files and device adapters directly, manage hardware and presets in one place, and run multi-camera or custom SDK drivers in isolated processes.
- **Spec-compliant OME recording:** Stream multi-dimensional acquisitions (time, Z, XY, channels) to OME-TIFF, OME-Zarr (OME-NGFF), TIFF, or high-speed binary via `ScopeWriter`, ready to open in Fiji and Python analysis tools.
- **GPU-accelerated online processing & ONNX inference:** Run real-time CUDA/CPU filtering, FFT, ONNX deep learning models, and custom [Python processing modules](ScopeOneCore/python/scopeone/README.md#python-processing-modules) directly on live streams or recorded stacks.
- **Out-of-process Python & composable architecture:** Pair ScopeOne's native C++ engine with NumPy, SciPy, PyTorch, and Jupyter via [`scopeone`](ScopeOneCore/python/scopeone/README.md) in your own Python environment, keeping in-pipeline compute isolated from hardware control<!-- , or acquire straight into 3D/tracking workflows with [`napari-scopeone`](ScopeOneCore/python/napari-scopeone/README.md) -->.
- **Headless & AI Agent ready:** Run Core and the Local API without a window (`ScopeOne --headless`), automate with Core triggers and acquisition hooks, or connect MCP-compatible AI agents via `ScopeOneMcpServer`.

### Deep Learning Inference

Import pre-trained models in the widely supported ONNX format and apply them directly to live camera streams or recorded images on either CPU or GPU.

<p align="center">
  <img src="resources/ONNX.png" width="720" alt="ONNX Real-Time Denoising Demo"><br>
  <sub>Real-time denoising demo using <a href="https://huggingface.co/qualcomm/DnCNN">DnCNN</a> at approximately 150 FPS for 256 × 256 images, tested on an NVIDIA RTX 4070 Ti</sub>
</p>

### GPU-Accelerated Online Image Processing

Traditional image processing remains essential alongside deep learning. ScopeOne's GPU-accelerated pipeline runs on live camera streams or recorded images, including filtering, background subtraction, FFT, and more, and can be extended with custom Python processing modules.

---

## 🚀 Quick Start

Download the latest Windows installer or portable package from the [Releases](https://github.com/Experimental-Microscopy-Lab/ScopeOne/releases) page.

### System Requirements

- Windows 10/11 (64-bit) for prebuilt releases *(Linux and macOS can be built from source; see [For Developers](#-for-developers))*
- Micro-Manager device adapters for your hardware
- **GPU package:** an NVIDIA GPU; ONNX inference on CUDA also requires **cuDNN 9** and **CUDA 12 cuBLAS** on `PATH` (not bundled in the package)

### Try Without Hardware

Open [`config/MMConfig_demo.cfg`](config/MMConfig_demo.cfg) or [`config/ScopeOne_microscope_demo.cfg`](config/ScopeOne_microscope_demo.cfg) in ScopeOne to explore live preview, processing, Z-stacks, and recording using simulated cameras and stages.

### Hardware & Multi-Camera Setup

- **Micro-Manager adapters:** ScopeOne loads `.cfg` files directly and bundles basic adapters for its demo configs. For real hardware, install [Micro-Manager 2.0](https://download.micro-manager.org/nightly/2.0/Windows/). ScopeOne auto-detects `C:\Program Files\Micro-Manager-2.0`; for custom paths, set **Tools → Settings… → Micro-Manager Directory** to the folder containing `mmgr_dal_*.dll`. Bundled adapters take precedence over external ones. Confirming hardware works in Micro-Manager first is recommended.
- **Dual-camera setup:** Start from the example dual-camera `.cfg` in [`config/`](config/) and update the camera labels in the `Devices` section to match your camera models.

---

## 🐍 Python

ScopeOne handles real-time multi-camera acquisition, hardware isolation, GPU/ONNX processing, and OME recording in C++, and pairs with Python's rich scientific ecosystem (NumPy, SciPy, PyTorch, Jupyter) out of process in your own Python environment. In-pipeline `@module` scripts (`scopeone.processing`) handle pure image computation and live measurements isolated from hardware, while the external `scopeone` client handles hardware control, MDA experiments, and hooks over the Local API.

The official Python package is available on PyPI (requires **Python 3.11+** and the matching ScopeOne release running on the same machine):

- **[`scopeone`](ScopeOneCore/python/scopeone/README.md):** Control cameras, stages, presets, multi-dimensional experiments, triggers, acquisition hooks, and write live `@module` Python processing steps:
  ```bash
  python -m pip install scopeone
  ```
<!--
- **[`napari-scopeone`](ScopeOneCore/python/napari-scopeone/README.md):** Live view, snaps, and OME-TIFF time/Z-stack recording directly into physically scaled napari layers:
  ```bash
  python -m pip install "napari[all]" napari-scopeone
  napari -w napari-scopeone
  ```
-->

---

## 🤖 Automation and AI Agents

ScopeOne exposes a language-neutral **Local API** (control socket/pipe + shared-memory frame transfer) shared by the desktop UI, Python client, <!-- `napari-scopeone`, --> and `ScopeOneMcpServer`:

- **Discovery & state:** `capabilities` reports operation groups and safety classifications (hardware/filesystem mutations, destructive, long-running); `state_snapshot` returns structured inventory, preview/processing/experiment state, and active `ScopeOneLimit` ranges under `hardware.limits`.
- **Events, triggers & hooks:** `subscribe` / `wait_event` eliminate polling; `set_triggers` lets Core react to live processing measurements within the same frame (start recording with optional pre-trigger buffer, apply preset, or stop preview); `set_hooks` lets a client intercept every experiment event (`before_event` / `after_event`) to adjust XY/Z/exposure, skip, or stop.
- **Safety & provenance:** Core enforces `ScopeOneLimit` ranges across GUI, Local API, and MCP (see [Declaring devices in the configuration](drivers/README.md#declaring-devices-in-the-configuration)). `action_log` records all hardware/file mutations (and embeds relevant entries as `actionLog` in recording metadata); `log` returns structured app, driver, and Python module console logs. Recordings default to `ome-tiff` and also support `ome-zarr`, `tiff`, and `binary`.

See the [Python client guide](ScopeOneCore/python/scopeone/README.md) for runnable examples and the [Local API protocol](ScopeOneCore/README.md#local-api-protocol) for the wire format.

### Headless Mode

Run Core and the Local API without a GUI window, ideal for remote Linux/macOS servers or automated Python/MCP workflows:

```bash
ScopeOne --headless --config config/MMConfig_demo.cfg
```

On Linux and macOS, `Ctrl+C`, `SIGTERM`, or `SIGHUP` gracefully stops any active recording/experiment, unloads the configuration, and exits. On Windows, it runs until the process is terminated.

### MCP Adapter (`ScopeOneMcpServer`)

`ScopeOneMcpServer` is a standalone C++ MCP server bundled with ScopeOne (MCP protocol `2025-06-18`, `stdio` transport) that forwards validated tool calls to the running app. All MCP actions update the same application state visible in the desktop UI.

#### Claude Code plugin

Install ScopeOne first, then run inside Claude Code:

```text
/plugin marketplace add Experimental-Microscopy-Lab/ScopeOne-Skill
/plugin install scopeone@scopeone
/reload-plugins
```

When prompted, select `ScopeOneMcpServer.exe` from the same directory as `ScopeOne.exe`, and start ScopeOne before asking Claude to inspect or control it.

#### Other MCP hosts

1. Start ScopeOne (load a configuration manually or ask the agent to load it after confirmation).
2. Configure your MCP host with server name `scopeone`, transport `stdio`, command `<absolute path to ScopeOneMcpServer.exe>`, and no arguments.
3. Ask the agent to inspect state (`state_snapshot`) before requesting actions, and review hardware/destructive calls before approving `confirm=true`.

*Note:* Config loading/unloading reports explicit lifecycle states (`loading`, `unloading`, `partially_loaded` when non-camera devices warn; failed cameras are cleaned up and reported as errors). Hardware mutations are rejected while loading or unloading is in progress.

---

## 🛠️ For Developers

**TL;DR.** On a fresh machine, run the commands below to install build tools, clone ScopeOne, build everything, and launch it (the first build takes longest; see [Build times](#build-times)):

**Windows (PowerShell):**
```powershell
winget install Microsoft.VisualStudio.2022.BuildTools --override "--add Microsoft.VisualStudio.Workload.VCTools --includeRecommended --passive --wait"
git clone --recurse-submodules https://github.com/Experimental-Microscopy-Lab/ScopeOne.git
cd ScopeOne
powershell -ExecutionPolicy Bypass -File .\scripts\build.ps1 --run
```

**Linux (Debian / Ubuntu):**
```bash
sudo apt install \
  build-essential cmake autoconf automake libtool autoconf-archive \
  pkg-config ninja-build curl zip unzip libboost-all-dev
sudo apt install --no-upgrade \
  libegl-dev libopengl-dev libx11-xcb-dev libxrender-dev \
  libxcb-cursor-dev libxcb-icccm4-dev libxcb-util-dev libxcb-keysyms1-dev \
  libxcb-randr0-dev libxcb-sync-dev libxcb-xinput-dev libxcb-glx0-dev \
  libxkbcommon-x11-dev
git clone --recurse-submodules https://github.com/Experimental-Microscopy-Lab/ScopeOne.git
cd ScopeOne
./scripts/build.sh --run
```

**macOS *(experimental)*:**
```bash
xcode-select --install
brew install cmake autoconf automake libtool autoconf-archive pkg-config ninja boost
git clone --recurse-submodules https://github.com/Experimental-Microscopy-Lab/ScopeOne.git
cd ScopeOne
./scripts/build.sh --run
```

> A coding agent (such as Claude Code or Codex) can also set up and build ScopeOne by following this README. Read [CONTRIBUTING.md](CONTRIBUTING.md) before making code changes.

### Qt

ScopeOne requires **Qt 6.8+** (including the **Qt Serial Port** module, linked by the serial driver):

- **Use an existing Qt** (skips building Qt in vcpkg):
  ```bash
  # Windows (MSVC 2022 64-bit; MinGW is not supported)
  powershell -ExecutionPolicy Bypass -File .\scripts\build.ps1 --qt C:\Qt\6.11.2\msvc2022_64
  # Linux / macOS
  ./scripts/build.sh --qt ~/Qt/6.11.2/gcc_64   # macOS: ~/Qt/6.11.2/macos
  ```
  On Windows, the path is saved to `SCOPEONE_QT_DIR` (`--qt vcpkg` reverts to vcpkg's Qt). On Linux/macOS, export `SCOPEONE_QT_DIR` to persist it.
- **Install Qt yourself** via the [Qt Online Installer](https://www.qt.io/download-qt-installer-oss), then pass its directory as above.
- **Let vcpkg build Qt** automatically by omitting `--qt`.

<details>
<summary><strong>Windows, step by step &amp; build script options</strong></summary>

1. **Install C++ build tools:**
   ```powershell
   winget install Microsoft.VisualStudio.2022.BuildTools --override "--add Microsoft.VisualStudio.Workload.VCTools --includeRecommended --passive --wait"
   ```
   Installs MSVC, the Windows SDK, and CMake (10–20 min; requires admin rights). An existing Visual Studio 2022 with *"Desktop development with C++"* also works.
2. **Clone ScopeOne:**
   ```powershell
   git clone --recurse-submodules https://github.com/Experimental-Microscopy-Lab/ScopeOne.git
   cd ScopeOne
   ```
3. **Build and run:**
   ```powershell
   powershell -ExecutionPolicy Bypass -File .\scripts\build.ps1 --run
   ```
   *(Run `Set-ExecutionPolicy -Scope CurrentUser RemoteSigned` once to launch directly as `.\scripts\build.ps1 --run`.)* The script detects Visual Studio, offers to install vcpkg into `%USERPROFILE%\vcpkg` (`VCPKG_ROOT`), and builds MMCore (with DemoCamera & Utilities), ScopeOneCore, drivers, and GUI.
4. **Try without hardware:** Run `build\Release\ScopeOne.exe` and open `config\MMConfig_demo.cfg`.

| Option | Effect |
| --- | --- |
| `--run` | Start ScopeOne after building |
| `--target core`, `gui`, or `drivers` | Build a single component |
| `--configure` | Re-run CMake configure (e.g., new source files or newly installed CUDA) |
| `--clean` | Discard build directories and Core install and rebuild from scratch |
| `--package` | Build installer and zip (`-gpu` suffix when built with CUDA) |
| `--qt <dir>` | Use an installed Qt (see [Qt](#qt)) |
| `--yes` | Accept vcpkg download without prompting |

</details>

<details>
<summary><strong>Linux and macOS, step by step</strong></summary>

*macOS support is experimental.*

1. **Install build tools** using the `apt` (Debian/Ubuntu, `--no-upgrade` preserves installed Mesa drivers) or `brew` (macOS) commands in the TL;DR above.
2. **Clone ScopeOne:**
   ```bash
   git clone --recurse-submodules https://github.com/Experimental-Microscopy-Lab/ScopeOne.git
   cd ScopeOne
   ```
3. **Build and run:**
   ```bash
   ./scripts/build.sh --run
   ```
   Checks build tools, offers to download vcpkg into `$HOME/vcpkg` (`--yes` accepts default), and builds MMCore, ScopeOneCore, drivers, and GUI.
4. **Try without hardware:** Run `build/ScopeOne` and open `config/MMConfig_demo.cfg`.
5. **Options:** `--clean` rebuilds from scratch, `--run` launches after building, `JOBS` limits parallel jobs, and `BUILD_TYPE` sets the CMake build type (default `Release`).

</details>

<details>
<summary id="build-times"><strong>Build times reference</strong></summary>

The first build compiles Qt, OpenCV, and dependencies via vcpkg (~160 CPU minutes; ~11 min on a 48-core Linux machine, mostly Qt; using a preinstalled Qt skips most of this). vcpkg caches compiled packages per machine, so incremental builds take seconds.

| First build (no cache, 48-core Linux) | Time |
| --- | --- |
| `qtbase` | 5.2 min |
| `opencv4` | 2.2 min |
| `qtsvg` / `harfbuzz` | 59 s / 46 s |
| 33 other packages | < 25 s each |
| **All 37 packages** | **11 min 23 s** |

| Fresh clone (warm vcpkg cache) | Time |
| --- | --- |
| Clone Micro-Manager | 71 s |
| Configure Core (restore 37 packages + ONNX Runtime) | 2.6 min |
| Build Core / Drivers / GUI | 28 s / 11 s / 27 s |

| Incremental rebuild | Time |
| --- | --- |
| No changes | < 1 s |
| One Core file / One GUI file | 5 s / 8 s |

</details>

### Drivers and Processing Modules

ScopeOne has two out-of-process public extension points: **drivers** (loaded from `drivers/` by `ScopeOne_DriverHost`, one process per device) and **Python processing modules** (added in the pipeline panel). CUDA modules are built into Core when `nvcc` is detected (`-DSCOPEONE_ENABLE_CUDA=OFF` builds CPU-only Core), and ONNX inference is always built (GPU or CPU ONNX Runtime accordingly). Micro-Manager remains the built-in adapter provider via `.cfg` files. Python 3.11+ is only required for the Python packages and Python processing modules.

---

## 🔬 Tested Devices & Systems

**Verified Micro-Manager hardware:**
- Yokogawa CSU X1
- Hamamatsu C13440
- Andor 897D

*(Other Micro-Manager compatible devices work through the same device adapters.)*

**Verified system configurations** *(including older/modest lab hardware where ScopeOne still maintains smooth real-time preview and processing)*:
- Windows 10 21H2, Dual Intel Xeon E5-2637 v3, 64 GB RAM, NVIDIA Quadro K620
- Windows 11 25H2, Intel Core Ultra 5 125U, 64 GB RAM
- Fedora Linux 44 (Workstation), Intel Core i7-7700, 32 GB RAM
- macOS 26.5.2, Apple M1 Pro, 16 GB RAM

---

## 📚 Documentation

| Document | Contents |
| --- | --- |
| [ScopeOneCore/README.md](ScopeOneCore/README.md) | C++ architecture, namespaces, CUDA/processing modules, and Local API wire protocol |
| [drivers/README.md](drivers/README.md) | Writing isolated C++ / Serial hardware drivers and `ScopeOneLimit` configuration |
| [ScopeOneCore/python/scopeone/README.md](ScopeOneCore/python/scopeone/README.md) | Python client API, `@module` processing scripts, triggers, hooks, and examples |
| [CONTRIBUTING.md](CONTRIBUTING.md) | Contribution workflow and coding guidelines |
<!-- | [ScopeOneCore/python/napari-scopeone/README.md](ScopeOneCore/python/napari-scopeone/README.md) | Live acquisition, snaps, and time/Z-stack recording inside napari | -->
