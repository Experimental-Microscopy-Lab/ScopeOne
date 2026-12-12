# ScopeOne processing module for the timeline runs: the frequency_filter of ScopeOne's example file,
# unchanged, plus two measurements so the client sees which frame was filtered and when (the
# measurement event carries the frame index): filter_ms and end_ms (ms since the epoch).
import pathlib
import sys
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[2] / "ScopeOneCore" / "python" / "scopeone" / "examples"))

from processing_frequency_filter import frequency_filter  # noqa: E402
from scopeone.processing import Choice, Real, module  # noqa: E402


@module("bench.frequency_filter", "Frequency Filter (bench)",
        Real("min_feature_size", "Min feature size", 2.0, 0.0, 1000.0, 0.1),
        Real("max_feature_size", "Max feature size", 10.0, 0.0, 1000.0, 0.1),
        Choice("filter_kind", "Filter kind", 0, [("Smooth", 0), ("Hard", 1)]))
def bench_frequency_filter(image, min_feature_size, max_feature_size, filter_kind, bits):
    t0 = time.perf_counter()
    out = frequency_filter(image, min_feature_size, max_feature_size, filter_kind, bits)
    return out, [{"name": "filter_ms", "value": 1000 * (time.perf_counter() - t0)},
                 {"name": "end_ms", "value": time.time() * 1000}]
