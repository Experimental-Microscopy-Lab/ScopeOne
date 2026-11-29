"""Runs the tests against a headless ScopeOne started for them with a camera of each provider:
Camera, the Micro-Manager demo camera of config/ScopeOne_MM_demo.cfg, and the Example Microscope, a
ScopeOne driver whose camera looks through its own focus.

ScopeOne is build/ScopeOne of the repository, or SCOPEONE_BIN. It gets a temporary directory of its
own as TMPDIR, so its Local API socket does not meet another ScopeOne, and a configuration written
there, as some tests edit it. The shared frame memory has one name for every ScopeOne, so no other
ScopeOne may run during the tests.
"""

import os
import signal
import subprocess
import time
from pathlib import Path

import pytest

REPOSITORY = Path(__file__).resolve().parents[1]
MICROSCOPE_CAMERA = "Example Microscope.1"
MICROSCOPE_FOCUS = "Example Microscope.2"
CAMERAS = ["Camera", MICROSCOPE_CAMERA]


@pytest.fixture(scope="session")
def scopeone_process(tmp_path_factory):
    work = tmp_path_factory.mktemp("scopeone")
    config = work / "test.cfg"
    config.write_text((REPOSITORY / "config" / "ScopeOne_MM_demo.cfg").read_text()
                      + "\nScopeOneDevice,Example Microscope,example.camera,Example Microscope\n")
    binary = Path(os.environ.get("SCOPEONE_BIN", REPOSITORY / "build" / "ScopeOne"))
    os.environ["TMPDIR"] = str(work)
    process = subprocess.Popen([str(binary), "--headless", "--config", str(config)],
                               cwd=binary.parent, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    yield {"process": process, "config": config}
    process.send_signal(signal.SIGTERM)
    process.wait(timeout=30)


@pytest.fixture(scope="session")
def scope(scopeone_process):
    from scopeone import ScopeOne

    client = ScopeOne()
    # Requests about the hardware are refused while the configuration loads
    deadline = time.monotonic() + 60
    while (state := client.status())["configurationState"] != "loaded":
        assert time.monotonic() < deadline, f"the configuration did not load: {state}"
        time.sleep(0.2)
    yield client
    client.close()


@pytest.fixture(params=CAMERAS)
def camera(request):
    return request.param
