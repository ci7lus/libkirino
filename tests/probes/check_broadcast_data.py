#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Check measured broadcast workload, bounded ownership and playback isolation."""
import argparse
import hashlib
import json
from pathlib import Path


def check(report, mode):
    assert report['schema'] == 1 and report['scenario'] == 'broadcast-data'
    assert report['mode'] == mode and report['status'] == 'completed', report.get('failure')
    assert len(report['sourceSHA256']) == 64 and report['runtimeImages']
    assert all(len(item['sha256']) == 64 for item in report['runtimeImages'])
    final = report['final']
    assert final['scope']['moduleCount'] == 128 and final['scope']['resourceCount'] == 2048
    assert final['retained']['totalChargedBytes'] <= 64 * 1024 * 1024
    assert final['retained']['copiedBytes'] <= 16 * 1024 * 1024
    assert final['retained']['totalChargedBytes'] == final['retained']['nativeStorageBytes'] + final['retained']['copiedBytes']
    categories = ['controlBytes', 'metadataStorageBytes', 'wireBytes', 'expandedBytes', 'ingressBytes', 'rawBytes', 'eventBytes', 'copiedBytes']
    assert sum(final['retained'][key] for key in categories) == final['retained']['totalChargedBytes']
    assert final['handoffCalls'] > 0 and final['native']['ingressCopyBytes'] > 0
    assert not report['observedGap']
    assert final['handoffP99UpperBoundNanoseconds'] <= 1_000_000
    assert final['coordinatorHandling']['samples'] > 0
    assert final['coordinatorHandling']['p99UpperBoundNanoseconds'] <= 2_000_000
    before, after = report['beforePoll'], report['afterPoll']
    for key in ['swiftMetadataConversions', 'metadataCopyBytes', 'bodyCopyBytes', 'cacheKeyHashTargets', 'cacheKeyEqualityTargets']:
        assert before[key] == after[key], ('unchanged poll did work', key)
    for key in ['resourceDescriptorBuilds', 'collectionBuild', 'indexBuild', 'moduleMetadataCopies', 'resourceMetadataCopies', 'resourceComparisons', 'moduleVisits', 'changeVisits']:
        assert before['native'][key] == after['native'][key], ('unchanged native work', key)
    if mode == 'collection':
        assert final['swiftMetadataConversions'] == 0 and final['bodyCopyBytes'] == 0
    else:
        assert report['fullMetadataMilliseconds'] <= 500
        assert final['swiftMetadataConversions'] >= 2048
    if mode == 'bodies':
        assert report['bodyByteCounts'] == [1024] * 2048
        expected = [hashlib.sha256(bytes([(module + resource) & 255]) * 1024).hexdigest()
                    for module in range(128) for resource in range(16)]
        assert report['bodyHashes'] == expected
        assert final['bodyCopyBytes'] == 2048 * 1024
    else:
        assert final['bodyCopyBytes'] == 0
    if mode == 'isolation':
        assert report['heldGroups'] > 0
        assert report['audioFramesAfter'] > report['audioFramesBefore']
        assert report['pauseMilliseconds'] <= 500 and report['cancelMilliseconds'] <= 500
        assert report['oldEpochAcquisitions'] == 0
        assert final['retained']['reservations'] == 0 and final['retained']['waiters'] == 0
    return True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--report', required=True, type=Path)
    parser.add_argument('--mode', required=True, choices=['collection', 'metadata', 'bodies', 'isolation'])
    args = parser.parse_args()
    try:
        check(json.loads(args.report.read_text()), args.mode)
    except (AssertionError, KeyError, TypeError, ValueError, OSError) as error:
        parser.exit(1, f'FAIL broadcast-data: {error}\n')
    print(f'PASS broadcast-data {args.mode}')


if __name__ == '__main__':
    main()
