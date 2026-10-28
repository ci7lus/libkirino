#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Replay bounded native HEVC Main10 HLG surface evidence on macOS.

Run with access to VideoToolbox services. No window or capture is requested.
Homebrew/system FFmpeg is only an external synthetic fixture generator.
"""
import argparse
import hashlib
import json
from pathlib import Path
import platform
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[3]
BUILD = ROOT / ".local/build/bs4k8k-feasibility/video"
REPORT = ROOT / ".local/reports/bs4k8k-feasibility/video"
SOURCE = Path(__file__).with_suffix(".mm")


def sha256(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--label", choices=("restricted", "service"), required=True)
    args = parser.parse_args()
    BUILD.mkdir(parents=True, exist_ok=True)
    REPORT.mkdir(parents=True, exist_ok=True)
    commands = []
    manifest = {"label": args.label, "source_sha256": sha256(SOURCE),
                "runner_sha256": sha256(Path(__file__)), "os": platform.platform(),
                "commands": commands, "artifacts": {}, "results": {}}
    manifest_path = REPORT / f"{args.label}-manifest.json"

    def run(name, command, expected=0):
        try:
            result = subprocess.run(command, cwd=ROOT, capture_output=True, timeout=60)
        except subprocess.TimeoutExpired as error:
            (REPORT / f"{name}.stdout").write_bytes(error.stdout or b"")
            (REPORT / f"{name}.stderr").write_bytes(error.stderr or b"")
            commands.append({"name": name, "argv": command, "timeout_seconds": 60})
            raise RuntimeError(f"{name} exceeded 60 seconds") from error
        (REPORT / f"{name}.stdout").write_bytes(result.stdout)
        (REPORT / f"{name}.stderr").write_bytes(result.stderr)
        commands.append({"name": name, "argv": command, "exit": result.returncode})
        if result.returncode != expected:
            raise RuntimeError(f"{name} exit {result.returncode}, expected {expected}")
        return result.stdout

    try:
        ffmpeg = shutil.which("ffmpeg")
        ffprobe = shutil.which("ffprobe")
        if not ffmpeg or not ffprobe:
            raise RuntimeError("ffmpeg and ffprobe with hevc_videotoolbox are required")
        manifest["ffmpeg_version"] = run(f"{args.label}-ffmpeg-version", [ffmpeg, "-version"]).decode().splitlines()[0]
        manifest["head"] = run(f"{args.label}-head", ["git", "rev-parse", "HEAD"]).decode().strip()
        compile_command = ["xcrun", "clang++", "-std=c++20", "-fobjc-arc", "-O1", str(SOURCE), "-o", str(BUILD / "video_probe")]
        for framework in ("AVFoundation", "Foundation", "CoreMedia", "CoreVideo", "VideoToolbox", "Metal", "IOSurface"):
            compile_command += ["-framework", framework]
        run(f"{args.label}-build", compile_command)
        for label, width, height, bitrate in (("4k", 3840, 2160, "12M"), ("8k", 7680, 4320, "32M")):
            original = BUILD / f"{label}-vt.mov"
            fixture = BUILD / f"{label}-hlg.mov"
            run(f"{label}-encode-{args.label}", [ffmpeg, "-hide_banner", "-loglevel", "info", "-f", "lavfi", "-i",
                f"color=c=gray:s={width}x{height}:r=60000/1001", "-vf", "format=p010le", "-frames:v", "3",
                "-c:v", "hevc_videotoolbox", "-profile:v", "main10", "-allow_sw", "0", "-b:v", bitrate,
                "-color_primaries", "bt2020", "-color_trc", "arib-std-b67", "-colorspace", "bt2020nc",
                "-color_range", "tv", "-chroma_sample_location", "left", "-tag:v", "hvc1", "-y", str(original)])
            run(f"{label}-metadata-{args.label}", [ffmpeg, "-hide_banner", "-loglevel", "info", "-i", str(original),
                "-map", "0:v:0", "-c", "copy", "-bsf:v",
                "hevc_metadata=colour_primaries=9:transfer_characteristics=18:matrix_coefficients=9:video_full_range_flag=0",
                "-tag:v", "hvc1", "-color_primaries", "bt2020", "-color_trc", "arib-std-b67", "-colorspace", "bt2020nc", "-y", str(fixture)])
            metadata = json.loads(run(f"{label}-input-{args.label}", [ffprobe, "-v", "error", "-show_streams", "-show_frames", "-of", "json", str(fixture)]))
            stream = metadata["streams"][0]
            required = {"codec_name": "hevc", "profile": "Main 10", "width": width, "height": height,
                        "pix_fmt": "yuv420p10le", "field_order": "progressive", "color_range": "tv",
                        "color_primaries": "bt2020", "color_transfer": "arib-std-b67", "color_space": "bt2020nc",
                        "nb_frames": "3", "chroma_location": "left"}
            for key, expected in required.items():
                if stream.get(key) != expected:
                    raise RuntimeError(f"{label} input {key} {stream.get(key)!r}, expected {expected!r}")
            if len(metadata["frames"]) != 3 or any(frame.get("interlaced_frame") for frame in metadata["frames"]):
                raise RuntimeError(f"{label} input must contain three progressive frames")
            records = [json.loads(line) for line in run(f"{label}-decode-{args.label}", [str(BUILD / "video_probe"), str(fixture), str(width), str(height), "3"]).splitlines()]
            summary = next(record for record in records if record["stage"] == "summary")
            if not summary["pass_decode_surface_metal"] or summary["received"] != 3 or summary["gpu_readbacks"] != 3:
                raise RuntimeError(f"{label} native decode/surface/Metal contract failed")
            enqueue = next(record for record in records if record["stage"] == "enqueue_clock")
            if enqueue["enqueued"] < 1 or not enqueue["clock_advanced"] or enqueue["renderer_error"]:
                raise RuntimeError(f"{label} headless enqueue/clock failed")
            manifest["results"][label] = {"input_verified": required, "decode": summary, "enqueue_clock": enqueue}
            for artifact in (original, fixture):
                manifest["artifacts"][str(artifact.relative_to(ROOT))] = {"sha256": sha256(artifact), "bytes": artifact.stat().st_size}
        negative = [json.loads(line) for line in run(f"4k-missing-hlg-negative-{args.label}",
                    [str(BUILD / "video_probe"), str(BUILD / "4k-vt.mov"), "3840", "2160", "3"], expected=1).splitlines()]
        negative_summary = next(record for record in negative if record["stage"] == "summary")
        if negative_summary["pass_decode_surface_metal"] or negative_summary["valid_surfaces"] != 0:
            raise RuntimeError("Missing HLG negative control was not rejected")
        manifest["negative_control"] = negative_summary
        manifest["artifacts"][str((BUILD / "video_probe").relative_to(ROOT))] = {"sha256": sha256(BUILD / "video_probe")}
        manifest["pass"] = True
        return 0
    except (RuntimeError, KeyError, ValueError, StopIteration, OSError) as error:
        manifest["pass"] = False
        manifest["error"] = str(error)
        print(error, file=sys.stderr)
        return 1
    finally:
        manifest_path.write_text(json.dumps(manifest, indent=2) + "\n")
        print(manifest_path.relative_to(ROOT))


if __name__ == "__main__":
    sys.exit(main())
