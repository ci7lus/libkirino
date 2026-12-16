# SPDX-License-Identifier: MPL-2.0
import json
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'scripts'))
import sdk_sbom


class SBOMTests(unittest.TestCase):
    def test_roundtrip_and_reject_duplicate(self):
        with tempfile.TemporaryDirectory() as tmp:
            package = Path(tmp)
            (package / 'Provenance/dependencies').mkdir(parents=True)
            lock = {'ffmpeg': {'version': '9.0.2', 'revision': 'e' * 40, 'sha256': 'f' * 64,
                               'url': 'https://example.org/ffmpeg.tar.xz',
                               'license': 'LGPL-2.1-or-later', 'patches': []}}
            (package / 'Provenance/dependencies/lock.json').write_text(json.dumps({'dependencies': lock}))
            (package / sdk_sbom.MTREE).write_text('#mtree\n')
            (package / sdk_sbom.SOURCE_ARCHIVE).write_bytes(b'source')
            destinations = {'macos-arm64': {'prefixManifestSHA256': 'a' * 64, 'target': 'arm64-apple-macos', 'minimumOS': '15.4', 'sdkVersion': '26.0'}}
            destinations['ios-arm64'] = dict(destinations['macos-arm64'], target='arm64-apple-ios',
                                                minimumOS='18.4')
            source = {'path': sdk_sbom.SOURCE_ARCHIVE, 'sha256': sdk_sbom.digest(package / sdk_sbom.SOURCE_ARCHIVE), 'revision': 'b' * 40, 'dirty': True}
            sdk_sbom.write_sbom(package, SimpleNamespace(version='1.2.3', build=4, tag='v1.2.3'), 'b' * 40, source, destinations, {'KirinoAVCodec': 'libavcodec.62.dylib'})
            result = sdk_sbom.read_sbom(package)
            self.assertEqual(result.build_revision, 'b' * 40)
            self.assertEqual(result.document_sha256, sdk_sbom.digest(package / sdk_sbom.SBOM))
            self.assertEqual((result.version, result.build, result.revision, result.dirty), ('1.2.3', 4, 'b' * 40, True))
            self.assertEqual(result.destinations, destinations)
            self.assertEqual(result.native_targets, {'KirinoAVCodec': 'libavcodec.62.dylib'})
            path = package / sdk_sbom.SBOM
            graph = json.loads(path.read_text())
            names = {node.get('name') for node in graph['@graph']}
            self.assertIn('macos-arm64/KirinoMediaReader.framework', names)
            self.assertNotIn('ios-arm64/KirinoMediaReader.framework', names)
            reader = next(node for node in graph['@graph'] if node.get('name') == 'KirinoMediaReader')
            deps = next(node for node in graph['@graph'] if node.get('from') == reader['spdxId']
                        and node.get('relationshipType') == 'dependsOn')
            original = deps['to']
            deps['to'] = [reader['spdxId']]
            path.write_text(json.dumps(graph))
            with self.assertRaisesRegex(ValueError, 'reader dependencies'):
                sdk_sbom.read_sbom(package)
            deps['to'] = original
            build = next(node for node in graph['@graph'] if node.get('build_buildType', '').endswith('/native-slice'))
            build['build_parameter'].append({'type': 'DictionaryEntry', 'key': 'prefixManifestSHA256', 'value': 'd' * 64})
            path.write_text(json.dumps(graph))
            with self.assertRaisesRegex(ValueError, 'destination parameters'):
                sdk_sbom.read_sbom(package)
            build['build_parameter'].pop()
            revision = next(node for node in graph['@graph'] if node.get('name') == 'libkirino build source revision')
            location = revision['software_downloadLocation']
            revision['software_downloadLocation'] = location + 'wrong'
            path.write_text(json.dumps(graph))
            with self.assertRaisesRegex(ValueError, 'revision URI'):
                sdk_sbom.read_sbom(package)
            revision['software_downloadLocation'] = location
            graph['@graph'].append(graph['@graph'][-1])
            path.write_text(json.dumps(graph))
            with self.assertRaisesRegex(ValueError, 'duplicate'):
                sdk_sbom.read_sbom(package)

    def test_release_preserves_build_revision_and_remote_source_name(self):
        with tempfile.TemporaryDirectory() as tmp:
            package = Path(tmp)
            (package / 'Provenance/dependencies').mkdir(parents=True)
            (package / 'Provenance/dependencies/lock.json').write_text('{"dependencies": {}}')
            (package / sdk_sbom.MTREE).write_text('#mtree\n')
            (package / sdk_sbom.SOURCE_ARCHIVE).write_bytes(b'source')
            source = {'path': 'KirinoPlayer-v1.2.3-Source.tar.xz', 'sha256': sdk_sbom.digest(package / sdk_sbom.SOURCE_ARCHIVE), 'revision': 'b' * 40, 'dirty': False}
            result = sdk_sbom.write_sbom(package, SimpleNamespace(version='1.2.3', build=4, tag='v1.2.3'), 'c' * 40, source, {}, {}, checksums={'KirinoAppleBridge': 'd' * 64})
            self.assertEqual(result.build_revision, 'c' * 40)
            self.assertEqual(result.revision, 'b' * 40)
            self.assertEqual(result.release_tag, 'v1.2.3')
            graph = json.loads((package / sdk_sbom.SBOM).read_text())['@graph']
            self.assertTrue(any(node.get('software_downloadLocation', '').endswith('/' + source['path']) for node in graph))
            sbom = package / sdk_sbom.SBOM
            original = package / 'original.jsonld'
            sbom.rename(original)
            sbom.symlink_to(original.name)
            with self.assertRaisesRegex(ValueError, 'SBOM.spdx.jsonld'):
                sdk_sbom.read_sbom(package)
