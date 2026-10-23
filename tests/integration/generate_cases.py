#!/usr/bin/env python3
"""Generate bounded synthetic transport failures and record the exact mutations."""
import hashlib
import importlib.util
import json
from pathlib import Path
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[2]
OUTPUT = ROOT / '.local/acceptance'


def packets(data):
    if len(data) % 188:
        raise ValueError('base must contain complete TS packets')
    return [bytearray(data[n:n + 188]) for n in range(0, len(data), 188)]


def pid(packet):
    return ((packet[1] & 31) << 8) | packet[2]


def payload_start(packet):
    return 4 + (packet[4] + 1 if packet[3] & 0x20 else 0)


def timestamp(packet):
    start = payload_start(packet)
    if start + 14 > 188 or packet[start:start + 3] != b'\x00\x00\x01' or not packet[start + 7] & 0x80:
        return None
    b = packet[start + 9:start + 14]
    return (((b[0] & 14) << 29) | (b[1] << 22) | ((b[2] & 254) << 14) | (b[3] << 7) | (b[4] >> 1)) / 90000


def encode(tool, name, seconds=2, width=320, channels=1, offset=0, first_pid=256, version=0, codec='mpeg2video'):
    file = OUTPUT / f'{name}.ts'
    command = [tool, '-v', 'error', '-nostdin', '-y', '-f', 'lavfi', '-i',
               f'testsrc2=size={width}x{240 if width == 320 else 360}:rate=60000/1001',
               '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000', '-t', str(seconds),
               '-vf', 'tinterlace=mode=interleave_top', '-c:v', codec,
               *(['-q:v', '5'] if codec == 'mpeg2video' else ['-crf', '23', '-preset', 'ultrafast']),
               '-g', '12', '-flags', '+ilme+ildct', '-field_order', 'tt', '-c:a', 'aac',
               '-ac', str(channels), '-mpegts_service_id', '1', '-tables_version', str(version),
               '-streamid', f'0:{first_pid}', '-streamid', f'1:{first_pid + 1}',
               '-muxdelay', '0', '-output_ts_offset', str(offset), '-f', 'mpegts', str(file)]
    subprocess.run(command, check=True, stdout=subprocess.DEVNULL, timeout=45)
    return file.read_bytes()


def byte_seek_fixture(data, name):
    source = packets(data)
    out = bytearray()
    points = []
    times = [timestamp(p) for p in source if pid(p) == 256 and timestamp(p) is not None]
    first, last = min(times), max(times)
    for index, p in enumerate(source):
        t = timestamp(p) if pid(p) == 256 else None
        if t is not None:
            points.append({'offset': len(out), 'time': t, 'time_fraction': (t-first)/(last-first)})
        out += p
        if index < len(source)//3:
            out += bytes([0x47,0x1f,0xff,0x10] + [255]*184) * 12
    for point in points:
        point['byte_fraction'] = point['offset']/len(out)
    if not any(abs(p['byte_fraction']-p['time_fraction']) >= .1 for p in points):
        raise AssertionError('byte fixture does not distinguish byte and time coordinates')
    (OUTPUT / f'{name}.ts').write_bytes(out)
    (OUTPUT / f'{name}.json').write_text(json.dumps({'size': len(out), 'points': points}, indent=2)+'\n')


