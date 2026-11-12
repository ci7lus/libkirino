#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
import re
import subprocess
import sys
import tempfile
from pathlib import Path

FFMPEG = ["ffmpeg", "-nostdin", "-hide_banner", "-loglevel", "error"]


def encode_avc(size, sps_id):
    return subprocess.check_output([
        *FFMPEG,
        "-f", "lavfi", "-i", f"testsrc2=size={size}:rate=25",
        "-frames:v", "12", "-c:v", "libx264", "-threads:v", "1",
        "-x264-params", f"sps-id={sps_id}:bframes=0", "-f", "h264", "-",
    ])


def encode_hevc(chroma_qp_offset):
    return subprocess.check_output([
        *FFMPEG,
        "-f", "lavfi", "-i", "testsrc2=size=160x96:rate=25",
        "-frames:v", "6", "-pix_fmt", "yuv420p10le", "-c:v", "libx265",
        "-x265-params", "pools=1:frame-threads=1:log-level=error:keyint=6:bframes=0:"
        f"repeat-headers=1:cbqpoffs={chroma_qp_offset}", "-f", "hevc", "-",
    ])


def parameter_sets(video):
    markers = list(re.finditer(rb"\x00\x00\x00?\x01", video))
    return b"".join(
        video[start.start():end.start()]
        for start, end in zip(markers, markers[1:])
        if video[start.end()] & 31 in (7, 8)
    )


def transport_segment(codec, size, clock_offset, duration="0.48", mux_options=()):
    if codec == "mpeg2":
        field_order = "tff" if size == "160x96" else "bff"
        encoder = ["-c:v", "mpeg2video", "-threads:v", "1", "-flags", "+ilme+ildct",
                   "-vf", f"setfield={field_order}"]
    elif codec == "avc":
        encoder = ["-c:v", "libx264", "-threads:v", "1", "-x264-params", "scenecut=0:open-gop=0"]
    else:
        encoder = ["-c:v", "libx265", "-pix_fmt", "yuv420p10le", "-x265-params",
                   "pools=1:frame-threads=1:log-level=error:scenecut=0:open-gop=0:"
                   "colorprim=bt2020:transfer=arib-std-b67:colormatrix=bt2020nc"]
    return subprocess.check_output([
        *FFMPEG, "-f", "lavfi", "-i", f"testsrc2=size={size}:rate=25:duration={duration}",
        "-f", "lavfi", "-i", f"sine=frequency=880:sample_rate=48000:duration={duration}",
        *encoder, "-g", "6", "-bf", "0", "-c:a", "aac", "-profile:a", "aac_low", "-ac", "2",
        "-map", "0:v:0", "-map", "1:a:0", "-muxdelay", "0",
        "-output_ts_offset", clock_offset, *mux_options, "-f", "mpegts", "-",
    ])


def join_segments(first, second):
    # Preserve packet counters across the independently muxed segments.
    data = bytearray(first + second)
    counters = {}
    assert len(data) % 188 == 0
    for offset in range(0, len(data), 188):
        assert data[offset] == 0x47
        pid = ((data[offset + 1] & 31) << 8) | data[offset + 2]
        header = data[offset + 3]
        counter = counters.get(pid, -1) + bool(header & 0x10)
        counters[pid] = counter
        data[offset + 3] = (header & 0xf0) | (counter & 15)
    return data


def drop_video_pes_fragment(data):
    data = bytearray(data)
    pes = 0
    for offset in range(0, len(data), 188):
        packet = data[offset:offset + 188]
        if (packet[1] & 31, packet[2]) != (1, 0):
            continue
        if packet[1] & 0x40:
            pes += 1
        elif pes == 8 and packet[3] & 0x10:
            data[offset:offset + 188] = bytes((0x47, 0x1f, 0xff, 0x10)) + bytes([0xff]) * 184
            return data
    raise ValueError("no continuation packet in the second picture of the middle GOP")


def adts_sbr_transport(kind, output):
    parametric_stereo = kind == "adts-he-aac-v2"
    mono = kind == "adts-he-aac-mono"
    with tempfile.TemporaryDirectory(prefix="kirino-adts-") as directory:
        tone = Path(directory) / "tone.wav"
        audio = Path(directory) / "audio.aac"
        subprocess.run([
            *FFMPEG, "-f", "lavfi", "-i",
            "aevalsrc=0.16*sin(2*PI*440*t)|0.12*sin(2*PI*1030*t):s=48000:d=10",
            "-c:a", "pcm_s16le", tone,
        ], check=True)
        subprocess.run([
            *FFMPEG, "-i", tone, "-ac", "1" if mono else "2", "-c:a", "aac_at",
            "-profile:a", "28" if parametric_stereo else "4",
            "-b:a", "24000" if parametric_stereo else "32000", "-f", "adts", audio,
        ], check=True)
        with audio.open("rb") as file:
            header = file.read(7)
        if (len(header) != 7 or header[0] != 0xFF or header[1] & 0xF6 != 0xF0 or
                header[2] >> 6 != 1 or (header[2] >> 2) & 15 != 6 or
                ((header[2] & 1) << 2 | header[3] >> 6) != (1 if mono or parametric_stereo else 2)):
            raise ValueError("expected an AAC-LC 24 kHz ADTS core")
        subprocess.run([
            *FFMPEG, "-f", "lavfi", "-i", "testsrc2=size=160x96:rate=25:duration=10",
            "-i", audio, "-map", "0:v", "-map", "1:a",
            "-c:v", "mpeg2video", "-threads:v", "1", "-g", "12", "-bf", "2",
            "-flags", "+cgop", "-sc_threshold", "1000000000", "-c:a", "copy",
            "-muxdelay", "0", "-f", "mpegts", "-y", output,
        ], check=True)


kind, output = sys.argv[1:]
if kind in ("adts-he-aac", "adts-he-aac-mono", "adts-he-aac-v2"):
    adts_sbr_transport(kind, output)
    sys.exit(0)

if kind == "mpeg2-pid-change":
    first = transport_segment("mpeg2", "160x96", "2.0")
    second = transport_segment("mpeg2", "192x112", "2.704", mux_options=(
        "-streamid", "0:0x200", "-streamid", "1:0x210", "-tables_version", "1",
    ))
    Path(output).write_bytes(join_segments(first, second))
    sys.exit(0)

if kind in ("mpeg2-change", "avc-change", "hevc-change", "avc-loss", "hevc-loss", "avc-reset"):
    codec, case = kind.split("-")
    if case == "loss":
        data = drop_video_pes_fragment(transport_segment(codec, "160x96", "2.0", "0.72"))
    else:
        size, offset = ("192x112", "2.512") if case == "change" else ("160x96", "0.0")
        data = join_segments(transport_segment(codec, "160x96", "2.0"),
                             transport_segment(codec, size, offset))
    Path(output).write_bytes(data)
    sys.exit(0)

if kind == "avc-active-sets":
    codec = "h264"
    video = parameter_sets(encode_avc("128x72", 0)) + encode_avc("160x96", 1)
elif kind == "hevc-pps":
    codec = "hevc"
    video = encode_hevc(0) + encode_hevc(1)
else:
    raise ValueError(f"unknown fixture: {kind}")
subprocess.run([
    *FFMPEG, "-r", "25", "-f", codec, "-i", "-",
    "-f", "lavfi", "-i", "sine=frequency=880:sample_rate=48000:duration=0.48",
    "-c:v", "copy", "-c:a", "aac", "-profile:a", "aac_low", "-ac", "2",
    "-muxdelay", "0", "-f", "mpegts", "-y", output,
], input=video, check=True)
