#!/usr/bin/env python3
"""Generate small synthetic Apple bridge inputs; no broadcast content is copied."""
from pathlib import Path
import shutil
import subprocess
import sys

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


def caption_packet(payload, milliseconds, counter, track_id=0x130, superimpose=False):
    value = milliseconds * 90
    pts = bytes([0x21 | ((value >> 29) & 0x0e), (value >> 22) & 255,
                 ((value >> 14) & 0xfe) | 1, (value >> 7) & 255, ((value << 1) & 0xfe) | 1])
    pes = b'\x00\x00\x01\xbd' + (8 + len(payload)).to_bytes(2, 'big') + b'\x80\x80\x05' + pts + payload
    if superimpose:
        payload = bytes([0x81]) + payload[1:]
        pes = b'\x00\x00\x01\xbf' + len(payload).to_bytes(2, 'big') + payload
    padding = 183 - len(pes)
    return bytes([0x47, 0x40 | (track_id >> 8), track_id & 255, 0x30 | counter, padding, 0]) + bytes([255]) * (padding - 1) + pes


def add_captions(source, destination, track_id=0x130, offset_milliseconds=0, superimpose=False, bitmap=False, finite=False, clear=False):
    # Synthetic B24 management/statement and B10 PMT descriptors.
    management = caption_group(0, bytes([0, 1, 0, 106, 112, 110, 0x80, 0, 0, 0]))
    def statement(letter):
        text = bytes([0x1c, 0x44, 0x44, 0x0e, letter])
        if finite:
            text += bytes([0x9d, 0x20, 0x41])
        if bitmap:
            drcs = bytes([1, 0x41, 0x21, 1, 0, 0, 8, 8]) + bytes([255]) * 8
            text = bytes([0x1b, 0x28, 0x20, 0x41, 0x21])
            units = bytes([0x1f, 0x30]) + len(drcs).to_bytes(3, 'big') + drcs
            units += bytes([0x1f, 0x20]) + len(text).to_bytes(3, 'big') + text
            return caption_group(1, bytes([0]) + len(units).to_bytes(3, 'big') + units)
        return caption_group(1, bytes([0, 0, 0, 5 + len(text), 0x1f, 0x20, 0, 0, len(text)]) + text)
    result = bytearray()
    inserted = False
    super_counter = 3
    data = source.read_bytes()
    for offset in range(0, len(data), 188):
        packet = bytearray(data[offset:offset + 188])
        pid = ((packet[1] & 31) << 8) | packet[2]
        if pid == 0x1000 and packet[1] & 0x40:
            start = 4 + (packet[4] + 1 if packet[3] & 0x20 else 0)
            start += packet[start] + 1
            size = ((packet[start + 1] & 15) << 8) | packet[start + 2]
            section = packet[start:start + 3 + size - 4]
            descriptors = bytes([0x52, 1, 0x38 if superimpose else 0x30, 0xfd, 3, 0, 8, 0x3c if superimpose else 0x3d])
            section += bytes([6, 0xe0 | (track_id >> 8), track_id & 255, 0xf0, len(descriptors)]) + descriptors
            size = len(section) + 1
            section[1] = 0xb0 | (size >> 8)
            section[2] = size & 255
            section += checksum(section, 32, 0x04c11db7, 0xffffffff)
            packet[start:] = section + bytes([255]) * (188 - start - len(section))
        result += packet
        trigger = (packet[3] & 0x20 and packet[4] > 0 and packet[5] & 0x10) if superimpose else pid == 0x1000
        if trigger and not inserted:
            result += caption_packet(management, 1000 + offset_milliseconds, 0, track_id, superimpose)
            result += caption_packet(statement(0x41), 1400 + offset_milliseconds, 1, track_id, superimpose)
            result += caption_packet(statement(0x42), 2000 + offset_milliseconds, 2, track_id, superimpose)
            if clear:
                result += caption_packet(caption_group(1, bytes([0, 0, 0, 6, 0x1f, 0x20, 0, 0, 1, 0x0c])),
                                         2500 + offset_milliseconds, 3, track_id, superimpose)
            inserted = True
        elif trigger and inserted and superimpose:
            result += caption_packet(statement(0x41 + super_counter % 20), 0, super_counter & 15, track_id, True)
            super_counter += 1
    if not inserted:
        raise RuntimeError('synthetic base PMT not found')
    destination.write_bytes(result)


