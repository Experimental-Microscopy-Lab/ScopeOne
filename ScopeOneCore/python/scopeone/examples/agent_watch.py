# Keeps an experiment watched by a model after the conversation that started it has ended.
#
# The folder holds task.md, what the experiment is for, written by you. On each wake the script starts
# a fresh agent in that folder with only the ScopeOne MCP tools and the files there. The agent reads
# the task and its notes from earlier wakes, looks at the microscope, acts, adds to notes.md, and
# answers with the time to the next wake, so the experiment lives in the folder, not in a chat.
#
#   python agent_watch.py results/watch --mcp-server build/ScopeOneMcpServer
#
# Starting it approves the hardware operations the task needs. Each wake's answer, turns and cost go
# to wakes.jsonl; what the agent saw and why it acted goes to notes.md and ScopeOne's action log.
import argparse
import datetime
import json
import re
import subprocess
import time
from pathlib import Path

PROMPT = """You run a microscope experiment through the ScopeOne MCP tools. It is now {now}, wake {wake}.
task.md says what the experiment is for. notes.md holds what you saw and did on earlier wakes; it does
not exist on the first wake. Read both, look at the microscope, and act. Starting this watch approved
the hardware operations the task needs, so set confirm=true for them. Then add to notes.md what you
saw, with experiment ids and frame indices, what you did and why. End your answer with one line:
NEXT <seconds> for when to look again, or DONE when the task is finished."""


def run_agent(folder, mcp_config, wake, model):
    command = ["claude", "-p", PROMPT.format(now=datetime.datetime.now().isoformat(timespec="seconds"), wake=wake),
               "--mcp-config", mcp_config, "--strict-mcp-config",
               "--allowedTools", "mcp__scopeone", "Read", "Write", "Edit",
               "--output-format", "json"]
    if model:
        command += ["--model", model]
    result = subprocess.run(command, cwd=folder, capture_output=True, text=True, stdin=subprocess.DEVNULL)
    return json.loads(result.stdout)


def main():
    parser = argparse.ArgumentParser(description="Wake a model to watch an experiment")
    parser.add_argument("folder", type=Path, help="folder with task.md")
    parser.add_argument("--mcp-server", type=Path, required=True, help="path of ScopeOneMcpServer")
    parser.add_argument("--model", help="model of the agent, the default of claude otherwise")
    args = parser.parse_args()

    folder = args.folder.resolve()
    mcp_config = json.dumps({"mcpServers": {"scopeone": {"command": str(args.mcp_server.resolve())}}})
    wake = 1
    while True:
        started = time.monotonic()
        reply = run_agent(folder, mcp_config, wake, args.model)
        text = reply.get("result", "")
        with open(folder / "wakes.jsonl", "a") as log:
            log.write(json.dumps({"wake": wake, "time": datetime.datetime.now().isoformat(timespec="seconds"),
                                  "turns": reply.get("num_turns"), "costUsd": reply.get("total_cost_usd"),
                                  "answer": text}) + "\n")
        last = text.strip().splitlines()[-1] if text.strip() else ""
        print(f"wake {wake}: {last}", flush=True)
        match = re.fullmatch(r"NEXT (\d+(?:\.\d+)?)", last.strip())
        if not match:
            break
        time.sleep(max(0.0, float(match.group(1)) - (time.monotonic() - started)))
        wake += 1


if __name__ == "__main__":
    main()
