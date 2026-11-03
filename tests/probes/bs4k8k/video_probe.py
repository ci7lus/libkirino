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


def generate_codec_fixtures(storage=False):
    BUILD.mkdir(parents=True, exist_ok=True)
    REPORT.mkdir(parents=True, exist_ok=True)
    ffmpeg, ffprobe = shutil.which("ffmpeg"), shutil.which("ffprobe")
    if not ffmpeg or not ffprobe:
        raise RuntimeError("external FFmpeg fixture tools are required")
    record = {"head": subprocess.check_output(["git", "rev-parse", "HEAD"], text=True).strip(),
              "runner_sha256": sha256(Path(__file__)), "commands": [], "artifacts": {}}
    record["ffmpeg_version"] = subprocess.check_output([ffmpeg, "-version"], text=True).splitlines()[0]
    cases = (("4k", 3840, 2160, "5.1"), ("8k", 7680, 4320, "6.1"))
    if storage:
        cases = (("storage-oversize", 8192, 64, "6.1"), ("storage-profile", 128, 64, "6.1"),
                 ("storage-pps", 3840, 2160, "5.1"))
    for label, width, height, level in cases:
        for depth in ((10,) if storage else (8, 10)):
            pixel_format = "yuv444p10le" if label == "storage-profile" else f"yuv420p{10 if depth == 10 else ''}{'le' if depth == 10 else ''}"
            profile = "main444-10" if label == "storage-profile" else "main10" if depth == 10 else "main"
            fixture = BUILD / f"{label}-main{depth}-reorder.mov"
            encoded = BUILD / f"{label}-main{depth}-encoded.mov"
            command = [ffmpeg, "-hide_banner", "-loglevel", "error", "-f", "lavfi", "-i",
                f"color=c=gray:s={width}x{height}:r=60000/1001", "-vf", f"format={pixel_format}",
                "-frames:v", "3", "-c:v", "libx265", "-preset", "ultrafast", "-profile:v", profile,
                "-x265-params", f"level-idc={level}:high-tier=0:pools=1:frame-threads=1:wpp=0:keyint=3:min-keyint=3:scenecut=0:bframes=2:b-adapt=0:ref=2:log-level=error" + (":cbqpoffs=1" if label == "storage-pps" else ""),
                "-color_primaries", "bt2020", "-color_trc", "arib-std-b67" if depth == 10 else "bt709",
                "-colorspace", "bt2020nc", "-color_range", "tv", "-chroma_sample_location", "left", "-tag:v", "hvc1", "-y", str(encoded)]
            result = subprocess.run(command, capture_output=True, timeout=60)
            record["commands"].append({"argv": command, "exit": result.returncode})
            if result.returncode:
                raise RuntimeError(result.stderr.decode())
            metadata_command = [ffmpeg, "-hide_banner", "-loglevel", "error", "-i", str(encoded),
                "-map", "0:v:0", "-c", "copy", "-bsf:v",
                f"hevc_metadata=colour_primaries=9:transfer_characteristics={18 if depth == 10 else 1}:matrix_coefficients=9:video_full_range_flag=0",
                "-tag:v", "hvc1", "-y", str(fixture)]
            metadata_result = subprocess.run(metadata_command, capture_output=True, timeout=60)
            record["commands"].append({"argv": metadata_command, "exit": metadata_result.returncode})
            if metadata_result.returncode:
                raise RuntimeError(metadata_result.stderr.decode())
            metadata = json.loads(subprocess.check_output([ffprobe, "-v", "error", "-show_streams", "-show_frames", "-of", "json", str(fixture)]))
            trace = subprocess.run([ffmpeg, "-hide_banner", "-loglevel", "trace", "-i", str(fixture), "-c", "copy", "-bsf:v", "trace_headers", "-f", "null", "-"], capture_output=True, timeout=60)
            trace_path = REPORT / f"{fixture.stem}-headers.log"
            trace_path.write_bytes(trace.stderr)
            tier = [line for line in trace.stderr.decode().splitlines() if "general_tier_flag" in line]
            if trace.returncode or not tier or any(not line.endswith("= 0") for line in tier):
                raise RuntimeError("generated fixture is not Main tier")
            if len(metadata["frames"]) != 3 or not any(f["pict_type"] == "B" for f in metadata["frames"]):
                raise RuntimeError("generated fixture must exercise reordered output")
            stream = metadata["streams"][0]
            if stream.get("color_primaries") != "bt2020" or stream.get("color_transfer") != ("arib-std-b67" if depth == 10 else "bt709"):
                raise RuntimeError("generated fixture metadata was not encoded in the stream")
            record["artifacts"][str(encoded.relative_to(ROOT))] = {"sha256": sha256(encoded), "bytes": encoded.stat().st_size,
                "control": "external encoder missing primaries/transfer"}
            record["artifacts"][str(fixture.relative_to(ROOT))] = {"sha256": sha256(fixture), "bytes": fixture.stat().st_size,
                "profile": metadata["streams"][0]["profile"], "tier": "Main", "depth": depth,
                "header_trace_sha256": sha256(trace_path), "frames": metadata["frames"]}
    (REPORT / ("storage-codec-fixtures.json" if storage else "public-codec-fixtures.json")).write_text(json.dumps(record, indent=2) + "\n")