def add_group_two(source, destination):
    temporary = destination.with_suffix('.caption.ts')
    add_captions(source, temporary)
    add_captions(temporary, destination, track_id=0x131, superimpose=True)
    temporary.unlink()
    packets = destination.read_bytes()
    output = bytearray()
    counters = {0x130: 0, 0x131: 0}
    last = None
    sequence = 0
    management = caption_group(0, bytes([0, 2, 0]) + b'jpn\x80' + bytes([0x20]) + b'eng\x80\x00\x00\x00')
    def emit(pid, payload, milliseconds):
        output.extend(caption_packet(payload, milliseconds, counters[pid], pid, pid == 0x131))
        counters[pid] = (counters[pid] + 1) & 15
    for offset in range(0, len(packets), 188):
        packet = packets[offset:offset + 188]
        pid = ((packet[1] & 31) << 8) | packet[2]
        if pid in counters:
            continue
        output.extend(packet)
        if not (packet[3] & 0x20 and packet[4] >= 7 and packet[5] & 0x10):
            continue
        p = packet[6:12]
        milliseconds = ((p[0] << 25) | (p[1] << 17) | (p[2] << 9) | (p[3] << 1) | (p[4] >> 7)) // 90
        if last is not None and milliseconds - last < 500:
            continue
        for plane in counters:
            emit(plane, management, milliseconds + 700)
            for tag in [0, 1]:
                text = bytes([0x0c, 0x1c, 0x44, 0x44, 0x0e, 0x41 + (sequence + tag) % 26])
                units = bytes([0x1f, 0x20]) + len(text).to_bytes(3, 'big') + text
                if sequence % 4 == 2 and tag == 0:
                    drcs = bytes([1, 0x41, 0x21, 1, 0, 0, 8, 8]) + bytes([255]) * 8
                    text = bytes([0x0c, 0x1b, 0x28, 0x20, 0x41, 0x21])
                    units = bytes([0x1f, 0x30]) + len(drcs).to_bytes(3, 'big') + drcs
                    units += bytes([0x1f, 0x20]) + len(text).to_bytes(3, 'big') + text
                if sequence % 8 == 7:
                    units = bytes([0x1f, 0x20, 0, 0, 1, 0x0c])
                emit(plane, caption_group(tag + 1, bytes([0]) + len(units).to_bytes(3, 'big') + units), milliseconds + 700)
        last = milliseconds
        sequence += 1
    destination.write_bytes(output)


def add_clock_recovery(source, destination):
    result = bytearray()
    counter = 0
    inserted = False
    def append(packet):
        nonlocal counter
        packet = bytearray(packet)
        pid = ((packet[1] & 31) << 8) | packet[2]
        if pid == 0x131 and packet[3] & 0x10:
            packet[3] = (packet[3] & 0xf0) | counter
            counter = (counter + 1) & 15
        result.extend(packet)
    data = source.read_bytes()
    for at in range(0, len(data), 188):
        packet = data[at:at + 188]
        append(packet)
        pid = ((packet[1] & 31) << 8) | packet[2]
        if pid == 0x1000 and not inserted:
            append(caption_packet(caption_group(0, b'\x00\x01\x00jpn\x80\x00\x00\x00'), 0, 0, 0x131, True))
            for _ in range(129):
                text = b'\x0c\x0eA'
                units = b'\x1f\x20' + len(text).to_bytes(3, 'big') + text
                body = b'\x00' + len(units).to_bytes(3, 'big') + units
                append(caption_packet(caption_group(1, body), 0, 0, 0x131, True))
            inserted = True
    if not inserted:
        raise RuntimeError('synthetic PMT not found')
    destination.write_bytes(result)


