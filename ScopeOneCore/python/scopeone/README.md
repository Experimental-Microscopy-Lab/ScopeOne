# scopeone

Control ScopeOne from a Python script or Jupyter notebook. You can list cameras, change exposure, read images as NumPy arrays, and automate recordings.

## Install

You need Python 3.11 or later and the [ScopeOne desktop app](https://github.com/Experimental-Microscopy-Lab/ScopeOne/releases). Use the same release version of the app and Python package.

```sh
python -m pip install scopeone
```

## Connect to ScopeOne

Start the ScopeOne app on the same computer and load your microscope configuration. Run this in Python to check the connection and list your cameras.

```python
from scopeone import ScopeOne

with ScopeOne() as scope:
    print(scope.version())
    print(scope.camera_ids())
```

The [first notebook](https://github.com/Experimental-Microscopy-Lab/ScopeOne/blob/main/ScopeOneCore/python/scopeone/examples/example_minimal.ipynb) shows how to take an image. The [examples](https://github.com/Experimental-Microscopy-Lab/ScopeOne/tree/main/ScopeOneCore/python/scopeone/examples) cover recordings, stages, and image processing.

## Python processing modules

To run your own image processing code on live frames, open the processing panel in ScopeOne and select **Python > Add Script…**. Start with the [offset example](https://github.com/Experimental-Microscopy-Lab/ScopeOne/blob/main/ScopeOneCore/python/scopeone/examples/processing_offset.py). Its function takes an image as a NumPy array and returns the processed image.
