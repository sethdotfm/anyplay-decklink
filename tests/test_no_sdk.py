"""No file of the Blackmagic SDK, no binary, and one source file that includes the SDK."""
import pathlib
import subprocess
import sys

root = pathlib.Path(__file__).resolve().parent.parent
names = subprocess.run(
    ["git", "-C", str(root), "ls-files", "-z"], capture_output=True, check=True
).stdout.decode().split("\0")
files = [n for n in names if n]
assert files, "git lists no files"
bad = []
for name in files:
    if name.rsplit("/", 1)[-1].lower().startswith("decklinkapi") or name.endswith(".idl"):
        bad.append(f"{name}: a file of the SDK")
    data = (root / name).read_bytes()
    if b"\0" in data:
        bad.append(f"{name}: a binary")
    if b"Blackmagic Design" + b" Pty" in data:
        bad.append(f"{name}: has the copyright line of the SDK")
    if b"#include \"DeckLinkAPI" in data and name != "src/decklink_card.cpp":
        bad.append(f"{name}: includes the SDK")
sys.exit("\n".join(bad) or 0)
