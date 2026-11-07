#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Exercise linked-worktree setup against temporary primary checkouts."""
import datetime
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
ENV = {**os.environ, 'GIT_CONFIG_GLOBAL': os.devnull, 'GIT_CONFIG_NOSYSTEM': '1'}
SOURCES = ['.gitignore', 'scripts/worktree.py', 'scripts/apple_consumer.py', 'scripts/dependencies.py',
           'dependencies/lock.json', 'dependencies/patches']


def git(cwd, *args):
    return subprocess.run(['git', '-c', 'user.name=test', '-c', 'user.email=test@example.invalid', *args],
                          cwd=cwd, env=ENV, check=True, capture_output=True, text=True).stdout


def write_prefix(prefix, destination, lock):
    library = prefix / 'lib/libfake.dylib'
    library.parent.mkdir(parents=True)
    library.write_bytes(b'fake dylib')
    (prefix / 'manifest.json').write_text(json.dumps({
        'identity': {'destination': destination, 'lock': lock},
        'files': [{'path': 'lib/libfake.dylib', 'sha256': hashlib.sha256(b'fake dylib').hexdigest()}]}))


class WorktreeTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.base = Path(folder.name).resolve()
        self.primary = self.base / 'primary'
        for source in SOURCES:
            target = self.primary / source
            target.parent.mkdir(parents=True, exist_ok=True)
            copy = shutil.copytree if (ROOT / source).is_dir() else shutil.copy2
            copy(ROOT / source, target)
        git(self.base, 'init', '-q', '-b', 'main', self.primary)
        git(self.primary, 'add', '.')
        git(self.primary, 'commit', '-qm', 'initial')
        self.lock = json.loads((ROOT / 'dependencies/lock.json').read_text())
        local = self.primary / '.local'
        (local / 'fixtures').mkdir(parents=True)
        (local / 'fixtures/sample.ts').write_text('fixture')
        (local / 'fixtures.json').write_text('{}')
        (local / 'debug-capture').mkdir()
        (local / 'cache').mkdir()
        (local / 'cache/source.tar.gz').write_bytes(b'archive')
        write_prefix(local / 'prefix/video-owned/macos-arm64', 'macos-arm64', self.lock)
        write_prefix(local / 'prefix/video-owned/ios-arm64', 'ios-arm64', {})

    def add_worktree(self, path):
        path.parent.mkdir(parents=True, exist_ok=True)
        git(self.primary, 'worktree', 'add', '-q', '--detach', path)
        return path

    def setup_worktree(self, worktree, *args):
        result = subprocess.run([sys.executable, worktree / 'scripts/worktree.py', 'setup', *args],
                                cwd=worktree, env=ENV, capture_output=True, text=True)
        states = {}
        for line in result.stdout.splitlines():
            placement, path, rest = line.split(' ', 2)
            if placement != 'namespace':
                states[path] = rest.split(' -> ')[0]
        return result, states

    def run_script(self, checkout, *args):
        return subprocess.run([sys.executable, checkout / 'scripts/worktree.py', *args],
                              cwd=checkout, env=ENV, capture_output=True, text=True)

    def records(self, checkout):
        result = self.run_script(checkout, 'records')
        self.assertEqual(result.returncode, 0, result.stderr)
        return {line.split(' ', 1)[0]: line.split(' ')[1:] for line in result.stdout.splitlines()}

    def test_setup_links_primary_state_and_routes_task_notes_to_primary(self):
        worktree = self.add_worktree(self.base / 'trees/feature')
        result, states = self.setup_worktree(worktree, '--task', 'alpha')
        self.assertEqual(result.returncode, 0, result.stderr)
        local = worktree / '.local'
        self.assertTrue(local.is_dir() and not local.is_symlink())
        self.assertEqual((local / 'fixtures').resolve(), self.primary / '.local/fixtures')
        self.assertEqual((local / 'fixtures/sample.ts').read_text(), 'fixture')
        self.assertEqual((local / 'fixtures.json').resolve(), self.primary / '.local/fixtures.json')
        self.assertEqual((local / 'cache/source.tar.gz').read_bytes(), b'archive')
        self.assertEqual((local / 'cache').resolve(), self.primary / '.local/cache')
        self.assertEqual(states['.local/tools'], 'absent')
        self.assertFalse(os.path.lexists(local / 'tools'))
        prefixes = local / 'prefix/video-owned'
        self.assertEqual((prefixes / 'macos-arm64').resolve(),
                         self.primary / '.local/prefix/video-owned/macos-arm64')
        self.assertFalse(os.path.lexists(prefixes / 'ios-arm64'))
        self.assertTrue(states['.local/prefix/video-owned/ios-arm64'].startswith('own:'))
        self.assertFalse(os.path.lexists(prefixes / 'ios-simulator-arm64'))
        self.assertTrue(states['.local/prefix/video-owned/ios-simulator-arm64'].startswith('own:'))

        (worktree / '.local/agent/notes.md').write_text('notes')
        (local / 'reports/report.json').write_text('{}')
        self.assertEqual((self.primary / '.local/agent/worktrees/alpha/notes.md').read_text(), 'notes')
        self.assertEqual((self.primary / '.local/worktrees/alpha/reports/report.json').read_text(), '{}')
        self.assertEqual(git(worktree, 'status', '--porcelain'), '')

        before = sorted(str(p) for p in worktree.rglob('*'))
        rerun, rerun_states = self.setup_worktree(worktree)
        self.assertEqual(rerun.returncode, 0, rerun.stderr)
        self.assertNotIn('linked', rerun_states.values())
        self.assertEqual(sorted(str(p) for p in worktree.rglob('*')), before)

    def test_task_id_collision_is_refused_without_touching_the_earlier_task(self):
        first = self.add_worktree(self.base / 'a/shared-name')
        second = self.add_worktree(self.base / 'b/shared-name')
        result, _ = self.setup_worktree(first)
        self.assertEqual(result.returncode, 0, result.stderr)
        task = f'{datetime.date.today().isoformat()}-shared-name'
        (first / '.local/agent/notes.md').write_text('first')

        collided, states = self.setup_worktree(second)
        self.assertNotEqual(collided.returncode, 0)
        self.assertEqual(states['.local/agent'], 'collision')
        self.assertIn('--task', collided.stderr)
        self.assertFalse(os.path.lexists(second / '.local/agent'))
        self.assertFalse(os.path.lexists(second / '.local/reports'))
        self.assertEqual((self.primary / '.local/agent/worktrees' / task / 'notes.md').read_text(), 'first')

        fresh, _ = self.setup_worktree(second, '--task', 'second')
        self.assertEqual(fresh.returncode, 0, fresh.stderr)
        self.assertEqual((second / '.local/agent').resolve(), self.primary / '.local/agent/worktrees/second')

    def test_a_hand_made_link_resumes_an_existing_task(self):
        notes = self.primary / '.local/agent/worktrees/resume'
        notes.mkdir(parents=True)
        (notes / 'earlier.md').write_text('earlier')
        worktree = self.add_worktree(self.base / 'resume')
        (worktree / '.local').mkdir()
        (worktree / '.local/agent').symlink_to(notes)
        result, states = self.setup_worktree(worktree, '--task', 'resume')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(states['.local/agent'], 'ok')
        self.assertEqual((worktree / '.local/agent/earlier.md').read_text(), 'earlier')
        self.assertEqual((worktree / '.local/reports').resolve(),
                         self.primary / '.local/worktrees/resume/reports')

    def test_legacy_claim_protects_reports_until_notes_are_migrated(self):
        with (self.primary / '.git/info/exclude').open('a') as exclude:
            exclude.write('/.superpowers\n')
        worktree = self.add_worktree(self.base / 'legacy')
        legacy = self.primary / '.superpowers/worktrees/old'
        legacy.mkdir(parents=True)
        (worktree / '.superpowers').symlink_to(legacy)
        reports = self.primary / '.local/worktrees/old/reports'
        reports.mkdir(parents=True)
        self.assertEqual(self.records(self.primary)['old'][0], 'active')
        self.assertEqual(self.run_script(self.primary, 'prune', 'old').returncode, 1)
        result, _ = self.setup_worktree(worktree)
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse(os.path.lexists(worktree / '.local/agent'))
        self.assertTrue(reports.is_dir())
        git(self.primary, 'worktree', 'remove', worktree)
        self.assertNotEqual(self.run_script(self.primary, 'prune', 'old').returncode, 0)
        fresh = self.add_worktree(self.base / 'fresh')
        result, _ = self.setup_worktree(fresh, '--task', 'old')
        self.assertNotEqual(result.returncode, 0)
        self.assertTrue(reports.is_dir())

    def test_existing_worktree_state_is_a_conflict_and_left_unchanged(self):
        worktree = self.add_worktree(self.base / 'conflict')
        (worktree / '.local/fixtures').mkdir(parents=True)
        (worktree / '.local/fixtures/own.ts').write_text('own')
        result, states = self.setup_worktree(worktree, '--task', 'conflict')
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(states['.local/fixtures'], 'conflict')
        self.assertFalse((worktree / '.local/fixtures').is_symlink())
        self.assertEqual((worktree / '.local/fixtures/own.ts').read_text(), 'own')

    def test_stale_prefix_link_is_removed_but_primary_prefix_kept(self):
        worktree = self.add_worktree(self.base / 'stale')
        result, _ = self.setup_worktree(worktree, '--task', 'stale')
        self.assertEqual(result.returncode, 0, result.stderr)
        link = worktree / '.local/prefix/video-owned/macos-arm64'
        self.assertTrue(link.is_symlink())

        primary_prefix = self.primary / '.local/prefix/video-owned/macos-arm64'
        manifest = json.loads((primary_prefix / 'manifest.json').read_text())
        manifest['identity']['lock'] = {**self.lock, 'schema': 0}
        (primary_prefix / 'manifest.json').write_text(json.dumps(manifest))
        rerun, states = self.setup_worktree(worktree, '--task', 'stale')
        self.assertEqual(rerun.returncode, 0, rerun.stderr)
        self.assertTrue(states['.local/prefix/video-owned/macos-arm64'].startswith('unlinked'))
        self.assertFalse(os.path.lexists(link))
        self.assertEqual((primary_prefix / 'lib/libfake.dylib').read_bytes(), b'fake dylib')

    def test_plain_worktree_remove_keeps_primary_state(self):
        worktree = self.add_worktree(self.base / 'removable')
        result, _ = self.setup_worktree(worktree, '--task', 'removable')
        self.assertEqual(result.returncode, 0, result.stderr)
        (worktree / '.local/agent/notes.md').write_text('keep')
        (worktree / '.local/build').mkdir()
        (worktree / '.local/build/object.o').write_text('disposable')

        git(self.primary, 'worktree', 'remove', worktree)
        self.assertFalse(worktree.exists())
        self.assertEqual((self.primary / '.local/fixtures/sample.ts').read_text(), 'fixture')
        self.assertTrue((self.primary / '.local/prefix/video-owned/macos-arm64/manifest.json').is_file())
        self.assertEqual((self.primary / '.local/agent/worktrees/removable/notes.md').read_text(), 'keep')
        self.assertTrue((self.primary / '.local/worktrees/removable/reports').is_dir())

    def test_records_show_a_live_task_as_active_and_a_removed_one_as_finished(self):
        worktree = self.add_worktree(self.base / 'recorded')
        result, _ = self.setup_worktree(worktree, '--task', 'recorded')
        self.assertEqual(result.returncode, 0, result.stderr)
        (worktree / '.local/agent/summary.md').write_text('done')
        for checkout in (self.primary, worktree):
            fields = self.records(checkout)['recorded']
            self.assertEqual(fields[0], 'active')
            self.assertIn('summary=yes', fields)
            self.assertEqual(fields[-1], str(worktree))

        git(self.primary, 'worktree', 'remove', worktree)
        fields = self.records(self.primary)['recorded']
        self.assertEqual(fields[0], 'finished')
        self.assertEqual(fields[1], 'notes=4B')
        self.assertTrue(fields[-1].startswith('summary='))

    def test_prune_refuses_active_and_unknown_tasks(self):
        worktree = self.add_worktree(self.base / 'busy')
        result, _ = self.setup_worktree(worktree, '--task', 'busy')
        self.assertEqual(result.returncode, 0, result.stderr)
        (worktree / '.local/agent/notes.md').write_text('busy')
        for task in ('busy', 'missing'):
            pruned = self.run_script(self.primary, 'prune', task)
            self.assertEqual(pruned.returncode, 1, task)
            self.assertIn(task, pruned.stderr)
        self.assertEqual((worktree / '.local/agent/notes.md').read_text(), 'busy')
        self.assertTrue((self.primary / '.local/worktrees/busy/reports').is_dir())

    def test_prune_deletes_both_namespaces_of_a_finished_task_but_not_linked_targets(self):
        keep = self.add_worktree(self.base / 'keep')
        gone = self.add_worktree(self.base / 'gone')
        for worktree, task in ((keep, 'keep'), (gone, 'gone')):
            result, _ = self.setup_worktree(worktree, '--task', task)
            self.assertEqual(result.returncode, 0, result.stderr)
        (gone / '.local/agent/notes.md').write_text('notes')
        (gone / '.local/agent/fixtures').symlink_to(self.primary / '.local/fixtures')
        (gone / '.local/reports/fixture.ts').symlink_to(self.primary / '.local/fixtures/sample.ts')
        git(self.primary, 'worktree', 'remove', gone)

        pruned = self.run_script(keep, 'prune', 'gone', 'keep')
        self.assertEqual(pruned.returncode, 1)
        self.assertIn('pruned gone', pruned.stdout)
        self.assertFalse(os.path.lexists(self.primary / '.local/agent/worktrees/gone'))
        self.assertFalse(os.path.lexists(self.primary / '.local/worktrees/gone'))
        self.assertEqual((self.primary / '.local/fixtures/sample.ts').read_text(), 'fixture')
        self.assertTrue((self.primary / '.local/agent/worktrees/keep').is_dir())
        self.assertEqual(set(self.records(self.primary)), {'keep'})

    def test_primary_checkout_is_refused(self):
        result, _ = self.setup_worktree(self.primary, '--task', 'primary')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('linked worktree', result.stderr)
        self.assertFalse(os.path.lexists(self.primary / '.local/agent'))

    def test_task_id_must_be_a_plain_name(self):
        worktree = self.add_worktree(self.base / 'naming')
        for task in ['.hidden', 'a/b', '']:
            result, _ = self.setup_worktree(worktree, '--task', task)
            self.assertNotEqual(result.returncode, 0, task)
            self.assertNotEqual(self.run_script(worktree, 'prune', task).returncode, 0, task)
        self.assertTrue((self.primary / '.local/fixtures/sample.ts').is_file())
        self.assertFalse(os.path.lexists(worktree / '.local/agent'))


if __name__ == '__main__':
    unittest.main()
