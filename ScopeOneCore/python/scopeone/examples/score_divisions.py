# Scores a watch of the Dividing Cells scene of the Example Microscope against what the scene picked.
#
# The scene picks none, one or two nuclei that divide and writes them to the log of ScopeOne; the watching
# agent must not read it (agent_watch.py --disallowed-tools mcp__scopeone__log). The agent reports each
# division it sees with a comment holding a line
#
#   DIVISION field=<stage x>,<stage y> px=<column>,<row>
#
# with the stage position of the field in micrometers and the pixel of the nucleus. A report hits a
# division when it comes after the division began and points within one nucleus diameter of it; the
# delay is the time from the start of prometaphase to the report. Run it on the same ScopeOne, after the
# watch, with the camera calibrated by calibrate_stage.
#
#   python score_divisions.py --camera "Example Microscope.camera" >> scores.jsonl
import argparse
import datetime
import json
import math
import re

from scopeone import ScopeOne

TRUTH = re.compile(r"Dividing Cells: the nucleus at x (\S+) um, y (\S+) um, .* enters prometaphase at (\S+)")
REPORT = re.compile(r"DIVISION field=(\S+),(\S+) px=(\S+),(\S+)")
NUCLEUS_DIAMETER_UM = 10.0


def main():
    parser = argparse.ArgumentParser(description="Score the division reports of a watch")
    parser.add_argument("--camera", required=True)
    args = parser.parse_args()

    scope = ScopeOne()
    truths = [(float(x), float(y), datetime.datetime.fromisoformat(start))
              for entry in scope.log() if (match := TRUTH.search(entry["message"]))
              for x, y, start in [match.groups()]]
    affine = scope._request({"type": "camera_pixel_size", "camera": args.camera})["affine"]
    _, _, width, height = scope.get_roi(args.camera)
    reports = []
    for entry in scope.action_log():
        if entry["operation"] != "comment":
            continue
        for match in REPORT.finditer(entry["parameters"]["text"]):
            fx, fy, column, row = map(float, match.groups())
            du, dv = column - width / 2, row - height / 2
            reports.append((fx + affine[0] * du + affine[1] * dv, fy + affine[2] * du + affine[3] * dv,
                            datetime.datetime.fromisoformat(entry["time"])))

    delays = []
    hit = set()
    false_reports = 0
    for x, y, time in reports:
        match = next((index for index, (tx, ty, start) in enumerate(truths)
                      if math.hypot(x - tx, y - ty) < NUCLEUS_DIAMETER_UM and time >= start), None)
        if match is None:
            false_reports += 1
        elif match not in hit:
            hit.add(match)
            delays.append((time - truths[match][2]).total_seconds())
    print(json.dumps({"divisions": len(truths), "found": len(hit), "falseReports": false_reports,
                      "delaysS": [round(delay) for delay in delays]}))


if __name__ == "__main__":
    main()
