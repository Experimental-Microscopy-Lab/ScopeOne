# napari-scopeone

<p align="left">
  <img src="https://img.shields.io/badge/python-3.11+-blue?style=flat-square" alt="Python 3.11+">
  <img src="https://img.shields.io/badge/napari-0.6+-purple?style=flat-square" alt="napari 0.6+">
  <img src="https://img.shields.io/badge/license-BSD--3--Clause-green?style=flat-square" alt="BSD-3-Clause License">
</p>

**Acquire microscopy data with [ScopeOne](https://github.com/Experimental-Microscopy-Lab/ScopeOne) directly inside [napari](https://napari.org/).**

`napari-scopeone` connects napari to a running ScopeOne, its desktop window or `ScopeOne --headless`. Live images, snaps and recordings become napari layers with µm, seconds, channel names and colours, whether they were started in napari, in ScopeOne or from a script.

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

1. Start ScopeOne and load a configuration, here the simulated microscope:

   ```bash
   ScopeOne --config config/ScopeOne_MM_demo.cfg
   ```

2. Start napari with the ScopeOne dock, or open it in napari under **Plugins → ScopeOne**:

   ```bash
   napari -w napari-scopeone
   ```

The order does not matter, and the dock connects again when ScopeOne restarts. Experiments with Z, channels and positions are set up in ScopeOne; when one ends it opens in napari, with frames read from disk as they are shown. An OME-TIFF or OME-Zarr recorded earlier opens by dropping it on napari.

---

## From a script or notebook

```python
from napari_scopeone import show
from scopeone import ScopeOne, open_recording

scope = ScopeOne()
viewer = show(scope.record(100, "Camera").to_xarray())
show(open_recording("data/mda_run/mda_run.ome.tiff"), viewer)
```

In napari's console, `scope` is the connection of the dock. The arrays are [`xarray`](https://docs.xarray.dev) ones and do not need napari, see the [`scopeone` guide](https://github.com/Experimental-Microscopy-Lab/ScopeOne/blob/main/ScopeOneCore/python/scopeone/README.md).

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
