#!/usr/bin/env python3
"""Verify the checked-in ARIB additional-symbol table without network access."""

import hashlib
import re
import sys
from pathlib import Path


EXPECTED_TABLE_SHA256 = "9fae06e5959fbe5b6cab26c497a327943e669efa588197bdf797a65d4678003b"
EXPECTED_SOURCE_REVISION = "4617d4b7bd34abfcb042fecf2fface29fcd50f7b"
EXPECTED_SOURCE_SHA256 = "1d61a604615e77159586ba7f89570f05ef0ca8675d59f87a1d67eb7bee9ecd9b"
EXPECTED_LICENSE_SHA256 = "287052b364da5925e7dff2c60cf76f54ef5b2cfa7acf51ea3251cf3717b726d5"
EXPECTED_COUNT = 531


def main() -> int:
    root = Path(__file__).resolve().parents[1]
    path = root / "core/src/si/arib_gaiji_table.hpp"
    data = path.read_bytes()
    if hashlib.sha256(data).hexdigest() != EXPECTED_TABLE_SHA256:
        print("ARIB gaiji generated table hash mismatch", file=sys.stderr)
        return 1
    text = data.decode("utf-8")
    expected_provenance = (
        f"Source revision: {EXPECTED_SOURCE_REVISION}",
        "Source: https://github.com/Chinachu/node-aribts/blob/"
        f"{EXPECTED_SOURCE_REVISION}/src/char_table.ts",
        f"Source SHA-256: {EXPECTED_SOURCE_SHA256}",
        "Source license: MIT (Copyright (c) 2015-2016 rndomhack).",
        f"Source license SHA-256: {EXPECTED_LICENSE_SHA256}",
    )
    if any(value not in text for value in expected_provenance):
        print("ARIB gaiji source provenance mismatch", file=sys.stderr)
        return 1
    entries = [
        (int(key, 16), int(scalar, 16))
        for key, scalar in re.findall(
            r"^    \{0x([0-9a-f]{4}), 0x([0-9a-f]{6})\},$", text, re.MULTILINE
        )
    ]
    if len(entries) != EXPECTED_COUNT:
        print(f"ARIB gaiji entry count mismatch: {len(entries)}", file=sys.stderr)
        return 1
    keys = [key for key, _ in entries]
    if keys != sorted(set(keys)) or keys[0] != 0x7521 or keys[-1] != 0x7E7D:
        print("ARIB gaiji keys are not unique, sorted, or within expected bounds", file=sys.stderr)
        return 1
    if any(scalar > 0x10FFFF or 0xD800 <= scalar <= 0xDFFF for _, scalar in entries):
        print("ARIB gaiji table contains an invalid Unicode scalar", file=sys.stderr)
        return 1
    print(f"ARIB gaiji table guard passed: {EXPECTED_COUNT} entries")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
