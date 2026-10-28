#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Exercise bounded Profile C acquisition through the public media probe."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile


def main():
    executable = Path(sys.argv[1]).resolve()
    assert executable.is_file(), 'One Seg probe is not built'
    fixture = Path(__file__).resolve().parents[2] / '.local/fixtures/p5-oneseg.ts'
    with tempfile.TemporaryDirectory(prefix='oneseg-probe-') as temp:
        report = Path(temp) / 'report.json'
        def run(source=fixture, sid='1', limit='16777216'):
            report.unlink(missing_ok=True)
            result = subprocess.run([str(executable), '--input', str(source), '--service-id', sid,
                                     '--max-bytes', limit, '--report', str(report)],
                                    capture_output=True, text=True, timeout=30)
            data = json.loads(report.read_text()) if report.is_file() else None
            return result, data
        result, data = run()
        assert result.returncode == 0, result.stderr + str(data)
        assert data['status'] == 'completed' and data['caption_profile'] == 2, data
        assert data['caption_documents'] > 0 and data['raster_has_pixels'], data
        assert data['management_observed'] and data['eof'] and not data['byte_limit_reached'], data
        for kwargs in ({'sid': '999'}, {'limit': '1'}, {'sid': '0'}, {'limit': '-1'}):
            result, data = run(**kwargs)
            assert result.returncode != 0, data
        result, data = run(source=fixture.with_name('avc-stereo.ts'))
        assert result.returncode != 0 and data['caption_documents'] == 0, data
        empty = Path(temp) / 'empty.ts'
        empty.write_bytes(b'')
        assert run(source=empty)[0].returncode != 0
        assert run(source=Path(temp) / 'absent.ts')[0].returncode != 0
    print('PASS One Seg probe acquisition and incomplete inputs')


if __name__ == '__main__':
    main()
