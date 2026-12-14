#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Compile an isolated test-injected FFmpeg filter object and run its graph harness."""

from __future__ import annotations

import hashlib
import json
import argparse
import os
from pathlib import Path
import platform
import re
import shlex
import subprocess
import sys

from apple_consumer import verify_prefix

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "dependencies/tests/yadif_native_errors.c"
BACKING_HEADER = ROOT / "dependencies/tests/yadif_test_backing.h"
AUTORELEASE_SOURCE = ROOT / "dependencies/tests/yadif_autorelease.m"
SHIPPING_SOURCE = ROOT / "dependencies/tests/yadif_shipping_surface.c"
LOG_LINES: list[str] = []


def sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def generated_metadata_hashes(build: Path) -> dict[str, str]:
    paths = sorted(
        {
            path
            for pattern in ("libav*/*.version", "libav*/*.pc")
            for path in build.glob(pattern)
            if path.is_file()
        }
    )
    return {str(path): sha256(path) for path in paths}


def run(
    command: list[str], *, cwd: Path | None = None, env: dict[str, str] | None = None
) -> str:
    LOG_LINES.append(f"$ {shlex.join(command)}")
    process_env = os.environ.copy()
    if env:
        process_env.update(env)
    result = subprocess.run(
        command, cwd=cwd, env=process_env, text=True, capture_output=True, check=False
    )
    output = result.stdout + result.stderr
    if output:
        LOG_LINES.append(output.rstrip())
    if result.returncode:
        raise RuntimeError(
            f"command failed ({result.returncode}): {shlex.join(command)}\n{output[-5000:]}"
        )
    return output


def make_filter_compile_command(build: Path, test_object: Path) -> list[str]:
    output = run(
        [
            "make",
            "-C",
            str(build),
            "-n",
            "-W",
            "src/libavfilter/vf_yadif_videotoolbox.m",
            "libavfilter/vf_yadif_videotoolbox.o",
            "V=1",
        ]
    )
    expected_source = "src/libavfilter/vf_yadif_videotoolbox.m"
    for line in output.splitlines():
        if (
            "-c -o libavfilter/vf_yadif_videotoolbox.o " not in line
            or expected_source not in line
        ):
            continue
        command = shlex.split(line)
        # Confine the failure and pixel buffer hooks to the isolated filter.
        command[1:1] = [
            "-DKIRINO_YADIF_VIDEOTOOLBOX_TEST_INJECTION=1",
            "-include",
            str(BACKING_HEADER),
        ]
        for flag, replacement in (
            ("-o", test_object.relative_to(build).as_posix()),
            ("-MF", test_object.with_suffix(".d").relative_to(build).as_posix()),
            ("-MT", test_object.relative_to(build).as_posix()),
        ):
            index = command.index(flag)
            command[index + 1] = replacement
        return command
    raise RuntimeError("could not find FFmpeg's Metal filter compile command")


def filter_objects_with_test_replacement(build: Path, test_object: Path) -> list[Path]:
    output = run(
        [
            "make",
            "-C",
            str(build),
            "-n",
            "-W",
            "libavfilter/vf_yadif_videotoolbox.o",
            "libavfilter/libavfilter.12.dylib",
            "V=1",
        ]
    )
    marker = "libavfilter/libavfilter.12.dylib.objs"
    object_list = None
    for line in output.splitlines():
        if marker not in line or not line.startswith("echo libavfilter/"):
            continue
        words = shlex.split(line)
        stop = words.index(">")
        object_list = words[1:stop]
        break
    if object_list is None:
        raise RuntimeError("could not read the configured libavfilter object closure")

    replacement = test_object.relative_to(build).as_posix()
    original = "libavfilter/vf_yadif_videotoolbox.o"
    if original not in object_list:
        raise RuntimeError(
            "configured libavfilter object closure omits the Metal YADIF filter"
        )
    if not test_object.is_file():
        raise RuntimeError("test-injected Metal YADIF object was not compiled")
    return [
        build / (replacement if value == original else value) for value in object_list
    ]