def generate_worker_transition():
    BUILD.mkdir(parents=True, exist_ok=True)
    REPORT.mkdir(parents=True, exist_ok=True)
    ffmpeg, ffprobe = shutil.which("ffmpeg"), shutil.which("ffprobe")
    if not ffmpeg or not ffprobe:
        raise RuntimeError("external FFmpeg fixture tools are required")
    record = {"runner_sha256": sha256(Path(__file__)), "commands": [], "artifacts": {}}

    def encode(name, size, interlaced):
        path = BUILD / f"worker-{name}.m2v"
        command = [ffmpeg, "-hide_banner", "-loglevel", "error", "-f", "lavfi", "-i",
            f"color=c=gray:s={size}:r=25", "-vf", "setfield=tff" if interlaced else "setfield=prog",
            "-frames:v", "6", "-c:v", "mpeg2video", "-g", "6", "-bf", "0", "-q:v", "5"]
        command += ["-flags", "+low_delay+ilme+ildct" if interlaced else "+low_delay"]
        command += ["-f", "mpeg2video", "-y", str(path)]
        result = subprocess.run(command, capture_output=True, timeout=60)
        record["commands"].append({"argv": command, "exit": result.returncode})
        if result.returncode:
            raise RuntimeError(result.stderr.decode())
        return path

    def mux(name, parts, expected):
        joined = BUILD / f"worker-{name}.m2v"
        joined.write_bytes(b"\x00\x00\x01\xb7".join(path.read_bytes() for path in parts))
        target = ROOT / f".local/fixtures/{name}.ts"
        command = [ffmpeg, "-hide_banner", "-loglevel", "error", "-fflags", "+genpts", "-r", "25", "-i", str(joined),
            "-f", "lavfi", "-i", "sine=frequency=440:sample_rate=48000", "-map", "0:v", "-map", "1:a",
            "-c:v", "copy", "-bsf:v", "setts=pts=N:dts=N:duration=1",
            "-c:a", "aac", "-t", str(0.04 * len(expected)), "-muxdelay", "0", "-f", "mpegts", "-y", str(target)]
        result = subprocess.run(command, capture_output=True, timeout=60)
        record["commands"].append({"argv": command, "exit": result.returncode})
        if result.returncode:
            raise RuntimeError(result.stderr.decode())
        metadata = json.loads(subprocess.check_output([ffprobe, "-v", "error", "-select_streams", "v", "-show_frames", "-of", "json", str(target)]))
        frames = metadata["frames"]
        if [(f["width"], f["height"], f["interlaced_frame"]) for f in frames] != expected:
            raise RuntimeError(f"{name} fixture frames do not match {expected}")
        for path in [joined, target]:
            record["artifacts"][str(path.relative_to(ROOT))] = {"sha256": sha256(path), "bytes": path.stat().st_size}
        record[name] = frames

    fields = encode("fields", "320x240", True)
    progressive = encode("progressive", "3840x2160", False)
    small = encode("progressive-fields-size", "320x240", False)
    for path in (fields, progressive, small):
        record["artifacts"][str(path.relative_to(ROOT))] = {"sha256": sha256(path), "bytes": path.stat().st_size}
    # Six interlaced 320x240 inputs, then six progressive 4K inputs.
    mux("t06-progressive-transition", [fields, progressive], [(320, 240, 1)] * 6 + [(3840, 2160, 0)] * 6)
    # Progressive pictures inside an interlaced programme of the same size.
    mux("t07-progressive-in-interlaced", [fields, small, fields],
        [(320, 240, 1)] * 6 + [(320, 240, 0)] * 6 + [(320, 240, 1)] * 6)
    (REPORT / "worker-transition.json").write_text(json.dumps(record, indent=2) + "\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--label", choices=("restricted", "service"))
    parser.add_argument("--generate-codec-fixtures", action="store_true")
    parser.add_argument("--generate-worker-transition", action="store_true")
    parser.add_argument("--generate-storage-fixtures", action="store_true")
    args = parser.parse_args()
    if args.generate_codec_fixtures:
        generate_codec_fixtures()
        return 0
    if args.generate_storage_fixtures:
        generate_codec_fixtures(storage=True)
        return 0
    if args.generate_worker_transition:
        generate_worker_transition()
        return 0
    if args.label is None:
        parser.error("--label is required for the platform probe")
    BUILD.mkdir(parents=True, exist_ok=True)
    REPORT.mkdir(parents=True, exist_ok=True)
    commands = []
    manifest = {"label": args.label, "source_sha256": sha256(SOURCE),
                "surface_helper_sha256": sha256(SOURCE.with_name("video_surface_evidence.hpp")),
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
