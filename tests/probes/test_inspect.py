"""Exercise the C consumer on independent synthetic wire sections and a FIFO."""
import json
import os
from pathlib import Path
import signal
import struct
import subprocess
import sys
import tempfile


def section(tid, ext, payload, number=0, last=0):
    b = bytearray([tid, 0xb0, 0]) + struct.pack('>H', ext) + bytes([0xc1, number, last]) + payload
    length = len(b) + 1
    b[1] |= length >> 8
    b[2] = length & 255
    crc = 0xffffffff
    for byte in b:
        crc ^= byte << 24
        for _ in range(8):
            crc = ((crc << 1) ^ (0x04c11db7 if crc & 0x80000000 else 0)) & 0xffffffff
    return b + struct.pack('>I', crc)


def packet(pid, payload, cc=0):
    b = bytes([0x47, 0x40 | pid >> 8, pid & 255, 0x10 | cc, 0]) + payload
    return b + bytes([255]) * (188-len(b))


def fixture():
    pat = section(0, 42, bytes.fromhex('0064e100'))
    pmt = section(2, 100, bytes.fromhex('e101f0001be101f000'))
    sdt = section(0x42, 42, bytes.fromhex('0007ff0064ff8008') + bytes([0x48, 6, 1, 0, 3, 0x0e, 0x41, 0x42]))
    def eit(number):
        return section(0x4e, 100, bytes.fromhex('002a0007014e') + struct.pack('>H', 1000+number) + bytes.fromhex('9e8b09000000300080094d07') + b'jpn' + bytes([2, 0x0e, 0x50+number, 0]), number, 1)
    return b''.join([packet(0, pat), packet(0x100, pmt), packet(0x11, sdt), packet(0x1fff,b''), packet(0x1fff,b''), packet(0x12, eit(0)), packet(0x12, eit(1), 1), packet(0x14, bytes.fromhex('7070059e8b090000'))])


