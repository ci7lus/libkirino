#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
import argparse
import json
from pathlib import Path
import shutil
import subprocess
from generate_apple_fixtures import checksum


def synthetic(probe, directory):
    encoder = shutil.which("ffmpeg")
    if not encoder:
        raise RuntimeError("UNPERFORMED: synthetic fixture encoder is unavailable")
    directory.mkdir(parents=True, exist_ok=True)
    segments = []
    for name, pid, version, offset in [("old", 0x200, 0, 0), ("new", 0x100, 1, 2), ("reuse", 0x200, 2, 4)]:
        target = directory / f"{name}.ts"
        command = [encoder, "-v", "error", "-nostdin", "-y", "-f", "lavfi", "-i",
                   "testsrc2=size=320x240:rate=30", "-t", "1", "-c:v", "mpeg2video",
                   "-q:v", "5", "-g", "12", "-streamid", f"0:{pid}",
                   "-mpegts_service_id", "1", "-tables_version", str(version),
                   "-output_ts_offset", str(offset), "-muxdelay", "0", "-f", "mpegts", str(target)]
        subprocess.run(command, check=True, timeout=30)
        segments.append(target.read_bytes())
    packets = [segments[1][start:start + 188] for start in range(0, len(segments[1]), 188)]
    late = b"".join(segments[0][start:start + 188] for start in range(0, len(segments[0]), 188)
                    if ((segments[0][start + 1] & 31) << 8) | segments[0][start + 2] == 0x200)
    joined = directory / "late-and-reuse.ts"
    joined.write_bytes(segments[0] + b"".join(packets[:len(packets) // 2]) + late +
                       b"".join(packets[len(packets) // 2:]) + segments[2])
    result = subprocess.run([str(probe.resolve()), "--transport", str(joined)], check=True,
                            capture_output=True, text=True, timeout=30)
    (directory / "transport.json").write_text(result.stdout)
    (directory / "transport.log").write_text(result.stderr)
    report = json.loads(result.stdout)
    assert report["reuse_index"] > report["old_index"] >= 0, report
    assert report["late_bytes"] > 0, report
    assert report["unrelated_packets"] == 30, report
    assert report["tail_packets"] > 0, report
    for field in ["no_io", "idempotent", "cancelled", "seek_resumed", "limit_rejected"]:
        assert report[field], (field, report)
    print("PASS: explicit late ingress is counted, fresh PMT reuses PID through a new stream, seek resumes, cancellation and limits are enforced")
    repeated = bytearray()
    for incarnation in range(300):
        data = bytearray(segments[incarnation % 2])
        for start in range(0, len(data), 188):
            packet = data[start:start + 188]
            if not packet[1] & 0x40:
                continue
            offset = 4 + (1 + packet[4] if packet[3] & 0x20 else 0)
            offset += packet[offset] + 1
            if packet[offset] != 2:
                continue
            length = 3 + ((packet[offset + 1] & 15) << 8) + packet[offset + 2]
            section = packet[offset:offset + length - 4]
            section[5] = 0xc1 | ((incarnation & 31) << 1)
            packet[offset:offset + length] = section + checksum(section, 32, 0x04c11db7, 0xffffffff)
            data[start:start + 188] = packet
        if incarnation == 1:
            middle = (len(data) // 188 // 2) * 188
            data = data[:middle] + late + data[middle:]
        repeated += data
    repeat_path = directory / "repeated-retirement.ts"
    repeat_path.write_bytes(repeated)
    for mode, maximum in [("recycle", 2), ("recycle-delayed", 4)]:
        result = subprocess.run([str(probe.resolve()), f"--{mode}", str(repeat_path)], check=True,
                                capture_output=True, text=True, timeout=60)
        (directory / f"{mode}.json").write_text(result.stdout)
        (directory / f"{mode}.log").write_text(result.stderr)
        report = json.loads(result.stdout)
        assert report["transitions"] == 299 and report["source_eof"], report
        assert report["max_streams"] <= maximum, report
        assert report["no_io"] and report["rejects_open_forget"] and report["idempotent_forget"], report
        assert report["late_bytes"] > 0, report
    print("PASS: 299 repeated retirements with immediate and delayed forgetting reach EOF with bounded slots and preserve aggregate late diagnostics")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("report", nargs="?")
    parser.add_argument("--reference")
    parser.add_argument("--probe", type=Path)
    parser.add_argument("--synthetic-dir", type=Path)
    parser.add_argument("--old-pid", type=lambda value: int(value, 0), action="append", default=[])
    parser.add_argument("--max-retained-bytes", type=int, default=16 * 1024 * 1024)
    arguments = parser.parse_args()
    if arguments.synthetic_dir:
        if not arguments.probe:
            parser.error("--synthetic-dir requires --probe")
        synthetic(arguments.probe, arguments.synthetic_dir)
    if not arguments.report:
        return
    if not arguments.old_pid:
        parser.error("a reference report comparison requires at least one --old-pid")
    with open(arguments.report) as handle:
        report = json.load(handle)
    streams = {stream["pid"]: stream for stream in report["streams"]}
    for pid in arguments.old_pid:
        old = streams[pid]
        assert old["boundary_frames"] == old["frames"], (
            "old frames reached only after boundary", pid, old["boundary_frames"], old["frames"]
        )
        assert old["boundary_samples"] == old["samples"], pid
        assert old["end_packet"] == report["boundary_packet"], old
    assert report["no_io"] and report["idempotent"], report
    assert report["retained_peak"] <= arguments.max_retained_bytes, report["retained_peak"]
    if arguments.reference:
        with open(arguments.reference) as handle:
            reference = json.load(handle)
        expected = {stream["pid"]: stream for stream in reference["streams"]}
        assert streams.keys() == expected.keys(), (streams.keys(), expected.keys())
        for pid, stream in streams.items():
            assert stream["pts"] == expected[pid]["pts"], (pid, stream["pts"][-6:], expected[pid]["pts"][-6:])
            assert stream["samples"] == expected[pid]["samples"], pid
            assert stream["pcm_sha256"] == expected[pid]["pcm_sha256"], ("PCM hash", pid)
    print("PASS: requested old streams finish before new media; all reference PTS, sample totals and PCM hashes match")


if __name__ == "__main__":
    main()