def delay_initial_pmt(source, destination):
    packets = [source.read_bytes()[n:n + 188] for n in range(0, source.stat().st_size, 188)]
    result = bytearray()
    pmt = None
    audio_starts = 0
    inserted = False
    for packet in packets:
        pid = ((packet[1] & 31) << 8) | packet[2]
        if pid == 0x1000 and not inserted:
            if pmt is None:
                pmt = packet
            continue
        if pid == 0x101 and packet[1] & 0x40:
            audio_starts += 1
            if audio_starts == 2:
                if pmt is None:
                    raise RuntimeError('initial PMT not found')
                result.extend(pmt)
                inserted = True
        result.extend(packet)
    if not inserted:
        raise RuntimeError('two AAC PES packets required')
    destination.write_bytes(result)


def generate_capture_color_fixtures(tool, output):
    video = ['-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=60000/1001']
    pq = ['-c:v', 'libx265', '-preset', 'ultrafast', '-pix_fmt', 'yuv420p10le', '-x265-params',
          'log-level=error:pools=1:frame-threads=1:keyint=30:bframes=0:colorprim=9:transfer=16:'
          'colormatrix=9:chromaloc=0:hdr10=1:'
          'master-display=G(8500,39850)B(6550,2300)R(35400,14600)WP(15635,16450)L(10000000,50):'
          'max-cll=1000,400']
    recordings = {
        'hevc-pq-hdr10.mov': [*video, '-frames:v', '3', *pq, '-tag:v', 'hvc1',
                              '-video_track_timescale', '60000'],
        'hevc-pq-hdr10.hevc': [*video, '-frames:v', '1', *pq],
        'hevc-pq-hdr10.ts': [*video, '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000',
                             '-t', '2', *pq, '-c:a', 'aac', '-ac', '2', '-mpegts_flags', 'latm'],
        'avc-xvycc.ts': [*video, '-t', '1', '-c:v', 'libx264', '-preset', 'ultrafast',
                         '-pix_fmt', 'yuv420p', '-x264-params', 'colorprim=bt709:transfer=iec61966-2-4:colormatrix=bt709',
                         '-vf', 'setparams=range=limited:color_primaries=bt709:color_trc=iec61966-2-4:colorspace=bt709'],
    }
    for name, args in recordings.items():
        subprocess.run([tool, '-v', 'error', '-nostdin', '-y', *args, str(output / name)],
                       check=True, timeout=30)