def local_path(value: str) -> Path:
    path = Path(value)
    return path if path.is_absolute() else ROOT / path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", default=".local/prefix/macos-arm64")
    args = parser.parse_args()
    if platform.system() != "Darwin" or platform.machine() != "arm64":
        raise RuntimeError("native GPU tests require a macOS arm64 host")
    prefix = local_path(args.prefix).resolve()
    manifest = json.loads((prefix / "manifest.json").read_text())
    if manifest["identity"]["destination"] != "macos-arm64":
        print("SKIP native GPU tests require a macOS arm64 dependency build")
        raise SystemExit(77)
    # A shared prefix may point to another checkout's build. Never write there.
    build = (local_path(manifest["local_build_log"]).parent / "ffmpeg").resolve()
    if (
        not build.is_relative_to(ROOT / ".local/build")
        or not (build / "Makefile").is_file()
    ):
        print("SKIP native YADIF tests require a local FFmpeg build")
        raise SystemExit(77)
    verify_prefix(prefix, "macos-arm64")
    test_dir = build / "native-error-tests"
    test_dir.mkdir(exist_ok=True)
    test_object = build / "libavfilter/test-injection/vf_yadif_videotoolbox.o"
    test_object.parent.mkdir(exist_ok=True)
    production = [
        build / "libavfilter/vf_yadif_videotoolbox.o",
        prefix / "lib/libavfilter.dylib",
        prefix / "manifest.json",
        build / "libavfilter/metal/vf_yadif_videotoolbox.metallib.c",
        build / "libavfilter/metal/vf_yadif_videotoolbox.metallib.o",
    ]
    before = {str(p): sha256(p) for p in production}
    generated_before = generated_metadata_hashes(build)
    log = ROOT / ".local/reports/d3-native-errors.log"
    try:
        run(make_filter_compile_command(build, test_object), cwd=build)
        clang = run(["xcrun", "--sdk", "macosx", "--find", "clang"]).strip()
        sdk = manifest["identity"]["sdk"]
        base = [clang, "-arch", "arm64", "-isysroot", sdk, "-mmacosx-version-min=15.4"]
        includes = [
            "-I",
            str(prefix / "include"),
            "-I",
            str(build / "src"),
            "-I",
            str(build),
        ]
        harness = test_dir / "harness.o"
        wrapper = test_dir / "autorelease.o"
        run([*base, *includes, "-c", str(SOURCE), "-o", str(harness)])
        run([*base, "-c", str(AUTORELEASE_SOURCE), "-o", str(wrapper)])
        objects = filter_objects_with_test_replacement(build, test_object)
        frameworks = [
            "-framework",
            "Metal",
            "-framework",
            "VideoToolbox",
            "-framework",
            "CoreFoundation",
            "-framework",
            "CoreMedia",
            "-framework",
            "CoreVideo",
            "-framework",
            "CoreServices",
            "-framework",
            "Foundation",
        ]
        binary = test_dir / "native_errors"
        run(
            [
                *base,
                "-o",
                str(binary),
                str(harness),
                str(wrapper),
                *map(str, objects),
                "-L",
                str(prefix / "lib"),
                "-lavutil",
                "-pthread",
                "-lm",
                *frameworks,
                "-Wl,-rpath," + str(prefix / "lib"),
            ]
        )
        run([str(binary)], env={"NSZombieEnabled": "YES"})
        shipping = test_dir / "shipping_surface"
        run(
            [
                *base,
                *includes,
                str(SHIPPING_SOURCE),
                "-L",
                str(prefix / "lib"),
                "-lavfilter",
                "-lavutil",
                "-Wl,-rpath," + str(prefix / "lib"),
                "-o",
                str(shipping),
            ]
        )
        run([str(shipping)])
        metal = manifest["identity"]["metal"]
        metallib = manifest["identity"]["metallib"]
        air = test_dir / "coordinate-test.air"
        library = test_dir / "coordinate-test.metallib"
        shader = build / "src/libavfilter/metal/vf_yadif_videotoolbox.metal"
        run(
            [
                metal,
                "-target",
                manifest["identity"]["metal_target"],
                "-DKIRINO_YADIF_VIDEOTOOLBOX_TEST_INJECTION=1",
                "-c",
                str(shader),
                "-o",
                str(air),
            ]
        )
        run([metallib, str(air), "-o", str(library)])
        coordinate = test_dir / "coordinate_test"
        run(
            [
                *base,
                "-fobjc-arc",
                str(ROOT / "dependencies/tests/yadif_coordinates.m"),
                "-framework",
                "Metal",
                "-framework",
                "Foundation",
                "-o",
                str(coordinate),
            ]
        )
        embedded = (
            build / "libavfilter/metal/vf_yadif_videotoolbox.metallib.c"
        ).read_text()
        blob = bytes(int(x, 16) for x in re.findall(r"0x([0-9a-fA-F]{2})", embedded))
        length = re.search(r"metallib_len\s*=\s*(\d+)", embedded)
        if (
            not length
            or len(blob) != int(length[1]) + 1
            or blob[-1:] != b"\0"
            or not blob.startswith(b"MTLB")
        ):
            raise RuntimeError("invalid production Metal byte array")
        production_library = test_dir / "production.metallib"
        production_library.write_bytes(blob[: int(length[1])])
        run([str(coordinate), str(library), str(production_library)])
    finally:
        after = {str(p): sha256(p) for p in production}
        unchanged = before == after and generated_before == generated_metadata_hashes(
            build
        )
        LOG_LINES.append(
            "production object, prefix and generated metadata unchanged="
            + str(unchanged)
        )
        log.parent.mkdir(parents=True, exist_ok=True)
        log.write_text("\n".join(LOG_LINES) + "\n")
        if not unchanged:
            raise RuntimeError("native test changed production artifacts")
    print("PASS native YADIF errors, texture reuse, shipping options and GPU coordinates")


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as error:
        print("FAIL native YADIF:", error, file=sys.stderr)
        raise SystemExit(1)
