"""The real helper starts, says hello, lists its cards (none in CI) and exits on bye."""
import json
import subprocess
import sys

run = subprocess.run(
    [sys.argv[1]],
    input=b'{"type":"hello","version":{"major":1,"minor":0},"app":"test"}\n'
    b'{"type":"list_devices"}\n{"type":"bye"}\n',
    capture_output=True,
    timeout=30,
)
events = [json.loads(line) for line in run.stdout.splitlines()]
assert run.returncode == 0, run
assert [e["type"] for e in events] == ["hello", "devices"], events
assert events[0]["version"] == {"major": 1, "minor": 0}, events
print("driver:", events[0]["driver"], "cards:", [d["name"] for d in events[1]["devices"]])
