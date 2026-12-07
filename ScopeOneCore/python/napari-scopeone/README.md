# napari-scopeone

<p align="left">
  <img src="https://img.shields.io/badge/python-3.11+-blue?style=flat-square" alt="Python 3.11+">
  <img src="https://img.shields.io/badge/napari-0.6+-purple?style=flat-square" alt="napari 0.6+">
  <img src="https://img.shields.io/badge/license-BSD--3--Clause-green?style=flat-square" alt="BSD-3-Clause License">
</p>

**Acquire microscopy data with [ScopeOne](https://github.com/Experimental-Microscopy-Lab/ScopeOne) directly inside [napari](https://napari.org/).**

`napari-scopeone` connects to a running ScopeOne instance (with its desktop UI or in `--headless` mode) and streams live camera views, snaps, and multi-dimensional recordings straight into properly scaled napari layers—ready for 3D rendering, segmentation, and tracking plugins.

---

## Features

- **Live view** — Stream a camera feed into a napari image layer with automatic physical pixel scaling (`µm`).
- **Snap** — Capture the current frame into its own standalone napari layer for inspection or analysis.
- **Hardware controls** — Switch cameras, adjust exposure (`ms`), and apply Micro-Manager / ScopeOne configuration presets directly from the dock.
- **Time & Z-stack recording** — Acquire time series and relative Z-stacks as OME-TIFFs that automatically open as a single axis-labeled (`t`, `z`, `y`, `x`), physically scaled napari layer.
- **Built-in console integration** — The active [`scopeone.ScopeOne`](https://github.com/Experimental-Microscopy-Lab/ScopeOne/blob/main/ScopeOneCore/python/scopeone/README.md) client is automatically available as `scope` in napari's Python console.
- **Headless or desktop backend** — Works with either the full ScopeOne desktop app or `ScopeOne --headless`.

---

## Installation

Requires **Python 3.11+**, **napari 0.6+**, and the [ScopeOne desktop app](https://github.com/Experimental-Microscopy-Lab/ScopeOne/releases) running on the same computer. Use the **same release version** of ScopeOne and the plugin.

```bash
python -m pip install "napari[all]" napari-scopeone
```

### From source (editable)

From the ScopeOne repository root:

```bash
python -m pip install -e ScopeOneCore/python/scopeone -e ScopeOneCore/python/napari-scopeone
```

---

## Quick Start

1. **Start ScopeOne** (desktop app or headless) and load a demo or real microscope configuration:

   ```bash
   ScopeOne --headless --config config/ScopeOne_MM_demo.cfg
   ```

2. **Launch napari** with the ScopeOne dock widget open:

   ```bash
   napari -w napari-scopeone
   ```

   *(You can also open it anytime from an existing napari window via **Plugins → ScopeOne**.)*

3. Click **Live** to stream, **Snap** to capture a single layer, or configure a time series / Z-stack under **Record** and click **Record**.

---

## Dock Controls

| Section | Controls | What it does |
| --- | --- | --- |
| **Camera** | `Camera`, `Exposure (ms)`, **Live**, **Snap** | Select camera, set exposure, toggle live streaming (`ScopeOne <camera>` layer), or grab a standalone `Snap N` layer. |
| **Presets** | One dropdown per config group | View and switch Micro-Manager / ScopeOne configuration presets; refreshes automatically when configs are loaded or unloaded. |
| **Record (Z relative to the focus)** | `Time points`, `Interval (ms)`, `Z from / Z to / Z step (µm)`, `Folder`, `Name`, **Record** | Runs an OME-TIFF experiment relative to the current Z focus and automatically opens the completed stack in napari with `T/Z/Y/X` scale and units. |

---

## Scripting in the napari Console

When the ScopeOne dock is open, `scope` is pre-bound in napari's embedded Python console to the dock's `scopeone.ScopeOne` connection:

```python
# Inspect or move hardware directly from the napari console
scope.read_z_position()
scope.move_z_relative(5.0)
scope.set_roi(scope.camera_ids()[0], 100, 100, 256, 256)
```

See the [`scopeone` Python API guide](https://github.com/Experimental-Microscopy-Lab/ScopeOne/blob/main/ScopeOneCore/python/scopeone/README.md) for the full client reference.

---

## Examples

Runnable scripts in [`examples/`](https://github.com/Experimental-Microscopy-Lab/ScopeOne/tree/main/ScopeOneCore/python/napari-scopeone/examples) demonstrate end-to-end acquisition and analysis workflows:

| Example | ScopeOne Config | Extra Deps | Description |
| --- | --- | --- | --- |
| [`examples/beads_3d.py`](https://github.com/Experimental-Microscopy-Lab/ScopeOne/blob/main/ScopeOneCore/python/napari-scopeone/examples/beads_3d.py) | `config/ScopeOne_microscope_demo.cfg` | — | Acquires a 3D Z-stack of beads and displays it in napari's 3D MIP view. |
| [`examples/brownian_tracking.py`](https://github.com/Experimental-Microscopy-Lab/ScopeOne/blob/main/ScopeOneCore/python/napari-scopeone/examples/brownian_tracking.py) | `config/ScopeOne_MM_demo.cfg` | `trackpy` | Records diffusing particles and overlays `trackpy` trajectories on the time series. |

Run an example with ScopeOne running:

```bash
python ScopeOneCore/python/napari-scopeone/examples/beads_3d.py
```

Pass an output image path as an argument to save a screenshot of the window instead of keeping napari open:

```bash
python ScopeOneCore/python/napari-scopeone/examples/beads_3d.py beads_3d.png
```

---

## License

BSD-3-Clause — see [`LICENSE`](https://github.com/Experimental-Microscopy-Lab/ScopeOne/blob/main/LICENSE) for details.
