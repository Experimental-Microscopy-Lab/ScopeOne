# napari-scopeone

Use your ScopeOne camera from napari. View the live image, take snapshots, and open time series or Z stacks as napari layers.

## Install

You need Python 3.11 or later and the [ScopeOne desktop app](https://github.com/Experimental-Microscopy-Lab/ScopeOne/releases) on the same computer. Use the same release version of ScopeOne and the plugin. The command below also installs napari with its Qt interface.

```sh
python -m pip install "napari[all]" napari-scopeone
```

## Take your first image

1. Start ScopeOne and load your microscope configuration.
2. Open napari with the ScopeOne panel.

   ```sh
   napari -w napari-scopeone
   ```

3. Choose a camera and click **Live**. Click **Snap** to keep a frame as a separate layer.

To record a time series or Z stack, set the time points or Z positions in the **Record** panel and choose a save folder. The plugin saves the recording as OME-TIFF and opens it in napari when it is ready.