def main():
    executable = Path(sys.argv[1]).resolve()
    for artifact in [executable, executable.parent/'libkirino_analysis.dylib']:
        linked = subprocess.run(['otool', '-L', artifact], capture_output=True, text=True, check=True).stdout
        assert all(x not in linked for x in ['libav', 'libaribcaption', 'Metal.framework', 'CoreMedia.framework']), linked
        imports = subprocess.run(['nm', '-u', artifact], capture_output=True, text=True, check=True).stdout
        decoder_creation_imports = sum(x in imports for x in ['avcodec_alloc_context', 'avcodec_open', 'kirino_decoder_create', 'MTLCreateSystem'])
        assert decoder_creation_imports == 0, imports
    with tempfile.TemporaryDirectory(prefix='kirino-inspect-') as tmp:
        root = Path(tmp)
        source = root/'private-synthetic-name.ts'
        source.write_bytes(fixture())
        def run(limit, *extra, input=source):
            return subprocess.run([executable, '--input', input, '--max-bytes', str(limit), *map(str, extra)], capture_output=True, text=True, timeout=10)
        chosen = run(100000, '--service-id', 100)
        assert chosen.returncode == 0, chosen.stderr
        assert run(100000, '--service-id', 65536).returncode == 2
        full = run(100000)
        assert full.returncode == 0, full.stderr + full.stdout
        summary = json.loads(full.stdout)
        assert summary['reason'] == 'ready' and summary['services'] == 1 and summary['events'] == 2, summary
        assert summary['inventory'] == 'complete' and summary['components'] == 'complete', summary
        assert str(source) not in full.stdout+full.stderr and 'ＡＢ' not in full.stdout
        assert list(root.iterdir()) == [source]
        prefix = fixture()[:188*5]
        h = []
        low = []
        for n in range(2):
            original = fixture()[188*(5+n):188*(6+n)]
            raw = original[5:]
            size = ((raw[1] & 15) << 8) | raw[2]
            payload = bytearray(raw[8:3+size-4])
            h.append(packet(0x12, section(0x4e,101,payload,n,1),n))
            payload[4] = 3
            low.append(packet(0x27, section(0x4e,100,payload,n,3),n))
        source.write_bytes(prefix + b''.join(h+low) + fixture()[-188:])
        selected_report = root/'selected.json'
        selected = run(100000, '--service-id', 100, '--output', selected_report)
        assert selected.returncode == 0, selected.stderr + selected.stdout
        detail = json.loads(selected_report.read_text())
        assert len(detail['events']) == 2 and len(detail['programs']) == 2, detail
        assert all(e['service_id'] == 100 and e['eit_pid'] == 0x27 for e in detail['events'])
        selected_report.unlink()
        source.write_bytes(fixture())
        other = packet(0x11, section(0x46, 43, bytes.fromhex('0007ff')), cc=1)
        source.write_bytes(fixture()[:188*3] + other + fixture()[188*3:])
        mixed = run(100000)
        assert mixed.returncode == 0 and json.loads(mixed.stdout)['reason'] == 'ready', mixed.stdout
        empty = fixture()[:188*3] + b''.join([
            packet(0x12, section(0x4e,100,bytes.fromhex('002a0007014e'),number=0,last=1)),
            packet(0x12, section(0x4e,100,bytes.fromhex('002a0007014e'),number=1,last=1),cc=1),
            fixture()[-188:]])
        source.write_bytes(empty)
        absent = run(100000)
        assert absent.returncode == 0 and json.loads(absent.stdout)['reason'] == 'ready', absent.stdout
        assert json.loads(absent.stdout)['events'] == 0
        source.write_bytes(fixture())
        partial = run(188*5)
        assert partial.returncode == 3, partial.stdout+partial.stderr
        bounded = json.loads(partial.stdout)
        assert bounded['reason'] == 'limit' and bounded['services'] == 1 and bounded['eit'] == 'missing', bounded
        target = root/'explicit.json'
        detailed = run(100000, '--output', target)
        assert detailed.returncode == 0
        detail = json.loads(target.read_text())
        assert detail['services'][0]['name'] == 'ＡＢ', detail
        saved = target.read_bytes()
        refused = run(100000, '--output', target)
        assert refused.returncode == 2 and target.read_bytes() == saved
        assert str(target) not in refused.stdout+refused.stderr
        assert run('-1').returncode == 2
        source.write_bytes(packet(0, section(0,42,bytes.fromhex('0064e100')))*3)
        eof = run(100000)
        assert eof.returncode == 0 and json.loads(eof.stdout)['reason'] == 'eof'
        assert json.loads(eof.stdout)['si'] is None and json.loads(eof.stdout)['services'] is None
        source.write_bytes(bytes.fromhex('7ffe00030102037fff0002ffff7fff0002ffff'))
        unsupported = run(100000)
        assert unsupported.returncode == 4, unsupported.stdout+unsupported.stderr
        classified = json.loads(unsupported.stdout)
        assert classified['reason'] == 'unsupported' and classified['outer'] == 4, classified
        assert classified['si'] is None and classified['services'] is None, classified
        missing = run(1000, input=root/'absent.ts')
        assert missing.returncode == 2 and str(root) not in missing.stderr+missing.stdout
        fifo = root/'stream.ts'
        os.mkfifo(fifo)
        p = subprocess.Popen([executable, '--input', fifo, '--max-bytes', '100000'], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        holder = os.open(fifo, os.O_WRONLY)
        try:
            os.write(holder, packet(0, section(0,42,bytes.fromhex('0064e100')))*3)
            p.send_signal(signal.SIGINT)
            out, err = p.communicate(timeout=3)
            assert p.returncode == 130 and json.loads(out)['reason'] == 'cancelled', (p.returncode,out,err)
        finally:
            os.close(holder)
    print('PASS inspect ready/limit/eof/cancel/privacy/C consumer')


if __name__ == '__main__':
    main()
