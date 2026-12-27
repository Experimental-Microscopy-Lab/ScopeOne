# Keeps an experiment watched by a model after the conversation that started it has ended.
#
# The folder holds task.md, what the experiment is for, written by you. On each wake the script starts
# a fresh agent in that folder with only the ScopeOne MCP tools and task.md. The agent reads the task
# and ScopeOne's action log since the watch began, where its actions and comments of earlier wakes
# are, looks at the microscope, acts, comments on what it saw and why, and answers when to wake it
# again: after a time, or at a ScopeOne event such as the end of a time point, whichever comes first.
#
#   python agent_watch.py results/watch --mcp-server build/ScopeOneMcpServer
#
# The Local API access the operator gave ScopeOne bounds what the agent may do. Each wake's answer, turns
# and cost go to wakes.jsonl; the comments are saved with the experiments recorded after them.
#
# The watch is kept in the folder: watch.json holds when it began and the last wake, and action_log.jsonl
# the action log since then, which outlives a restart of ScopeOne. Run the same command again after the
# script or ScopeOne stopped, and the watch goes on with the next wake at once.
import argparse
import datetime
import json
import re
import subprocess
import time
from pathlib import Path

from scopeone import ScopeOne

PROMPT = """You run a microscope experiment through the ScopeOne MCP tools. It is now {now}, wake {wake}.
task.md says what the experiment is for. Read it, and read action_log since {since}: it holds what was
done and commented on earlier wakes. If ScopeOne was restarted since, the entries before are in
action_log.jsonl. Look at the microscope and act. Before you finish, add a comment with
what you saw, with experiment ids and frame indices, what you did and why. End your answer with one line:
NEXT <seconds> [<event> ...] to look again after that many seconds, or at the first of the named events
(such as time_point or experiment_state) if one comes sooner, or DONE when the task is finished."""


def heartbeat_s(scope):
    """How often a request must come so that the watchdog of the configuration does not halt the experiment."""
    watchdog = scope.status()["watchdogS"]
    return min(30.0, watchdog / 3.0) if watchdog else 30.0


def run_agent(scope, folder, mcp_config, wake, since, model, disallowed_tools):
    now = datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds")
    command = ["claude", "-p", PROMPT.format(now=now, wake=wake, since=since),
               "--mcp-config", mcp_config, "--strict-mcp-config",
               "--allowedTools", "mcp__scopeone", "Read",
               "--output-format", "json"]
    if model:
        command += ["--model", model]
    if disallowed_tools:
        command += ["--disallowedTools", *disallowed_tools]
    process = subprocess.Popen(command, cwd=folder, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                               stdin=subprocess.DEVNULL)
    # A model that thought for longer than the watchdog time had its experiment halted, as nothing else
    # sent a request meanwhile
    while True:
        try:
            output, errors = process.communicate(timeout=heartbeat_s(scope))
            break
        except subprocess.TimeoutExpired:
            continue
    try:
        return json.loads(output)
    except json.JSONDecodeError:
        return {"result": output + errors}


def wait_for(scope, events, seconds, after):
    """Waits for the first of the events sent after the given time, or for the seconds to pass.

    A halt of Core always wakes the agent. A request within the watchdog time of the configuration tells
    it that the watch goes on.
    """
    deadline = time.monotonic() + seconds
    while (remaining := deadline - time.monotonic()) > 0:
        event = scope.wait_event(events + ["halted"], timeout=min(remaining, heartbeat_s(scope)))
        if event is not None and datetime.datetime.fromisoformat(event["time"]) >= after:
            return


def save_action_log(scope, path, since):
    """Adds the action log entries since the watch began that the file does not hold yet."""
    lines = path.read_text().splitlines() if path.exists() else []
    known = set(lines)
    with open(path, "a") as file:
        for entry in scope.action_log(since):
            line = json.dumps(entry, sort_keys=True)
            if line not in known:
                file.write(line + "\n")


def main():
    parser = argparse.ArgumentParser(description="Wake a model to watch an experiment")
    parser.add_argument("folder", type=Path, help="folder with task.md")
    parser.add_argument("--mcp-server", type=Path, required=True, help="path of ScopeOneMcpServer")
    parser.add_argument("--model", help="model of the agent, the default of claude otherwise")
    parser.add_argument("--disallowed-tools", nargs="*", default=[],
                        help="tools the agent may not use, such as mcp__scopeone__log when the log holds the answer")
    args = parser.parse_args()

    folder = args.folder.resolve()
    mcp_config = json.dumps({"mcpServers": {"scopeone": {"command": str(args.mcp_server.resolve())}}})
    state_path = folder / "watch.json"
    state = (json.loads(state_path.read_text()) if state_path.exists()
             else {"since": datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds"), "wake": 0})
    if state.get("done"):
        print("the watch is done")
        return
    since = state["since"]
    scope = ScopeOne()
    # Subscribed for the whole watch, so an event between the answer and the start of the wait is not missed
    scope.subscribe([name for name in scope.capabilities()["events"] if name not in ("log", "measurement")])
    wake = state["wake"] + 1
    while True:
        reply = run_agent(scope, folder, mcp_config, wake, since, args.model, args.disallowed_tools)
        # Counting the events from the start of the wake woke the agent again at once on the events of
        # what it had just done itself, such as the experiment it started. An event between its last look
        # and its answer waits for the next wake, which reads the state first.
        answered = datetime.datetime.now(datetime.timezone.utc)
        text = reply.get("result", "")
        with open(folder / "wakes.jsonl", "a") as log:
            log.write(json.dumps({"wake": wake, "time": datetime.datetime.now().isoformat(timespec="seconds"),
                                  "turns": reply.get("num_turns"), "costUsd": reply.get("total_cost_usd"),
                                  "answer": text}) + "\n")
        answers = [line.strip() for line in text.splitlines()
                   if re.fullmatch(r"DONE|NEXT \d+(?:\.\d+)?(?: \w+)*", line.strip())]
        answer = answers[-1] if answers else ""
        print(f"wake {wake}: {answer or 'no answer'}", flush=True)
        save_action_log(scope, folder / "action_log.jsonl", since)
        state.update(wake=wake, done=answer == "DONE")
        state_path.write_text(json.dumps(state))
        if answer == "DONE":
            break
        # A wake that failed or did not answer is tried again in a minute, as the experiment it watches
        # runs on
        seconds, *events = answer.split()[1:] if answer else ("60",)
        # A wait without events slept without a request, and the watchdog of the configuration
        # halted the experiment
        wait_for(scope, events, float(seconds), answered)
        wake += 1


if __name__ == "__main__":
    main()