def telecine_pixels(fields):
    # Four distinct originals per five interlaced inputs. All three planes move.
    width, height = 320, 240
    raw = bytearray()
    for n in range(0, len(fields), 2):
        for p in range(3):
            w, h = (width, height) if p == 0 else (width // 2, height // 2)
            pair = [bytes(24 + ((x + i * 7 + p * 17) // 12 % 6) * 34 for x in range(w))
                    for i in fields[n:n + 2]]
            raw.extend((pair[0] + pair[1]) * (h // 2))
    return raw


def generate_telecine(tool, output, fields):
    raw = telecine_pixels(fields)
    subprocess.run([tool, '-v', 'error', '-nostdin', '-y',
                    '-f', 'rawvideo', '-pix_fmt', 'yuv420p', '-s', '320x240',
                    '-r', '30000/1001', '-i', 'pipe:0',
                    '-f', 'lavfi', '-i',
                    f'sine=frequency=440:sample_rate=48000:duration={len(fields) * 1001 / 60000:.2f}',
                    '-vf', 'setfield=tff,setsar=4/3', '-flags', '+ilme+ildct',
                    '-c:v', 'mpeg2video', '-threads:v', '1', '-q:v', '3', '-bf', '2',
                    '-g', '12', '-c:a', 'aac', '-ac', '2', '-f', 'mpegts',
                    output], input=raw, check=True, timeout=20)


def generate_telecine_transition(tool, output, fields):
    # Follow hard telecine with progressive pictures and interlaced video.
    # Keep the image format and timestamps continuous across both switches.
    rate = '30000/1001'
    pattern = ['-f', 'lavfi', '-i', f'testsrc2=s=320x240:r={rate}', '-frames:v', '4']
    raw = ['-f', 'rawvideo', '-pix_fmt', 'yuv420p', '-s', '320x240', '-r', rate, '-i', 'pipe:0']

    def encode(source, interlaced, pixels=None):
        order = 'tff' if interlaced else 'prog'
        flags = '+low_delay+ilme+ildct' if interlaced else '+low_delay'
        return subprocess.check_output(
            [tool, '-v', 'error', '-nostdin', *source, '-vf', f'setfield={order},setsar=4/3',
             '-c:v', 'mpeg2video', '-threads:v', '1', '-q:v', '3', '-bf', '0',
             '-flags', flags, '-f', 'mpeg2video', 'pipe:1'], input=pixels, timeout=20)

    chunks = [encode(raw, True, telecine_pixels(fields)), encode(pattern, False), encode(pattern, True)]
    duration = (len(fields) // 2 + 8) * 1001 / 30000
    subprocess.run([tool, '-v', 'error', '-nostdin', '-y', '-fflags', '+genpts',
                    '-r', rate, '-f', 'mpegvideo', '-i', 'pipe:0', '-f', 'lavfi', '-i',
                    f'sine=frequency=440:sample_rate=48000:duration={duration:.2f}',
                    '-c:v', 'copy', '-bsf:v', 'setts=pts=N:dts=N:duration=1',
                    '-c:a', 'aac', '-ac', '2', '-muxdelay', '0', '-f', 'mpegts', output],
                   input=b'\x00\x00\x01\xb7'.join(chunks), check=True, timeout=20)


def generate(capture_color_only=False):
    tool = shutil.which('ffmpeg')
    if not tool:
        raise RuntimeError('UNPERFORMED: fixture generator requires ffmpeg')
    output = ROOT / '.local/fixtures'
    output.mkdir(parents=True, exist_ok=True)
    generate_capture_color_fixtures(tool, output)
    if capture_color_only:
        return
    fields = [i for i in range(76) for _ in range(2 + i % 2)]
    generate_telecine(tool, output / 'telecine.ts', fields[:188])
    # End with one interlaced picture whose two fields have different content.
    generate_telecine(tool, output / 'telecine-tail.ts', fields[:40] + [16, 17])
    generate_telecine_transition(tool, output / 'telecine-transition.ts', fields[:40])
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
        'group3-1080i': ['-f', 'lavfi', '-i', 'testsrc2=size=1920x1080:rate=60000/1001',
                         '-t', '0.5', '-vf',
                         'tinterlace=mode=interleave_top,setparams=range=limited:color_primaries=bt709:color_trc=bt709:colorspace=bt709',
                         '-c:v', 'mpeg2video', '-flags', '+ilme+ildct', '-field_order', 'tt',
                         '-b:v', '12M', '-pix_fmt', 'yuv420p', '-color_primaries', 'bt709',
                         '-color_trc', 'bt709', '-colorspace', 'bt709', '-color_range', 'tv'],
        'group3-images': ['-f', 'lavfi', '-i', 'testsrc2=size=320x240:rate=30',
                          '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000',
                          '-t', '8', '-vf',
                          'setparams=range=limited:color_primaries=bt709:color_trc=bt709:colorspace=bt709',
                          '-c:v', 'libx264', '-preset', 'ultrafast', '-g', '30', '-pix_fmt', 'yuv420p',
                          '-color_primaries', 'bt709', '-color_trc', 'bt709', '-colorspace', 'bt709',
                          '-color_range', 'tv', '-c:a', 'aac', '-ar', '48000', '-ac', '2'],
        'audio-delivery-interlaced': ['-f', 'lavfi', '-i', 'testsrc2=size=320x240:rate=60000/1001',
                                      '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000',
                                      '-t', '2', '-vf', 'tinterlace=mode=interleave_top',
                                      '-c:v', 'mpeg2video', '-flags', '+ilme+ildct', '-field_order', 'tt',
                                      '-c:a', 'aac', '-ar', '48000', '-ac', '2'],
        'audio-delivery': ['-f', 'lavfi', '-i', 'testsrc2=size=320x240:rate=25',
                           '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000',
                           '-t', '2', '-c:v', 'libx264', '-bf', '0', '-pix_fmt', 'yuv420p',
                           '-c:a', 'aac', '-ar', '48000', '-ac', '2'],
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
    # BS4K SDR programmes signal BT.2020 colour with transfer 14, which uses the
    # BT.709 transfer function.
    commands['p3-bt2020-sdr'] = [
        '-f', 'lavfi', '-i', 'testsrc2=size=320x240:rate=25', '-frames:v', '6',
        '-c:v', 'libx264', '-pix_fmt', 'yuv420p',
        '-color_primaries', 'bt2020', '-color_trc', 'bt2020-10', '-colorspace', 'bt2020nc',
        '-vf', 'setparams=color_primaries=bt2020:color_trc=bt2020-10:colorspace=bt2020nc']
    commands['p4-services'] = ['-i', base, '-map', '0:v:0', '-map', '0:a:0', '-c', 'copy',
                                '-program', 'program_num=1:st=0', '-program', 'program_num=2:st=1']
    commands['p5-multi-audio'] = ['-i', base, '-map', '0:v:0', '-map', '0:a:0', '-map', '0:a:0', '-c', 'copy']
    # The codecs BS4K/8K TS uses: HEVC video and AAC in LATM (stream type 0x11).
    commands['bs-hevc-latm'] = ['-f', 'lavfi', '-i', 'testsrc2=size=640x360:rate=60000/1001',
                                '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000',
                                '-t', '2', '-c:v', 'libx265', '-x265-params', 'log-level=error',
                                '-pix_fmt', 'yuv420p', '-c:a', 'aac', '-ar', '48000', '-ac', '2',
                                '-mpegts_flags', 'latm']
    for name, arguments in commands.items():
        subprocess.run([str(x) for x in [tool, '-v', 'error', '-nostdin', '-y',
                         *arguments, '-f', 'mpegts', output / f'{name}.ts']], check=True,
                       stdout=subprocess.DEVNULL, timeout=20)
    delay_initial_pmt(output / 'audio-delivery.ts', output / 'audio-delayed-pmt.ts')
    group_two = output / 'group2-base.ts'
    if not group_two.is_file():
        subprocess.run([tool, '-v', 'error', '-nostdin', '-y', '-f', 'lavfi', '-i',
                        'testsrc2=size=720x480:rate=25', '-f', 'lavfi', '-i',
                        'sine=frequency=440:sample_rate=48000', '-t', '12', '-vf', 'setsar=8/9',
                        '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-c:a', 'aac', '-ar', '48000',
                        '-ac', '2', '-f', 'mpegts', str(group_two)], check=True, timeout=60)
    add_group_two(group_two, output / 'group2-captions.ts')
    add_clock_recovery(output / 'group2-captions.ts', output / 'p5-clock-recovery.ts')
    add_captions(base, output / 'p5-captions.ts')
    add_captions(base, output / 'p5-drcs.ts', bitmap=True)
    add_captions(base, output / 'p5-expiring.ts', finite=True)
    add_captions(base, output / 'p5-clearing.ts', clear=True)
    from generate_caption_metadata_fixture import generate as generate_metadata_fixture, generate_oneseg
    generate_metadata_fixture(base.read_bytes(), output / 'p5-metadata-selection.ts')
    generate_oneseg(base.read_bytes(), output / 'p5-oneseg.ts')
    generate_oneseg(base.read_bytes(), output / 'p5-oneseg-transition.ts', transition=True)
    generate_oneseg(base.read_bytes(), output / 'p5-oneseg-overlap.ts', transition=True, overlap=True)
    add_captions(output / 'p5-captions.ts', output / 'p5-two-planes.ts', track_id=0x131, superimpose=True)


    subprocess.run([sys.executable,
                    str(ROOT / 'tests/probes/generate_compressed_budget_fixture.py'),
                    str(output / 'compressed-budget-video.ts'), '--all-pictures'],
                   check=True, timeout=120)


if __name__ == '__main__':
    if len(sys.argv) > 1 and sys.argv[1:] != ['--capture-color']:
        raise SystemExit(f'usage: {sys.argv[0]} [--capture-color]')
    generate(capture_color_only='--capture-color' in sys.argv[1:])
