#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Writes an MPEG-2 TS with a commercial break and a JSON file of its silences.

180 s: 60 s of tone, six 15 s tones with a 1 s silence at each join, 30 s of
tone. The last segment also holds a 0.4 s silence off the 15 s grid. An existing
output made by the same script and options is left in place.
"""
import argparse
import hashlib
import json
import pathlib
import subprocess
import sys

PROGRAM_S = 60
SPOT_S = 15
SPOTS = 6
TAIL_S = 30
DURATION_S = PROGRAM_S + SPOT_S * SPOTS + TAIL_S
JOINS_S = [PROGRAM_S + SPOT_S * n for n in range(SPOTS + 1)]
SILENCE_S = 1.0
OFF_GRID_SILENCE_S = (170.0, 170.4)
PTS_PERIOD_TICKS = 1 << 33
SERVICE_ID = 1
VIDEO_PID = 0x100
AUDIO_PID = 0x101
SECOND_AUDIO_PID = 0x102
PMT_PID = 0x1000


def parse():
    p = argparse.ArgumentParser()
    p.add_argument("output", type=pathlib.Path)
    p.add_argument("--pts-offset", type=int, default=0, help="90 kHz ticks added to every timestamp")
    p.add_argument("--video-bitrate", type=int, default=1_000_000)
    p.add_argument("--m2ts", action="store_true", help="192-byte packets")
    p.add_argument("--stereo", action="store_true", help="different left and right signals for break notification")
    p.add_argument("--second-audio", action="store_true", help="add a tone-only audio PID")
    pattern = p.add_mutually_exclusive_group()
    pattern.add_argument("--scene", action="store_true", help="short silences with and without a video cut")
    pattern.add_argument("--terminal", action="store_true", help="a true 15 s boundary and a late 30 s candidate")
    pattern.add_argument("--short-spot", action="store_true", help="two 30 s spots followed by 10 s and 15 s spots")
    pattern.add_argument("--long-spot", action="store_true", help="a 60 s spot and a long final fade")
    return p.parse_args()


def tone_expression():
    # A silence is 1 s centered on each join; each segment has its own pitch.
    begin = JOINS_S[0] - SILENCE_S / 2
    end = JOINS_S[-1] + SILENCE_S / 2
    pitch = f"440+110*max(0,floor((t-{PROGRAM_S})/{SPOT_S})+1)"
    silent = f"between(t,{begin},{end})*lt(mod(t-{begin},{SPOT_S}),{SILENCE_S})"
    off_grid = f"between(t,{OFF_GRID_SILENCE_S[0]},{OFF_GRID_SILENCE_S[1]})"
    return f"0.25*sin(2*PI*({pitch})*t)*if({silent}+{off_grid},0,1)"


def run(command):
    subprocess.run(command, check=True, stdin=subprocess.DEVNULL)


def first_audio_packet(path):
    out = subprocess.check_output([
        "ffprobe", "-v", "error", "-show_packets", "-select_streams", "a:0",
        "-read_intervals", "%+#1", "-of", "json", str(path)],
        stdin=subprocess.DEVNULL)
    packet = json.loads(out)["packets"][0]
    return int(packet["pts"]), int(packet["pos"])


def to_m2ts(path):
    # A 4-byte timestamp field before each packet; demuxers read it as padding.
    data = path.read_bytes()
    out = bytearray(len(data) // 188 * 192)
    for n in range(len(data) // 188):
        out[n * 192 + 4:n * 192 + 192] = data[n * 188:n * 188 + 188]
    path.write_bytes(out)


def main():
    args = parse()
    source = pathlib.Path(__file__).read_bytes()
    stamp = hashlib.sha256(source).hexdigest()
    settings = {"pts_offset": args.pts_offset, "video_bitrate": args.video_bitrate,
                "m2ts": args.m2ts, "second_audio": args.second_audio, "stereo": args.stereo,
                "scene": args.scene, "terminal": args.terminal, "short_spot": args.short_spot,
                "long_spot": args.long_spot}
    meta = args.output.with_suffix(".json")
    if args.output.exists() and meta.exists():
        try:
            known = json.loads(meta.read_text())
        except json.JSONDecodeError:
            known = {}
        if known.get("script") == stamp and known.get("settings") == settings:
            return
    args.output.parent.mkdir(parents=True, exist_ok=True)
    temporary = args.output.with_name(args.output.name + ".partial")
    duration = 218 if args.scene else DURATION_S
    joins = [30, 60, 120, 150, 210] if args.scene else JOINS_S
    video = "smptebars" if args.scene else "testsrc2"
    if args.long_spot:
        duration = 300
        joins = [15, 75, 105, 120, 165, 195, 225, 254.25]
        halves = [0.5] * (len(joins) - 1) + [1.25]
    elif args.short_spot:
        duration = 140
        joins = [15, 45, 75, 85, 100]
        halves = [SILENCE_S / 2] * len(joins)
    elif args.terminal:
        duration = 110
        joins = [15, 30, 45.55]
        halves = [0.5, 0.25, 0.15]
    elif args.scene:
        halves = [0.5, 0.5, 0.1, 0.5, 0.1]
    custom_pattern = args.scene or args.terminal or args.short_spot or args.long_spot
    if custom_pattern:
        quiet = "+".join(f"between(t,{t - half},{t + half})"
                         for t, half in zip(joins, halves))
        tone = f"0.25*sin(2*PI*440*t)*if({quiet},0,1)"
    else:
        tone = tone_expression()
    right = tone.replace("sin(2*PI*", "sin(2*PI*1.17*") if args.stereo else tone
    filters = [f"aevalsrc='{tone}|{right}':s=48000:d={duration}[a]"]
    maps = ["-map", "0:v", "-map", "[a]"]
    if args.second_audio:
        filters.append(f"aevalsrc='0.25*sin(2*PI*1000*t)|0.25*sin(2*PI*1000*t)':s=48000:d={duration}[b]")
        maps += ["-map", "[b]"]
    mux_rate = int(args.video_bitrate * 1.1) + 1_000_000
    # Keep AAC packet sizes and PES grouping stable for byte-window tests;
    # FFmpeg 9.1 changed the default AAC coder from twoloop to nmr.
    command = ["ffmpeg", "-y", "-hide_banner", "-loglevel", "error",
               "-f", "lavfi", "-i", f"{video}=s=320x240:r=30000/1001:d={duration}",
               "-filter_complex", ";".join(filters), *maps,
               "-c:v", "mpeg2video", "-b:v", str(args.video_bitrate),
               "-maxrate", str(args.video_bitrate), "-bufsize", str(args.video_bitrate // 2),
               "-g", "60" if args.scene else "15",
               "-c:a", "aac", "-aac_coder", "twoloop", "-b:a", "192k",
               "-f", "mpegts", "-muxrate", str(mux_rate),
               "-mpegts_service_id", str(SERVICE_ID), "-mpegts_pmt_start_pid", str(PMT_PID),
               "-mpegts_start_pid", str(VIDEO_PID)]
    if args.pts_offset:
        command += ["-output_ts_offset", f"{args.pts_offset / 90000:.6f}"]
    if args.short_spot or args.long_spot:
        # Keep a PTS on each AAC frame even during a second of silence.
        command += ["-pes_payload_size", "1"]
    if args.scene:
        command += ["-vf", "drawbox=x=0:y=0:w=iw:h=ih/2:color=white:t=fill:enable='gte(t,210)'"]
    command.append(str(temporary))
    run(command)
    first_pts, first_pos = first_audio_packet(temporary)
    if args.m2ts:
        first_pos = first_pos // 188 * 192
        to_m2ts(temporary)
    temporary.rename(args.output)
    base_us = first_pts * 1_000_000 // 90000
    meta.write_text(json.dumps({
        "script": stamp,
        "settings": settings,
        "service_id": SERVICE_ID,
        "audio_pid": AUDIO_PID,
        "second_audio_pid": SECOND_AUDIO_PID if args.second_audio else None,
        "video_pid": VIDEO_PID,
        "pmt_pid": PMT_PID,
        "duration_s": duration,
        "packet_size": 192 if args.m2ts else 188,
        "size": args.output.stat().st_size,
        "first_audio_pts_ticks": first_pts,
        "first_audio_pos": first_pos,
        "silence_centers_us": [round(j * 1_000_000) + base_us for j in joins],
        "off_grid_silence_us": [] if custom_pattern else [
            int(v * 1_000_000) + base_us for v in OFF_GRID_SILENCE_S],
        "pts_period_ticks": PTS_PERIOD_TICKS,
    }, indent=1) + "\n")


if __name__ == "__main__":
    sys.exit(main())
