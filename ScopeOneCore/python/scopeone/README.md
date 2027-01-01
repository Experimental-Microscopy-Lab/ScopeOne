# scopeone

<p align="left">
  <img src="https://img.shields.io/badge/python-3.11+-blue?style=flat-square" alt="Python 3.11+">
  <img src="https://img.shields.io/badge/platform-Windows%20%7C%20Linux%20%7C%20macOS-lightgrey?style=flat-square" alt="Platforms">
  <img src="https://img.shields.io/badge/license-BSD--3--Clause-green?style=flat-square" alt="BSD-3-Clause License">
</p>

**Python client and processing SDK for [ScopeOne](https://github.com/Experimental-Microscopy-Lab/ScopeOne).** Control microscopes from scripts or notebooks, transfer frames as NumPy arrays over shared memory, automate multi-dimensional acquisitions, and write live Python image-processing modules.

> **Looking for a napari GUI?** See [`napari-scopeone`](https://github.com/Experimental-Microscopy-Lab/ScopeOne/blob/main/ScopeOneCore/python/napari-scopeone/README.md), a napari dock plugin built on this package.

---

## Highlights

- **Out-of-process, compute/control split:** Runs in your own `venv`, `conda`, or `uv` environment without an embedded Python runtime in ScopeOne. In-pipeline `@module` functions (`scopeone.processing`) stay isolated to image computation and measurements, while `scopeone.ScopeOne` handles hardware control, MDA, and hooks over the Local API.
- **Fast NumPy frame transfer:** Pull live frames, recorded stacks, or viewer layers into `np.ndarray` over local shared memory, and push processed arrays back to ScopeOne.
- **Full hardware control:** Manage cameras, exposure, ROI, XY/Z stages, configuration presets, and light sources with hardware safety limits enforced by ScopeOne Core.
- **Multi-dimensional acquisition (MDA):** Run burst, time-lapse, Z-stack, multi-position, and multi-channel experiments with OME-TIFF / OME-Zarr streaming, autofocus, and hardware sequencing.
- **Reactive automation:** Subscribe to Core events, configure Core triggers (with pre-trigger ring buffers), or step into every acquisition event with `before_event` / `after_event` hooks.
- **GUI or headless:** Connects to a running ScopeOne desktop app or a headless instance (`ScopeOne --headless --config ...`).

---

## Installation

Requires **Python 3.11+** and the [ScopeOne desktop app](https://github.com/Experimental-Microscopy-Lab/ScopeOne/releases) running on the same computer. Use the **same release version** of ScopeOne and the Python package.

```bash
python -m pip install scopeone
```

### From source (editable)

```bash
cd ScopeOneCore/python/scopeone
python -m pip install -r requirements.txt
python -m pip install -e .
```

### Verify the connection

Start ScopeOne (GUI or `ScopeOne --headless`), then run:

```bash
python -c "from scopeone import ScopeOne; print(ScopeOne().version())"
```

---

## Quick Start

```python
from scopeone import ScopeOne

with ScopeOne() as scope:
    # Load a Micro-Manager / ScopeOne configuration
    scope.load_config(r"config/MMConfig_demo.cfg")

    camera = scope.camera_ids()[0]
    scope.set_exposure(20.0, camera)

    # Grab a live frame as a NumPy array
    scope.start_preview(camera)
    frame = scope.latest_raw_frame(camera)
    print(frame.image.shape, frame.image.dtype, frame.bits_per_sample)
    scope.stop_preview(camera)

    # Record 10 frames and save as OME-TIFF
    with scope.record(frames=10, camera=camera) as session:
        paths = session.save("./data", base_name="demo_burst", format="ome-tiff")
        print("Saved:", paths)
```

---

## Core Workflows

### 1. Hardware, Stages, and Presets

```python
with ScopeOne() as scope:
    # Camera exposure, ROI, and pixel size
    scope.set_exposure(15.0, "Camera")
    scope.set_roi("Camera", x=0, y=0, width=512, height=512)
    scope.clear_roi("Camera")

    # Generic device properties (from_cache=False queries hardware directly)
    val = scope.get_property("Camera", "Exposure", from_cache=False)
    scope.set_property("Camera", "Binning", "2")

    # XY and Z stages
    pos = scope.read_xy_position()
    scope.move_xy_relative(100.0, 0.0)
    scope.move_z_to(12.5)

    # Configuration groups and presets
    scope.set_config("Channel", "FITC")
```

### 2. Multi-Dimensional Experiments (MDA)

For full control over channels, Z-stacks, positions, intervals, and streaming to disk, edit the shared experiment document and run `start_experiment`:

```python
with ScopeOne() as scope:
    doc = scope.experiment_document()
    doc["plan"].update({
        "framesPerBurst": 5,
        "mdaIntervalMs": 1000.0,
        "zPositions": [0.0, 1.0, 2.0],
        "order": ["Time", "Z", "Channel"],
        "channelGroup": "Channel",
        "channels": [
            {"preset": "DAPI", "exposureMs": 10.0, "zOffsetUm": 0.0, "zStack": True, "skipFrames": 0},
            {"preset": "FITC", "exposureMs": 20.0, "zOffsetUm": 1.5, "zStack": True, "skipFrames": 0},
        ],
        "streamToDisk": True,
        "saveDir": "./data",
        "baseName": "mda_run",
        "format": "OmeTiff",  # OmeTiff, OmeZarr, Tiff, Binary
    })

    doc = scope.validate_experiment(doc)
    session = scope.start_experiment(doc).wait()
```

> **Tip:** `scope.snap()`, `scope.record(...)` and `scope.start_experiment(...)` all return a `RecordingSession`. Use it as a context manager (`with ... as session:`) or call `session.close()` when done to release retained frames from memory.

### 3. Recordings in the Python Ecosystem

`pip install "scopeone[xarray]"` adds what opens a recording as an [`xarray.DataArray`](https://docs.xarray.dev), whose axes `p`, `t`, `c`, `z`, `y`, `x` carry position labels, seconds, preset names and µm:

```python
from scopeone import open_recording

stack = session.to_xarray()                        # or, without ScopeOne running:
stack = open_recording("data/mda_run/mda_run.ome.tiff")

dapi = stack.sel(c="DAPI").max("z")                # nothing is read yet
labels = skimage.measure.label(dapi[0].values > 500)
```

Frames on disk are read when they are used (`stack.data` is a `dask` array); frames in memory, as from `snap()` and `record()`, are copied.

### 4. Live Viewer, Processing, and Analysis

Pull frames from ScopeOne, process them in Python, and push results straight back into the live viewer or pipeline:

```python
import numpy as np

with ScopeOne() as scope:
    # Pull a frame, modify it in NumPy, and display it as a layer in ScopeOne
    live = scope.latest_raw_frame("Camera")
    flipped = np.flipud(live.image)
    layer_key = scope.show_frame(live, image=flipped, layer_id="py_live", name="Flipped")

    # Adjust layer display and inspect image statistics
    scope.set_layer_layout("overlay")
    scope.set_layer_display(layer_key, colormap="Fire", opacity_percent=80)
    scope.auto_layer_levels(layer_key)
    hist = scope.get_layer_histogram(layer_key)
    profile = scope.get_line_profile(layer_key, 0, 0, 100, 100)

    # Run ScopeOne's C++/CUDA/ONNX pipeline on a NumPy array
    out = scope.process_image(flipped)
    scope.save_frame(out, "./data", base_name="processed", format="ome-tiff")
```

---

## Python Processing Modules

Write custom real-time pipeline steps in Python using `scopeone.processing`. ScopeOne lists your module with the provider `python`, alongside the built-in steps, under the id `python.<id>`, and builds UI controls from your parameter declarations.

```python
import numpy as np
from scopeone.processing import Integer, module

@module(
    "threshold",
    "My Threshold",
    Integer("level", "Level", default=100, minimum=0, maximum=65535),
)
def threshold(image, level, bits):
    """Receives a 2D uint8/uint16 array and returns a 2D uint8/uint16 array."""
    return np.where(image > level, (1 << bits) - 1, 0).astype(image.dtype)
```

### Parameter types

| Helper | Signature | UI Control |
| --- | --- | --- |
| `Integer` | `Integer(key, name, default, minimum=None, maximum=None, step=1)` | Integer spinbox / slider |
| `Real` | `Real(key, name, default, minimum=None, maximum=None, step=None, decimals=2)` | Floating-point spinbox |
| `Boolean` | `Boolean(key, name, default=False)` | Checkbox |
| `Choice` | `Choice(key, name, default, choices=[(label, value), ...])` | Dropdown menu |

- **Optional `bits` argument:** Include `bits` in your function signature to receive the frame's effective bit depth (e.g., `12` for a 12-bit camera stored in `uint16`). It is injected automatically and is not a parameter key.
- **Performance tip:** Keep per-frame work in compiled code (`numpy`, `scipy`, `torch`). See [`processing_frequency_filter.py`](https://github.com/Experimental-Microscopy-Lab/ScopeOne/blob/main/ScopeOneCore/python/scopeone/examples/processing_frequency_filter.py) for a multi-core `scipy.fft` bandpass filter.

### Reporting measurements

A module can also return `(array, measurements)` where `measurements` is a list of dicts containing `name`, numeric `value`, and optional pixel coordinates `x`, `y`. Measurements are broadcast as `measurement` events and can drive real-time [Triggers](#triggers).

```python
@module("peak", "Peak")
def peak(image):
    y, x = np.unravel_index(np.argmax(image), image.shape)
    return image, [{"name": "peak", "value": float(image[y, x]), "x": int(x), "y": int(y)}]
```

### Registering and configuring the Python interpreter

1. Save your script anywhere and add it in ScopeOne via **Python → Add Script…** in the pipeline panel, or programmatically via `scope.add_python_script("path/to/script.py")`.
2. ScopeOne remembers added scripts across restarts and records them in saved pipelines/experiments. Re-add a script after modifying its module list or parameters; remove it with **Python → Remove Script** or `scope.remove_python_script(...)`.
3. Each pipeline module runs in its own worker process (`python -m scopeone.processing serve script.py`), which needs `numpy` and `scopeone` installed.
4. Select the interpreter under **Settings → Python Interpreter**, or set the `SCOPEONE_PYTHON` environment variable (takes precedence over the UI setting; defaults to `python3`, or `python` on Windows). `print()` output goes to the ScopeOne log, and exceptions appear as step errors.

---

## Events, Triggers, and Hooks

### Events

Subscribe to live notifications without polling:

```python
scope.subscribe(["experiment_state", "measurement"])
event = scope.wait_event(["experiment_state"], timeout=60)
```

Event names: `config_loaded`, `config_unloaded`, `preview_state`, `stage_moved`, `experiment_state`, `time_point` (every event of one time point of the running experiment finished), `recording_saved`, `operation_finished` (autofocus or another function of its kind ended, with its status), `measurement`, `trigger_fired`, `halted` (Core stopped everything, with the reason), `property_changed`, `exposure_changed`, `config_group_changed`, `pixel_size_changed`, `image_snapped`, `log` (only delivered when explicitly named), plus hook events `before_event` / `after_event`.

The settings and snaps come as events whoever changed or took them: the window, a script, an agent, a run of Core or the device itself.

| Event | `data` |
| --- | --- |
| `property_changed` | `{"device": "Objective", "property": "Label", "value": "Nikon 20X Plan Fluor ELWD"}` |
| `exposure_changed` | `{"cameraId": "Camera", "exposureMs": 20.0}`, in place of `property_changed` |
| `config_group_changed` | `{"group": "Objective", "config": "20X"}`, `config` empty when no preset matches |
| `pixel_size_changed` | `{"cameraId": "Camera", "pixelSizeUm": 0.5}`, 0 when none is known |
| `image_snapped` | `{"sessionId": "...", "cameraIds": ["Camera"]}`, read with `session_frame` |

A setting that changes faster than ten times a second is sent at that rate, with its last value. Moving stages and live frames send none of these.

### Triggers

Triggers let ScopeOne Core react to a live processing measurement **within the same frame**—no Python client in the loop. When a measurement crosses a threshold, Core executes the action, emits `trigger_fired`, and enforces `cooldownMs` (default `5000`).

```python
scope.set_triggers([
    {
        "measurement": "contrast",
        "compare": "above",        # "above" or "below"
        "threshold": 0.02,
        "action": "record",        # "record", "apply_preset", or "stop_preview"
        "frames": 500,
        "preTriggerFrames": 50,    # optional ring buffer before threshold frame
        "cooldownMs": 10000,
    },
])
scope.subscribe(["trigger_fired"])
event = scope.wait_event(["trigger_fired"], timeout=3600)
```

- Supported actions:
  - `record`: records `frames` (default `100`) plus optional `preTriggerFrames` (default `0`) from the camera that measured, keeping the session in memory. Wrap the `experimentId` from `experiment_state` in `RecordingSession(scope, experiment_id)` to save it.
  - `apply_preset`: applies `preset` of `group` (validated against configuration limits).
  - `stop_preview`: stops preview on the camera that measured.
- Optional `cameraId` restricts a trigger to a specific camera (omit for any camera). Active triggers appear in `state_snapshot()["triggers"]`.

### Hooks

Hooks let your Python script intercept every event of a running multi-dimensional experiment (similar to `pycro-manager` acquisition hooks) to skip events, adjust XY/Z/exposure on the fly, or stop early:

```python
empty_positions = {3, 7}
focus_shift = {}

def before(event):
    if event["positionIndex"] in empty_positions:
        return "skip"
    if event["hasZ"]:
        return {"z": event["z"] + focus_shift.get(event["positionIndex"], 0.0)}

def after(data):
    frame = scope.latest_raw_frame(data["frames"][0]["cameraId"])
    focus_shift[data["event"]["positionIndex"]] = measure_defocus_um(frame)

scope.set_hooks(["before_event", "after_event"], timeout_ms=5000)
try:
    with scope.start_experiment(doc) as session:
        scope.run_hooks(before, after, session.experiment_id())
finally:
    scope.set_hooks([])
```

- `before(event)` returns `None` (continue), `"skip"`, `"stop"`, or a `dict` with `action` and/or overrides (`x`, `y`, `z`, `exposureMs`).
- `after(data)` returns `None` (continue) or `"stop"`.
- Hooks belong to the connection that sets them and are cleared when it closes. Do not call blocking `record()` on the same connection holding hooks; use `start_experiment()` + `run_hooks()`.

---

## Examples

Runnable scripts and notebooks are in [`examples/`](https://github.com/Experimental-Microscopy-Lab/ScopeOne/tree/main/ScopeOneCore/python/scopeone/examples):

| File | What it demonstrates |
| --- | --- |
| [`example_minimal.ipynb`](https://github.com/Experimental-Microscopy-Lab/ScopeOne/blob/main/ScopeOneCore/python/scopeone/examples/example_minimal.ipynb) | Minimal first session in a Jupyter notebook |
| [`demo_mmconfig_api_walkthrough.ipynb`](https://github.com/Experimental-Microscopy-Lab/ScopeOne/blob/main/ScopeOneCore/python/scopeone/examples/demo_mmconfig_api_walkthrough.ipynb) | End-to-end API walkthrough on the demo configuration |
| [`example_config_stage_record.py`](https://github.com/Experimental-Microscopy-Lab/ScopeOne/blob/main/ScopeOneCore/python/scopeone/examples/example_config_stage_record.py) | Loading configs, moving stages, and recording |
| [`example_hooks.py`](https://github.com/Experimental-Microscopy-Lab/ScopeOne/blob/main/ScopeOneCore/python/scopeone/examples/example_hooks.py) | Skipping positions and adjusting focus with acquisition hooks |
| [`example_image_scene_sync.py`](https://github.com/Experimental-Microscopy-Lab/ScopeOne/blob/main/ScopeOneCore/python/scopeone/examples/example_image_scene_sync.py) | Creating and synchronizing viewer markups |
| [`processing_offset.py`](https://github.com/Experimental-Microscopy-Lab/ScopeOne/blob/main/ScopeOneCore/python/scopeone/examples/processing_offset.py) | Minimal `@module` Python processing step |
| [`processing_frequency_filter.py`](https://github.com/Experimental-Microscopy-Lab/ScopeOne/blob/main/ScopeOneCore/python/scopeone/examples/processing_frequency_filter.py) | Multi-core `scipy.fft` bandpass filter module |
| [`processing_landing.py`](https://github.com/Experimental-Microscopy-Lab/ScopeOne/blob/main/ScopeOneCore/python/scopeone/examples/processing_landing.py) | Particle-landing measurement module for the iSCAT Landing demo scene |
| [`example_landing.py`](https://github.com/Experimental-Microscopy-Lab/ScopeOne/blob/main/ScopeOneCore/python/scopeone/examples/example_landing.py) | Building a pipeline and trigger around `processing_landing.py` |

---

## API Reference

`Frame` exposes image data as `frame.image` (`np.ndarray`) and typed metadata attributes: `camera`, `width`, `height`, `pixel_format`, `bits_per_sample`, `frame_index`, `timestamp_ns`, `source_roi`, and `measurements`.

<details>
<summary><strong>Lifecycle, State, and Events</strong></summary>

- `ScopeOne.version()`
- `ScopeOne.status()`
- `ScopeOne.capabilities()`
- `ScopeOne.state_snapshot()`
- `ScopeOne.load_config(config_path)`
- `ScopeOne.unload_config()`
- `ScopeOne.close()`
- `ScopeOne.subscribe(events=None)`
- `ScopeOne.unsubscribe(events=None)`
- `ScopeOne.wait_event(names=None, timeout=None)`
- `ScopeOne.action_log(since=None)`
- `ScopeOne.comment(text)`
- `ScopeOne.log(since=None, after=None)`

</details>

<details>
<summary><strong>Hardware, Cameras, Stages, Presets, and Light Sources</strong></summary>

- `ScopeOne.camera_ids()`
- `ScopeOne.loaded_devices()`
- `ScopeOne.device_properties(device, from_cache=True)`
- `ScopeOne.device_property_names(device)`
- `ScopeOne.get_property(device, property, from_cache=True)`
- `ScopeOne.set_property(device, property, value)`
- `ScopeOne.read_exposure(camera="All")`
- `ScopeOne.set_exposure(exposure_ms, camera="All")`
- `ScopeOne.camera_pixel_size(camera)`
- `ScopeOne.set_camera_pixel_size(camera, pixel_size_um, affine=None, group=None, preset=None)` / `ScopeOne.camera_stage_affine(camera)`: the pixel size presets of the cfg, in Micro-Manager's `ConfigPixelSize`, `PixelSize_um` and `PixelSizeAffine` lines, so the cfg stays readable by Micro-Manager
- `ScopeOne.get_roi(camera)`
- `ScopeOne.set_roi(camera, x, y, width, height)`
- `ScopeOne.set_half_roi(camera)`
- `ScopeOne.clear_roi(camera="All")`
- `ScopeOne.xy_stage_devices()` / `ScopeOne.z_stage_devices()`
- `ScopeOne.current_xy_stage_device()` / `ScopeOne.current_focus_device()`
- `ScopeOne.read_xy_position(device=None)` / `ScopeOne.read_z_position(device=None)`
- `ScopeOne.move_xy_relative(dx, dy, device=None)` / `ScopeOne.move_z_relative(dz, device=None)`
- `ScopeOne.move_xy_to(x, y, device=None)` / `ScopeOne.move_z_to(z, device=None)`
- `ScopeOne.start_stage_mosaic(camera_id, xy_stage_id, rows=1, columns=1, step_x_um=0.0, step_y_um=0.0, settle_ms=150, return_to_start=True, gallery_save_dir=None)`
- `ScopeOne.stage_mosaic_status()` / `ScopeOne.cancel_stage_mosaic()`
- `ScopeOne.autofocus(camera_id=None, z_stage_id=None, range_um=10.0, step_um=1.0, settle_ms=150, region_px=0)`
- `ScopeOne.auto_exposure(camera_id=None, target=0.7, max_exposure_ms=1000.0)`
- `ScopeOne.calibrate_stage(camera_id=None, xy_stage_id=None, settle_ms=150, group=None, preset=None)`
- `ScopeOne.center(x, y, camera_id=None, xy_stage_id=None)` / `ScopeOne.correct_drift(camera_id=None, xy_stage_id=None, new_reference=False, settle_ms=150)`: both need `calibrate_stage` first
- `ScopeOne.acquire_background(file, camera_id=None, frames=20, dark=False)`
- `ScopeOne.cancel_operation()`: ends whichever of these six runs, from another connection, as each returns only when it ends, with its status and `result`. One runs at a time, and `status()["operation"]` gives its `name`, `state`, and the `frames` it has looked at of `totalFrames` (0 when not known beforehand)
- `ScopeOne.halt(reason="")`: stops everything and turns the light off, as the Halt button does; the operator resets it
- `ScopeOne.set_episode_directory(directory)` / `ScopeOne.episode_directory()`: records each run of these six in a subfolder: `steps.csv` (every move, finished move, position read and frame, with `timestampNs` on the clock of the frames), the frames as TIFF in `frames/`, and `episode.json` with the parameters and the outcome
- `ScopeOne.config_groups()` / `ScopeOne.channel_group()` / `ScopeOne.configs(group)` / `ScopeOne.current_config(group)` / `ScopeOne.set_config(group, config)`
- `ScopeOne.config_preset(group, preset)` / `ScopeOne.set_config_preset(group, preset, settings)`
- `ScopeOne.remove_config_preset(group, preset)` / `ScopeOne.rename_config_preset(group, preset, new_name)`
- `ScopeOne.add_config_group(group, properties)` / `ScopeOne.remove_config_group(group)` / `ScopeOne.rename_config_group(group, new_name)` / `ScopeOne.set_config_group_properties(group, properties)`
- `ScopeOne.light_sources()`
- `ScopeOne.set_light_source(name, power_device, power_property, enable_device="", enable_property="", on_value="", off_value="", reading_device="", reading_property="")`

</details>

<details>
<summary><strong>Preview, Image Windows, Layers, Analysis, and Markups</strong></summary>

- `ScopeOne.start_preview(camera="All")` / `ScopeOne.stop_preview(camera="All")`
- `ScopeOne.image_windows()` / `ScopeOne.open_image_window(session_id, title=None, camera_id=None)`
- `ScopeOne.activate_image_window(document_id)` / `ScopeOne.close_image_window(document_id=None)`
- `ScopeOne.process_image_window(document_id=None, complete_stack=False)`
- `ScopeOne.save_image_window(save_dir, base_name, document_id=None, format="ome-tiff", compression=False, compression_level=6)`
- `ScopeOne.list_layers()` / `ScopeOne.layer_options()` / `ScopeOne.move_layer(layer_key, offset)`
- `ScopeOne.set_layer_layout(layout)` / `ScopeOne.set_visible_layers(layer_keys)`
- `ScopeOne.set_layer_display(layer_key, visible=None, opacity_percent=None, gamma=None, colormap=None, blending=None, levels=None)`
- `ScopeOne.auto_layer_levels(layer_key)` / `ScopeOne.full_layer_levels(layer_key)` / `ScopeOne.set_layer_auto_stretch(layer_key, enabled)`
- `ScopeOne.get_source_display_transform(source_id)` / `ScopeOne.set_source_display_transform(source_id, offset_x=None, offset_y=None, zoom_percent=None, flip_x=None, flip_y=None)` / `ScopeOne.reset_source_display_transform(source_id)`
- `ScopeOne.remove_static_layer(layer_key)` / `ScopeOne.clear_static_layers()`
- `ScopeOne.get_layer_histogram(layer_key)` / `ScopeOne.get_pixel_value(layer_key, x, y)` / `ScopeOne.get_line_profile(layer_key, x1, y1, x2, y2)`
- `ScopeOne.create_line_markup(layer_key, x1, y1, x2, y2, label="", role="generic")`
- `ScopeOne.create_rect_markup(layer_key, x, y, width, height, label="", role="generic")`
- `ScopeOne.list_markups(layer_key=None)` / `ScopeOne.update_markup(markup_id, label=None, visible=None, selected=None, **geometry)`
- `ScopeOne.remove_markup(markup_id)` / `ScopeOne.clear_markups(layer_key=None)`

</details>

<details>
<summary><strong>Processing Pipeline, Triggers, and Hooks</strong></summary>

- `ScopeOne.processing_state()` / `ScopeOne.processing_modules()`
- `ScopeOne.set_processing_bit_depth(bit_depth)`
- `ScopeOne.start_processing(camera_id=None)` / `ScopeOne.stop_processing()`
- `ScopeOne.add_python_script(path)` / `ScopeOne.remove_python_script(path)`
- `ScopeOne.add_processing_module(kind, parameters=None)` / `ScopeOne.remove_processing_module(index)`
- `ScopeOne.set_processing_module_parameters(index, parameters)` / `ScopeOne.reset_processing_module_state(index)`
- `ScopeOne.process_image(image, camera="python", bits_per_sample=None)`: runs the pipeline on one image as the live processing would, with the measurements in `frame.measurements`
- `ScopeOne.latest_raw_frame(camera)` / `ScopeOne.layer_frame(layer_key)`
- `ScopeOne.show_frame(frame, image=None, layer_id="python_result", name="Python Result")`
- `ScopeOne.show_image(image, layer_id="python_result", name="Python Result", camera="python", bits_per_sample=None)`
- `ScopeOne.save_frame(frame, save_dir, base_name, image=None, format="ome-tiff", compression=False, compression_level=6)`
- `ScopeOne.save_image(image, save_dir, base_name, format="ome-tiff", compression=False, compression_level=6, camera="python", bits_per_sample=None)`
- `ScopeOne.triggers()` / `ScopeOne.set_triggers(triggers)`
- `ScopeOne.set_hooks(hooks, timeout_ms=5000)` / `ScopeOne.hook_reply(hook_id, action="continue", **changes)` / `ScopeOne.run_hooks(before=None, after=None, experiment_id=None)`

*(Stop real-time processing before changing bit depth, adding/removing modules, updating module parameters, or resetting module state.)*

</details>

<details>
<summary><strong>Experiments and RecordingSession</strong></summary>

- `ScopeOne.experiment_document()` / `ScopeOne.validate_experiment(document)`
- `ScopeOne.save_experiment(file_path, document)` / `ScopeOne.load_experiment(file_path)`
- `ScopeOne.start_experiment(document)` / `ScopeOne.experiment_status(experiment_id)` / `ScopeOne.cancel_experiment(experiment_id)` / `ScopeOne.pause_experiment(experiment_id, paused=True)`
- `ScopeOne.record(frames, camera="All", timeout_ms=120000, mda_interval_ms=0.0, z_positions=None, positions=None, order=None)`
- `RecordingSession.experiment_id()` / `RecordingSession.status()` / `RecordingSession.document()` / `RecordingSession.cancel()`
- `RecordingSession.camera_ids()` / `RecordingSession.frame_count(camera=None)`
- `RecordingSession.frame(camera, index)` / `RecordingSession.frames(camera)`
- `RecordingSession.wait()`
- `RecordingSession.to_xarray(camera=None)` / `scopeone.open_recording(path, camera=None)`
- `RecordingSession.save(save_dir, base_name, format="ome-tiff", compression=False, compression_level=6)`
- `RecordingSession.close()`

</details>

---

## Advanced and Protocol Reference

For developers building custom clients, agent adapters, or inspecting the underlying Local API wire protocol:

<details>
<summary><strong>Local API Transport, Framing, and Frame Transfer</strong></summary>

ScopeOne uses one local control channel for JSON commands and one shared-memory block per connection for frame transfer.

- **Control endpoint (Windows):** `\\.\pipe\ScopeOne.Api.local`
- **Control endpoint (Linux / macOS):** `<tempdir>/ScopeOne.Api.local`
- **Framing:** 4-byte little-endian unsigned payload size followed by UTF-8 JSON (max payload: 64 MiB).
- **Request / Response:** Requests may include a string or numeric `requestId` (echoed by the server).
  - Success: `{"type": "<request>", "requestId": 1, "ok": true, ...}`
  - Error: `{"type": "<request>", "requestId": 1, "ok": false, "error": "..."}`
  - Event (subscribed connections only, no `requestId`, may arrive between a request and its response): `{"event": "<name>", "time": "2026-11-13T09:30:00.125Z", "data": {...}}`
- **Shared-memory frame transfer:**
  - Mapping name: `mappingName` of `frame_mapping_info`, another one for each connection (Windows file mapping / POSIX `/dev/shm`)
  - Header layout: `scopeone::core::SharedFrameHeader`; pixel data starts at `scopeone::core::kSharedFrameHeaderSize`.
  - Frame responses return `camera`, `width`, `height`, `stride`, `payloadBytes`, `pixelFormat`, `bitsPerSample`, `frameIndex`, `timestampNs`, and `sourceRoi*` fields.
- **Python processing module worker protocol:**
  - Discovery: `python -m scopeone.processing describe script.py` prints one JSON line listing modules and parameters.
  - Runtime: `python -m scopeone.processing serve script.py` reads one JSON line per frame on `stdin` (`module`, `parameters`, `width`, `height`, `stride`, `format` (`mono8`/`mono16`), `bits`, `mapping`, `capacity`) and writes one JSON line on `stdout` (`width`, `height`, `format`, `bytes`, optional `measurements`, or `error`), writing output pixels to the start of the shared memory (up to 2× input frame bytes).

</details>

<details>
<summary><strong>Multi-Channel and MDA Experiment Plan Fields</strong></summary>

Experiment documents (schema version 2) are parsed strictly: every schema field is required, unknown fields are rejected, and plans whose exposures, positions, Z positions, or channel presets exceed `ScopeOneLimit` ranges are rejected by `validate_experiment`.

- **Multi-channel fields:**
  - `channelGroup` and `channels`: each channel entry takes `preset`, `exposureMs` (`0` keeps `plan.exposureMs`), `zOffsetUm`, `zStack` (`false` acquires only the middle Z slice), `skipFrames` (`n` acquires every `(n + 1)`-th time point), optional `color` (`#RRGGBB`), and optional `cameraId`.
  - `order`: axes from slowest to fastest (must include `Channel` when `channels` is non-empty; must have `Time` before `Z` and `Channel` when there are several bursts).
- **Positions, timing, shutter, and autofocus:**
  - `positions[i].label` (unique name) and `positions[i].z` (per-position focus; Z positions become relative offsets).
  - `timeIntervalsMs`: explicit gap list (`framesPerBurst - 1` values), mutually exclusive with `mdaIntervalMs`.
  - `keepShutterOpenSlices` / `keepShutterOpenChannels`: keep shutter open within Z or channel blocks; restored on completion.
  - `autofocus` / `autofocusEveryFrames`: run core autofocus before each position and shift subsequent Z positions accordingly.
  - `hardwareSequencing`: run Z slices (or fastest-axis channels) as hardware-triggered camera sequences when supported.
  - `comment`: stored in OME image description and `scopeone.acquisition` metadata.
  - `streamToDisk`, `saveDir`, `baseName`: set together for streamed disk output.

</details>

<details>
<summary><strong>Action Log, Application Log, and Agent Adapters</strong></summary>

- **Access:** The operator sets what clients of the Local API may do, with `--api-access` or under **Settings → Local API Access**: `observe` reads and shows, `acquire` (the default) also runs the devices of the loaded configuration within its limits and writes what it takes, `configure` also loads and edits configurations and changes the processing, also through the `processing` of an experiment document; a document without it keeps the current processing. A refused request names the access it needs; `capabilities()` lists `acquireOperations` and `configureOperations`, and `status()["apiAccess"]` the access given. The console of the window is not bound by it.
- **Light budget and watchdog:** A cfg line `ScopeOneLightBudget,<seconds>` bounds the camera exposure the sample gets from the load of the configuration on; `ScopeOneWatchdog,<seconds>` stops what clients started, and turns off a light they left on, once no request comes for that long. A client that waits for events, or for its model, sends a request more often than that, as `examples/agent_watch.py` does. On either, Core stops previews, recording, experiment, mosaic and functions such as autofocus, turns the light sources off, leaves the stages and the channel of a halted experiment where they are, writes a `halt` entry to the action log and sends `halted`; so do the Halt button of the app (Shift+Esc) and `halt()`. The halt latches: a request that starts or moves something is refused until the operator clicks Halted in the status bar to reset it, and the reset starts nothing again. `status()` reports `haltReason`, `lightExposureS`, `lightBudgetS` and `watchdogS`. The exposure counts as the time the sample is lit, which holds when the light is on only while the camera exposes.
- **Action log (`action_log(since=None)`):** Records every hardware/filesystem mutation, pipeline edit, trigger action, equivalent GUI action and `comment(text)` (the last 10,000 entries; all of them in `actions.jsonl`, below) with `time`, `origin` (`api`, or `api:<client>` for a connection opened as `ScopeOne(client="<client>")` or an MCP client, which gives its name when it connects; `console`, `trigger`, `gui`, `core`), `operation`, `parameters`, `success`, and `error`. Core logs each move and setting its own runs make, an experiment, a mosaic or a function such as autofocus, with origin `core` and the run in `parameters.run`; a relative move gives the position it ended at in `parameters.position`; each configuration load adds a `load_devices` entry with the devices that loaded and failed and the name of a copy of the cfg kept in the log folder. Saved recordings include relevant entries as `actionLog` in `<baseName>_metadata.json`.
- **Application log (`log(since=None, after=None)`):** Human-readable messages from ScopeOne, driver hosts (`driverhost:<driver>`), and Python modules (`python:<module>`), also written to `ScopeOne.log`. Each start of ScopeOne writes its logs to a folder of its own in the app data `logs` folder, named by the start time, and folders older than a year are deleted. Beside `ScopeOne.log` it holds `actions.jsonl`, every entry of the action log and every `hook_reply`, one JSON object a line, and the Micro-Manager logs `CoreLog.txt` / `CoreLog-<camera>.txt`.
- **Agent adapters:** The desktop app ships with a standalone C++ `ScopeOneMcpServer` for MCP-compatible agents. Custom Python adapters using this package should inspect `capabilities()` (operation classifications) and `state_snapshot()` (inventory, limits, state) and use one `ScopeOne` connection per thread.

</details>

---

## License

BSD-3-Clause — see [`LICENSE`](https://github.com/Experimental-Microscopy-Lab/ScopeOne/blob/main/LICENSE) for details.
