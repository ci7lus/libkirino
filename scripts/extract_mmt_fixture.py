#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Extract selected wire builders from the locked MIT test source."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import tarfile

ROOT = Path(__file__).resolve().parents[1]
WANTED = {
    'stream_for_contexts', 'discovery_stream', 'mmtp_packet', 'mpu_payload',
    'tlv_for_mmtp', 'append_video_access_unit', 'signalling_tlv',
    'mh_sdt_message', 'mh_tot_message', 'mh_eit_message', 'fragmented_mpu_payload',
    'video_discovery_message',
    'data_transmission_message',
}


def body_end(source, opening):
    depth, state, escaped = 0, '', False
    i = opening
    while i < len(source):
        char = source[i]
        pair = source[i:i + 2]
        if state in {'"', "'"}:
            if escaped:
                escaped = False
            elif char == '\\':
                escaped = True
            elif char == state:
                state = ''
        elif state == '//':
            if char == '\n':
                state = ''
        elif state == '/*':
            if pair == '*/':
                state = ''
                i += 1
        elif pair in {'//', '/*'}:
            state = pair
            i += 1
        elif char in {'"', "'"}:
            state = char
        elif char == '{':
            depth += 1
        elif char == '}':
            depth -= 1
            if depth == 0:
                return i + 1
        i += 1
    raise ValueError('unterminated fixture function')


def extract(source, revision):
    pattern = re.compile(
        r'(?m)^(?:std::vector<[^>\n]+>|std::string|void|bool|int|std::uint\d+_t)'
        r'\s+(\w+)\s*\([^;{]*?\)\s*\{')
    functions = {}
    for match in pattern.finditer(source):
        name = match[1]
        if name in functions:
            raise ValueError(f'overloaded fixture function needs explicit handling: {name}')
        functions[name] = (match.start(), source[match.start():body_end(source, match.end() - 1)])
    needed, pending = set(), list(WANTED)
    while pending:
        name = pending.pop()
        if name in needed:
            continue
        if name not in functions:
            raise ValueError(f'fixture builder missing: {name}')
        needed.add(name)
        calls = set(re.findall(r'\b(\w+)\s*\(', functions[name][1]))
        pending.extend((calls & functions.keys()) - needed)
    if any(name.startswith('test_') for name in needed):
        raise ValueError('fixture dependency reaches an upstream test')
    header = (
        '// SPDX-License-Identifier: MIT\n'
        '// Copyright (c) 2026 huggy\n'
        f'// Generated from libaribtlv {revision}.\n'
        '// License: licenses/libaribtlv.txt.\n'
        '#pragma once\n#include <algorithm>\n#include <cstdint>\n#include <cstdlib>\n'
        '#include <iostream>\n#include <optional>\n#include <string>\n#include <vector>\n'
        'namespace mmt_fixture {\n'
    )
    for name in sorted(needed, key=lambda name: functions[name][0]):
        header += '\ninline ' + functions[name][1] + '\n'
    return header + '}\n', sorted(needed)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--check', action='store_true')
    args = parser.parse_args()
    dependency = json.loads((ROOT / 'dependencies/lock.json').read_text())['dependencies']['libaribtlv']
    archive = ROOT / '.local/cache' / f'libaribtlv-{dependency["version"]}.tar.gz'
    if hashlib.sha256(archive.read_bytes()).hexdigest() != dependency['sha256']:
        raise ValueError('fixture source archive checksum mismatch')
    with tarfile.open(archive) as tar:
        source = tar.extractfile(dependency['source_dir'] + '/tests/demuxer_tests.cpp').read().decode()
        license_text = tar.extractfile(dependency['source_dir'] + '/LICENSE').read().decode()
    header, functions = extract(source, dependency['revision'])
    outputs = {
        ROOT / 'tests/support/mmt_fixture.hpp': header,
        ROOT / 'tests/support/licenses/libaribtlv.txt': license_text,
    }
    for path, text in outputs.items():
        if args.check:
            if not path.is_file() or path.read_text() != text:
                raise ValueError(f'stale generated fixture: {path.relative_to(ROOT)}')
        else:
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text)
    print(f'{"Checked" if args.check else "Extracted"} {len(functions)} locked MMT wire builders')


if __name__ == '__main__':
    main()