def generate():
    tool = shutil.which('ffmpeg')
    if not tool:
        raise RuntimeError('UNPERFORMED: ffmpeg fixture encoder missing')
    OUTPUT.mkdir(parents=True, exist_ok=True)
    byte_seek_fixture(encode(tool, 'byte-seek-base', seconds=6), 'byte-seek-vbr')
    byte_seek_fixture(encode(tool, 'byte-seek-offset-base', seconds=6, offset=37), 'byte-seek-vbr-offset')
    manifest = json.loads((ROOT / 'tests/integration/acceptance_manifest.json').read_text())
    subprocess.run([tool, '-v', 'error', '-nostdin', '-y',
        '-f', 'lavfi', '-i', 'testsrc2=size=320x240:rate=60000/1001',
        '-f', 'lavfi', '-i', 'testsrc2=size=640x360:rate=60000/1001',
        '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000',
        '-t', '3', '-map', '0:v', '-map', '1:v', '-map', '2:a',
        '-filter:v:0', 'tinterlace=mode=interleave_top',
        '-filter:v:1', 'tinterlace=mode=interleave_top', '-c:v', 'mpeg2video',
        '-q:v', '5', '-g', '12', '-flags', '+ilme+ildct', '-field_order', 'tt',
        '-c:a', 'aac', '-ac', '2', '-mpegts_service_id', '1',
        '-streamid', '0:256', '-streamid', '1:258', '-streamid', '2:257',
        '-muxdelay', '0', '-f', 'mpegts', str(OUTPUT / 'two-video.ts')],
        check=True, timeout=45)
    encode(tool, 'duration-vbr', seconds=20, width=640)
    encode(tool, 'duration-wrap', seconds=20, width=640, offset=(1 << 33) / 90000 - 2)
    steady = encode(tool, 'steady', seconds=4)
    first = encode(tool, 'first')
    joins = {
        'join_resolution': first + encode(tool, 'second-resolution', width=640, offset=2, version=1),
        'join_layout': first + encode(tool, 'second-layout', channels=6, offset=2, version=1),
        'join_pids': first + encode(tool, 'second-pids', first_pid=512, offset=2, version=1),
        'join_codec': first + encode(tool, 'second-codec', codec='libx264', offset=2, version=1),
        'join_backward': first + first,
        'join_gap': first + encode(tool, 'second-gap', offset=4, version=1),
        'wrap': encode(tool, 'wrap', seconds=4, offset=(1 << 33) / 90000 - 2),
    }
    spec = importlib.util.spec_from_file_location('apple_fixtures', ROOT / 'tests/probes/generate_apple_fixtures.py')
    captions = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(captions)
    def with_tags(data):
        result = bytearray()
        for packet in packets(data):
            if pid(packet) == 0x1000 and packet[1] & 0x40:
                start = payload_start(packet)
                start += packet[start] + 1
                length = ((packet[start + 1] & 15) << 8) | packet[start + 2]
                section = packet[start:start + 3 + length - 4]
                pos = 12 + (((section[10] & 15) << 8) | section[11])
                tagged = section[:pos]
                while pos < len(section):
                    size = ((section[pos + 3] & 15) << 8) | section[pos + 4]
                    entry = section[pos:pos + 5 + size]
                    entry[3] = 0xf0 | ((size + 3) >> 8)
                    entry[4] = (size + 3) & 255
                    entry += bytes([0x52, 1, 0x20 if entry[0] == 0x0f else 0x10])
                    tagged += entry
                    pos += 5 + size
                length = len(tagged) + 1
                tagged[1] = 0xb0 | (length >> 8); tagged[2] = length & 255
                tagged += captions.checksum(tagged, 32, 0x04c11db7, 0xffffffff)
                if len(tagged) > 188 - start: raise ValueError('tagged PMT too large')
                packet[start:] = tagged + bytes([255]) * (188 - start - len(tagged))
            result += packet
        return result
    (OUTPUT / 'live-tagged-a.ts').write_bytes(with_tags(first))
    (OUTPUT / 'live-tagged-b.ts').write_bytes(with_tags(encode(tool, 'live-new-pids', first_pid=512)))
    captions.add_group_two(OUTPUT / 'steady.ts', OUTPUT / 'caption-two-planes.ts')
    joins['two_caption_planes'] = (OUTPUT / 'caption-two-planes.ts').read_bytes()
    captions.add_captions(OUTPUT / 'steady.ts', OUTPUT / 'caption-base.ts')
    encode(tool, 'second-caption-base', offset=2, version=1)
    second = OUTPUT / 'second-caption-base.ts'
    captions.add_captions(OUTPUT / 'first.ts', OUTPUT / 'first-captions.ts')
    captions.add_captions(second, OUTPUT / 'second-captions.ts', track_id=0x131, offset_milliseconds=2000)
    joins['join_caption_pid'] = (OUTPUT / 'first-captions.ts').read_bytes() + (OUTPUT / 'second-captions.ts').read_bytes()
    def remux(name, source, maps, version, offset=0):
        file = OUTPUT / f'{name}.ts'
        subprocess.run([tool, '-v', 'error', '-nostdin', '-y', '-i', str(source),
                        *maps, '-c', 'copy', '-tables_version', str(version),
                        '-muxdelay', '0', '-output_ts_offset', str(offset),
                        '-f', 'mpegts', str(file)], check=True, timeout=20)
        return file.read_bytes()
    video = remux('first-video', OUTPUT / 'first.ts', ['-map', '0:v'], 0)
    joins['join_add_audio'] = video + encode(tool, 'second-add-audio', offset=2, version=1)
    joins['join_remove_audio'] = first + remux('second-video', OUTPUT / 'first.ts', ['-map', '0:v'], 1, 2)
    joins['join_add_track'] = first + remux('second-extra-audio', OUTPUT / 'first.ts',
                                           ['-map', '0:v', '-map', '0:a', '-map', '0:a'], 1, 2)
    extra = packets(joins['join_add_track'][len(first):])
    unselected = [p for p in extra if pid(p) == 0x102]
    remaining = [p for p in extra if pid(p) != 0x102]
    pmt = next(i for i, p in enumerate(remaining) if pid(p) == 0x1000)
    assert unselected and unselected[0][1] & 0x40
    extra = remaining[:pmt + 1] + unselected + remaining[pmt + 1:]
    joins['join_unselected_first'] = first + b''.join(extra)
    for case in manifest['cases']:
        recipe = case['recipe']
        mutations = []
        data = steady
        if recipe in joins:
            data = joins[recipe]
            if recipe == 'two_caption_planes':
                mutations.append({'operation': 'synthetic_caption_and_superimpose', 'languages': 2})
            elif recipe == 'wrap':
                mutations.append({'operation': 'timestamp_offset', 'seconds': (1 << 33) / 90000 - 2})
            else:
                mutations.append({'operation': recipe, 'offset': len(first), 'before_seconds': 2})
        elif recipe in {'drop_video_packets', 'damage_video_pes', 'damage_audio_pes', 'unaligned_transport_loss'}:
            source = packets(steady)
            wanted = 257 if recipe == 'damage_audio_pes' else 256
            index = next(n for n in range(len(source) // 3, len(source))
                         if pid(source[n]) == wanted and source[n][1] & 0x40 and timestamp(source[n]) is not None)
            pts = timestamp(source[index])
            offset = index * 188
            if recipe == 'drop_video_packets':
                removed = [n for n in range(index, len(source)) if pid(source[n]) == wanted][:3]
                data = b''.join(p for n, p in enumerate(source) if n not in removed)
                mutations.append({'operation': 'drop_packets', 'packet_indices': removed})
            elif recipe == 'unaligned_transport_loss':
                data = steady[:offset + 70] + steady[offset + 107:]
                mutations.append({'operation': 'remove_bytes', 'offset': offset + 70, 'size': 37})
            else:
                start = payload_start(source[index]) + 14
                end = min(start + 96, 188)
                source[index][start:end] = bytes(end - start)
                data = b''.join(source)
                mutations.append({'operation': 'zero_bytes', 'offset': offset + start, 'size': end - start})
            case['damage_pts_seconds'] = pts
            case['progress_after_seconds'] = pts + 0.6
        elif recipe == 'truncate_tail':
            data = steady[:-188 * 7 - 53]
            mutations.append({'operation': 'truncate', 'offset': len(data), 'size': len(steady) - len(data)})
        elif recipe == 'bad_caption_si_crc':
            source = packets((OUTPUT / 'caption-base.ts').read_bytes())
            caption_index = 0
            for index, packet in enumerate(source):
                if pid(packet) == 0x130:
                    if caption_index == 1:
                        packet[-1] ^= 1
                        mutations.append({'operation': 'caption_crc_bit', 'offset': index * 188 + 187})
                    caption_index += 1
            section = bytes([0x4e, 0xb0, 15, 0, 1, 0xc1, 0, 0, 0, 1, 0, 1, 0, 0x4e, 0, 0, 0, 0])
            source.insert(6, bytearray(bytes([0x47, 0x40, 0x12, 0x10, 0]) + section + bytes([255]) * (183 - len(section))))
            data = b''.join(source)
            mutations.append({'operation': 'insert_bad_eit_crc', 'packet_index': 6})
        elif recipe != 'steady':
            raise ValueError(f'unknown recipe {recipe}')
        file = OUTPUT / f'{case["id"]}.ts'
        file.write_bytes(data)
        case.update(file=file.name, size=len(data), sha256=hashlib.sha256(data).hexdigest(), mutations=mutations)
    manifest['generator'] = hashlib.sha256(Path(__file__).read_bytes()).hexdigest()
    manifest['encoder'] = subprocess.check_output([tool, '-version'], text=True).splitlines()[0]
    (OUTPUT / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')
    print(f'generated {len(manifest["cases"])} acceptance cases')


if __name__ == '__main__':
    generate()
