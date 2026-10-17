#!/usr/bin/env python3
"""Run the native decoder contract against its private logical fixture registry."""
import json
from pathlib import Path
import subprocess
import sys
root = Path(__file__).resolve().parents[2]
try:
    registry = json.loads((root / '.local/fixtures.json').read_text())
    fixture = next(f for f in registry['fixtures'] if f['id'] == 'broadcast_dual_mono')
    path = Path(fixture['path'])
    if not path.is_file():
        raise ValueError('missing dual-mono input')
    raise SystemExit(subprocess.call([sys.argv[1], str(path)]))
except (OSError, ValueError, KeyError, StopIteration, IndexError) as error:
    print(f'UNPERFORMED decode: {type(error).__name__}', file=sys.stderr)
    raise SystemExit(1)
