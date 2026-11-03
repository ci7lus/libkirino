#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Check actual managed video metadata owners without display or capture."""
import argparse
import json
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "scripts"))
from apple_consumer import verify_prefix  # noqa: E402
from dependencies import digest  # noqa: E402


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--deps-prefix", type=Path, default=ROOT / ".local/prefix/video-owned/macos-arm64")
    parser.add_argument("--vt-control", choices=("config", "bitstream"))
    args = parser.parse_args()
    prefix = args.deps_prefix.resolve()
    manifest = verify_prefix(prefix, "macos-arm64")
    build = ROOT / ".local/build/core"
    ffbuild = ROOT / ".local/build/dependencies/macos-arm64/macos-arm64/ffmpeg"
    locked = ROOT / ".local/src/locked/ffmpeg-9.0.2"
    source = Path(__file__).with_suffix(".c")
    fixture = ROOT / ".local/build/bs4k8k-feasibility/video/4k-main10-reorder.mov"
    replacement = fixture.with_name("storage-pps-main10-reorder.mov")
    objects = sorted(p for p in (ffbuild / "libavcodec").rglob("*.o") if p.name != "videotoolbox.o")
    if not objects or not (ffbuild / "config.h").is_file():
        raise RuntimeError("managed macOS dependency build objects are required")
    for file in (fixture, replacement):
        if not file.is_file():
            raise RuntimeError("generate owned codec and storage fixtures with video_probe.py first")
    build.mkdir(parents=True, exist_ok=True)
    report = ROOT / ".local/reports/bs4k8k-feasibility/video"
    report.mkdir(parents=True, exist_ok=True)
    archive = build / "video-storage-probe-codec.a"
    binary = build / "video-storage-probe"
    suffix = "-" + args.vt_control if args.vt_control else ""
    log = report / ("video-storage-probe" + suffix + ".log")
    record = {"prefix_manifest_sha256": manifest, "source_sha256": digest(source),
              "runner_sha256": digest(Path(__file__)), "config_sha256": digest(ffbuild / "config.h"),
              "objects": {str(p.relative_to(ROOT)): digest(p) for p in objects},
              "included_videotoolbox_sha256": digest(locked / "libavcodec/videotoolbox.c"),
              "fixtures": {str(p.relative_to(ROOT)): digest(p) for p in (fixture, replacement)},
              "commands": [], "pass": False}
    def run(command):
        record["commands"].append([str(v) for v in command])
        with log.open("a") as stream:
            subprocess.run(command, cwd=ROOT, stdout=stream, stderr=subprocess.STDOUT,
                           check=True, timeout=60)
    log.write_text("")
    archive.unlink(missing_ok=True)
    try:
        run(["xcrun", "ar", "qc", str(archive), *map(str, objects)])
        run(["xcrun", "ar", "s", str(archive)])
        record["archive_sha256"] = digest(archive)
        run(["xcrun", "clang", "-std=c17", "-g", "-fsanitize=address", "-DHAVE_AV_CONFIG_H",
             f"-I{ffbuild}", f"-I{locked}", str(source), str(archive), f"-L{prefix / 'lib'}",
             f"-Wl,-rpath,{prefix / 'lib'}", "-lavformat", "-lavcodec", "-lavutil", "-lswscale", "-lswresample",
             "-framework", "VideoToolbox", "-framework", "CoreMedia", "-framework", "CoreVideo",
             "-framework", "CoreFoundation", "-framework", "IOSurface", "-o", str(binary)])
        record["binary_sha256"] = digest(binary)
        run([str(binary), str(fixture), str(replacement)] + ([args.vt_control] if args.vt_control else []))
        if verify_prefix(prefix, "macos-arm64") != manifest:
            raise RuntimeError("dependency artifacts changed during the probe")
        record["pass"] = True
        return 0
    finally:
        archive.unlink(missing_ok=True)
        (report / ("video-storage-probe" + suffix + ".json")).write_text(json.dumps(record, indent=2) + "\n")


if __name__ == "__main__":
    sys.exit(main())
