#!/usr/bin/env python3
"""Generate small synthetic Apple bridge inputs; no broadcast content is copied."""
from pathlib import Path
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[2]


def checksum(data, bits, polynomial, initial=0):
    value = initial
    mask = (1 << bits) - 1
    for byte in data:
        value ^= byte << (bits - 8)
        for _ in range(8):
            value = ((value << 1) ^ (polynomial if value & (1 << (bits - 1)) else 0)) & mask
    return value.to_bytes(bits // 8, 'big')


def caption_group(identifier, body):
    group = bytes([identifier << 2, 0, 0]) + len(body).to_bytes(2, 'big') + body
    return b'\x80\xff\xf0' + group + checksum(group, 16, 0x1021)


def caption_packet(payload, milliseconds, counter, track_id=0x130):
    value = milliseconds * 90
    pts = bytes([0x21 | ((value >> 29) & 0x0e), (value >> 22) & 255,
                 ((value >> 14) & 0xfe) | 1, (value >> 7) & 255, ((value << 1) & 0xfe) | 1])
    pes = b'\x00\x00\x01\xbd' + (8 + len(payload)).to_bytes(2, 'big') + b'\x80\x80\x05' + pts + payload
    padding = 183 - len(pes)
    return bytes([0x47, 0x40 | (track_id >> 8), track_id & 255, 0x30 | counter, padding, 0]) + bytes([255]) * (padding - 1) + pes


def add_captions(source, destination, track_id=0x130, offset_milliseconds=0):
    # Synthetic B24 management/statement and B10 PMT descriptors.
    management = caption_group(0, bytes([0, 1, 0, 106, 112, 110, 0x80, 0, 0, 0]))
    def statement(letter):
        text = bytes([0x1c, 0x44, 0x44, 0x0e, letter])
        return caption_group(1, bytes([0, 0, 0, 5 + len(text), 0x1f, 0x20, 0, 0, len(text)]) + text)
    result = bytearray()
    inserted = False
    data = source.read_bytes()
    for offset in range(0, len(data), 188):
        packet = bytearray(data[offset:offset + 188])
        pid = ((packet[1] & 31) << 8) | packet[2]
        if pid == 0x1000 and packet[1] & 0x40:
            start = 4 + (packet[4] + 1 if packet[3] & 0x20 else 0)
            start += packet[start] + 1
            size = ((packet[start + 1] & 15) << 8) | packet[start + 2]
            section = packet[start:start + 3 + size - 4]
            section += bytes([6, 0xe0 | (track_id >> 8), track_id & 255, 0xf0, 7, 0x52, 1, 0x30, 0xfd, 2, 0, 8])
            size = len(section) + 1
            section[1] = 0xb0 | (size >> 8)
            section[2] = size & 255
            section += checksum(section, 32, 0x04c11db7, 0xffffffff)
            packet[start:] = section + bytes([255]) * (188 - start - len(section))
        result += packet
        if pid == 0x1000 and not inserted:
            result += caption_packet(management, 1000 + offset_milliseconds, 0, track_id)
            result += caption_packet(statement(0x41), 1400 + offset_milliseconds, 1, track_id)
            result += caption_packet(statement(0x42), 2000 + offset_milliseconds, 2, track_id)
            inserted = True
    if not inserted:
        raise RuntimeError('synthetic base PMT not found')
    destination.write_bytes(result)


def generate():
    tool = shutil.which('ffmpeg')
    if not tool:
        raise RuntimeError('UNPERFORMED: fixture generator requires ffmpeg')
    output = ROOT / '.local/fixtures'
    output.mkdir(parents=True, exist_ok=True)
    base = output / 'avc-stereo.ts'
    # One-second C1 base inputs, reproducible on a fresh checkout. AAC padding
    # is intentionally retained by TS; the decoder asserts49152 samples.
    bases = {
        'avc-stereo': ('25', 'libx264', 'stereo', 2),
        'mpeg2-mono': ('30000/1001', 'mpeg2video', 'mono', 1),
        'mpeg2-surround': ('25', 'mpeg2video', '5.1', 6),
    }
    for name, (rate, codec, layout, channels) in bases.items():
        destination = output / f'{name}.ts'
        if destination.is_file():
            continue
        audio = ('sine=frequency=440:sample_rate=48000' if channels < 6 else
                 f'aevalsrc=0.1*sin(2*PI*440*t):s=48000:c={layout}')
        subprocess.run([tool, '-v', 'error', '-nostdin', '-y',
                        '-f', 'lavfi', '-i', f'testsrc2=size=320x240:rate={rate}',
                        '-f', 'lavfi', '-i', audio, '-t', '1', '-c:v', codec,
                        '-pix_fmt', 'yuv420p', '-c:a', 'aac', '-ar', '48000',
                        '-ac', str(channels), '-f', 'mpegts', str(destination)],
                       check=True, stdout=subprocess.DEVNULL, timeout=20)
    commands = {
        'p3-audio-only': ['-i', base, '-map', '0:a:0', '-c', 'copy'],
        'p3-video-only': ['-i', base, '-map', '0:v:0', '-c', 'copy'],
        'p3-interlaced': ['-f', 'lavfi', '-i', 'testsrc2=size=320x240:rate=60000/1001',
                          '-vf', 'tinterlace=mode=interleave_top', '-frames:v', '6',
                          '-c:v', 'mpeg2video', '-flags', '+ilme+ildct', '-field_order', 'tt'],
        'p3-full-range': ['-f', 'lavfi', '-i', 'testsrc2=size=320x240:rate=25',
                           '-frames:v', '6', '-c:v', 'libx264', '-pix_fmt', 'yuv420p',
                           '-color_range', 'pc'],
    }
    commands['p3-colour'] = commands['p3-full-range'] + [
        '-color_primaries', 'bt709', '-color_trc', 'bt709', '-colorspace', 'bt709',
        '-vf', 'setsar=4/3,setparams=color_primaries=bt709:color_trc=bt709:colorspace=bt709']
    commands['p4-services'] = ['-i', base, '-map', '0:v:0', '-map', '0:a:0', '-c', 'copy',
                                '-program', 'program_num=1:st=0', '-program', 'program_num=2:st=1']
    commands['p5-multi-audio'] = ['-i', base, '-map', '0:v:0', '-map', '0:a:0', '-map', '0:a:0', '-c', 'copy']
    for name, arguments in commands.items():
        subprocess.run([str(x) for x in [tool, '-v', 'error', '-nostdin', '-y',
                         *arguments, '-f', 'mpegts', output / f'{name}.ts']], check=True,
                       stdout=subprocess.DEVNULL, timeout=20)
    add_captions(base, output / 'p5-captions.ts')


if __name__ == '__main__':
    generate()
