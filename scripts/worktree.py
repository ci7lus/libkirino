#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Link a linked worktree's ignored state to the primary checkout instead of copying it."""
import argparse
import datetime
import os
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'scripts'))
from apple_consumer import verify_prefix  # noqa: E402
from dependencies import DESTINATIONS  # noqa: E402

SHARED = ('.local/fixtures', '.local/acceptance', '.local/fixtures.json', '.local/debug-capture',
          '.local/tools', '.local/toolchains', '.local/references')
PREFIX = '.local/prefix/video-owned'
NOTES, REPORTS = '.local/agent', '.local/reports'
LEGACY_NOTES = '.superpowers/worktrees'


def linked_task(link, namespace):
    if link.is_symlink():
        target = link.resolve()
        if target.parent == namespace:
            return target.name
    return None


def points_to(path, target):
    return path.is_symlink() and Path(os.readlink(path)) == target


def link(path, target):
    if points_to(path, target):
        return 'ok'
    if os.path.lexists(path):
        return 'conflict'
    path.parent.mkdir(parents=True, exist_ok=True)
    path.symlink_to(target)
    return 'linked'


def shared(path, target):
    return link(path, target) if os.path.lexists(target) else 'absent'


def prefix(path, target, destination):
    if os.path.lexists(path) and not path.is_symlink():
        return 'own'
    if path.is_symlink() and not points_to(path, target):
        return 'conflict'
    try:
        verify_prefix(target, destination)
    except FileNotFoundError:
        reason = 'no manifest in primary'
    except (OSError, ValueError, KeyError) as error:
        reason = str(error)
    else:
        return link(path, target)
    if path.is_symlink():
        path.unlink()
        return f'unlinked; own: {reason}'
    return f'own: {reason}'


def claim(path, target):
    if points_to(path, target):
        target.mkdir(parents=True, exist_ok=True)
        return 'ok'
    if os.path.lexists(path):
        return 'conflict'
    # Link before the exclusive mkdir: a crash in between leaves a link that the
    # rerun recognizes as this worktree's claim, and two racing worktrees get one winner.
    path.symlink_to(target)
    try:
        target.mkdir(parents=True)
    except FileExistsError:
        path.unlink()
        return 'collision'
    return 'linked'


def setup(task):
    common = subprocess.check_output(['git', 'rev-parse', '--path-format=absolute', '--git-common-dir'],
                                     cwd=ROOT, text=True).strip()
    primary = Path(common).resolve().parent
    if primary == ROOT:
        raise ValueError('run setup from a linked worktree, not the primary checkout')
    local = ROOT / '.local'
    if local.is_symlink() or (local.exists() and not local.is_dir()):
        raise ValueError(f'{local} must be a real directory')
    local.mkdir(exist_ok=True)

    existing = linked_task(ROOT / NOTES, primary / '.local/agent/worktrees')
    legacy = linked_task(ROOT / '.superpowers', primary / LEGACY_NOTES)
    if legacy and existing != legacy:
        raise ValueError('migrate the existing task notes and link .local/agent before running setup')
    if task is None:
        task = existing or f'{datetime.date.today().isoformat()}-{ROOT.name}'
    notes = primary / '.local/agent/worktrees' / task
    durable = primary / '.local/worktrees' / task
    if not notes.exists() and ((primary / LEGACY_NOTES / task).exists() or durable.exists()):
        raise ValueError(f'task {task} already exists in {primary}; pass a fresh --task')
    rows = [('shared', p, primary / p, shared(ROOT / p, primary / p)) for p in SHARED]
    for destination in DESTINATIONS:
        p = f'{PREFIX}/{destination}'
        rows.append(('prefix', p, primary / p, prefix(ROOT / p, primary / p, destination)))
    state = claim(ROOT / NOTES, notes)
    rows.append(('task', NOTES, notes, state))
    if state in ('ok', 'linked'):
        (durable / 'reports').mkdir(parents=True, exist_ok=True)
        rows.append(('task', REPORTS, durable / 'reports', link(ROOT / REPORTS, durable / 'reports')))
    else:
        rows.append(('task', REPORTS, durable / 'reports', 'skipped'))

    for placement, path, target, state in rows:
        print(f'{placement} {path} {state}' + (f' -> {target}' if state in ('ok', 'linked') else ''))
    print(f'namespace {task} {notes} {durable}')
    states = {row[3] for row in rows}
    if 'collision' in states:
        print(f'task {task} already exists in {primary}; pass a fresh --task', file=sys.stderr)
    return 1 if states & {'conflict', 'collision'} else 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('command', choices=['setup'])
    parser.add_argument('--task')
    args = parser.parse_args()
    if args.task is not None and (not re.fullmatch(r'[A-Za-z0-9._-]+', args.task) or args.task.startswith('.')):
        parser.error(f'task ID {args.task!r} must match [A-Za-z0-9._-]+ without a leading dot')
    try:
        return setup(args.task)
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        print(f'FAIL worktree: {error}', file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())
