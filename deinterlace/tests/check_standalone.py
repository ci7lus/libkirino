"""Run the public standalone consumer and check its direct dependency boundary."""

from pathlib import Path
import subprocess
import sys

executable = Path(sys.argv[1]).resolve()
result = subprocess.run([executable], capture_output=True, text=True, timeout=20)
assert result.returncode == 0, result.stdout + result.stderr
assert result.stdout.strip() == "processed_frames=6", result.stdout
for file in [executable, executable.parent / "libKirinoDeinterlace.dylib"]:
    links = subprocess.run(
        ["otool", "-L", file], capture_output=True, text=True, check=True
    ).stdout
    assert all(
        x not in links
        for x in ["libkirino_core", "libkirino_analysis", "KirinoPlayer", "libswift"]
    ), links
print("PASS standalone synthetic consumer; core and Player absent")
