#!/usr/bin/env python3
"""Assertions on decoded outputs, never a claim about a missing fixture."""
import argparse
import json
from pathlib import Path


def check_result(result, expected=None):
    expected = expected or {}
    assert result.get("video_frames", 0) > 0, "no decoded video frames"
    assert result.get("audio_samples", 0) > 0, "no decoded audio samples"
    assert result.get("video_codec") in ("mpeg2video", "h264"), "unsupported video codec"
    assert result.get("audio_codec") == "aac", "expected AAC"
    assert result.get("decode_path") in ("software", "videotoolbox"), "unobserved decode path"
    assert result.get("audio_layout"), "missing audio layout"
    for key in ("video_codec", "audio_channels", "audio_layout", "decode_path"):
        if key in expected:
            assert result.get(key) == expected[key], f"unexpected {key}"
    if expected.get("dual_mono"):
        assert result.get("dual_mono_supported") is True, "dual mono API not available"
        assert result.get("dual_mono_selection_verified") is True, "main/sub signals not verified"


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("result", type=Path)
    args = parser.parse_args()
    check_result(json.loads(args.result.read_text()))
