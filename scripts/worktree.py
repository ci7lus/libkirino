#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Link a linked worktree's ignored state to the primary checkout, and list or prune task records."""
import argparse
import datetime
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'scripts'))
from apple_consumer import verify_prefix  # noqa: E402
from dependencies import DESTINATIONS  # noqa: E402

SHARED = ('.local/fixtures', '.local/acceptance', '.local/fixtures.json', '.local/debug-capture',
          '.local/tools', '.local/toolchains', '.local/references', '.local/cache')
PREFIX = '.local/prefix/video-owned'
NOTES, REPORTS = '.local/agent', '.local/reports'
NAMESPACES = ('.local/agent/worktrees', '.local/worktrees')
LEGACY_NOTES = '.superpowers/worktrees'


def task_id(value):
    if not re.fullmatch(r'[A-Za-z0-9._-]+', value) or value.startswith('.'):
        raise argparse.ArgumentTypeError(f'task ID {value!r} must match [A-Za-z0-9._-]+ without a leading dot')
    return value


def primary_checkout():
    common = subprocess.check_output(['git', 'rev-parse', '--path-format=absolute', '--git-common-dir'],
                                     cwd=ROOT, text=True).strip()
    return Path(common).resolve().parent


def namespaces(primary, task):
    return [primary / root / task for root in NAMESPACES]


def linked_task(link, namespace):
    if link.is_symlink():
        target = link.resolve()
        if target.parent == namespace:
            return target.name
    return None


def owners(primary):
    listing = subprocess.check_output(['git', 'worktree', 'list', '--porcelain', '-z'], cwd=ROOT)
    claims = {}
    for record in listing.split(b'\0'):
        if not record.startswith(b'worktree '):
            continue
        worktree = Path(os.fsdecode(record[len(b'worktree '):]))
        if worktree.resolve() == primary:
            continue
        # Older checkouts may still claim their task through the original link.
        for link, namespace in ((NOTES, NAMESPACES[0]), ('.superpowers', LEGACY_NOTES)):
            task = linked_task(worktree / link, primary / namespace)
            if task:
                claims[task] = worktree
    return claims


def size(path):
    if not path.is_dir():
        return '-'
    total = sum(os.lstat(Path(top) / name).st_size for top, _, files in os.walk(path) for name in files)
    for unit in 'BKMG':
        if total < 1024 or unit == 'G':
            return f'{total:.0f}{unit}' if unit == 'B' else f'{total:.1f}{unit}'
        total /= 1024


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
    primary = primary_checkout()
    if primary == ROOT:
        raise ValueError('run setup from a linked worktree, not the primary checkout')
    local = ROOT / '.local'
    if local.is_symlink() or (local.exists() and not local.is_dir()):
        raise ValueError(f'{local} must be a real directory')
    local.mkdir(exist_ok=True)

    existing = linked_task(ROOT / NOTES, primary / NAMESPACES[0])
    legacy = linked_task(ROOT / '.superpowers', primary / LEGACY_NOTES)
    if legacy and existing != legacy:
        raise ValueError('migrate the existing task notes and link .local/agent before running setup')
    if task is None:
        task = existing or f'{datetime.date.today().isoformat()}-{ROOT.name}'

    notes, durable = namespaces(primary, task)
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


def records():
    primary = primary_checkout()
    claims = owners(primary)
    tasks = sorted({entry.name for root in NAMESPACES if (primary / root).is_dir()
                    for entry in (primary / root).iterdir() if entry.is_dir() and not entry.is_symlink()})
    for task in tasks:
        notes, durable = namespaces(primary, task)
        summary = 'yes' if (notes / 'summary.md').is_file() else 'no'
        worktree = claims.get(task)
        print(f'{task} {"active" if worktree else "finished"} notes={size(notes)} reports={size(durable)} '
              f'summary={summary}' + (f' {worktree}' if worktree else ''))
    return 0


def prune(tasks):
    primary = primary_checkout()
    claims = owners(primary)
    refused = False
    for task in tasks:
        spaces = [path for path in namespaces(primary, task) if os.path.lexists(path)]
        if task in claims or not spaces:
            reason = f'active in {claims[task]}' if task in claims else 'unknown'
            print(f'refused {task}: {reason}', file=sys.stderr)
            refused = True
            continue
        if (primary / LEGACY_NOTES / task).is_dir() and not (primary / NAMESPACES[0] / task).is_dir():
            print(f'refused {task}: migrate legacy notes before pruning', file=sys.stderr)
            refused = True
            continue
        for path in spaces:
            shutil.rmtree(path)
        print(f'pruned {task}')
    return 1 if refused else 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest='command', required=True)
    commands.add_parser('setup').add_argument(
        '--task', type=task_id)
    commands.add_parser('records')
    commands.add_parser('prune').add_argument('tasks', nargs='+', type=task_id)
    args = parser.parse_args()
    run = {'setup': lambda: setup(args.task), 'records': records, 'prune': lambda: prune(args.tasks)}
    try:
        return run[args.command]()
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        print(f'FAIL worktree: {error}', file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())
