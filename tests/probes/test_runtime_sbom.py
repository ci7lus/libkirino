# SPDX-License-Identifier: MPL-2.0
import json
import plistlib
import shutil
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
API = ROOT / 'apple/Sources/KirinoPlayer/Information/KirinoSDK.swift'
sys.path.insert(0, str(ROOT / 'scripts'))
import apple_package
import sdk_sbom
from dependencies import DESTINATIONS


class RuntimeSBOMTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.lock = self.root / 'lock.json'
        self.lock.write_text(json.dumps({'dependencies': {
            'ffmpeg': {'version': '9.0.2', 'revision': 'e' * 40, 'sha256': 'f' * 64,
                       'url': 'https://example.org/ffmpeg.tar.xz',
                       'license': 'LGPL-2.1-or-later',
                       'patches': [{'path': 'patches/fix.patch', 'sha256': 'a' * 64}]},
            'libaribcaption': {'version': 'b62-test', 'revision': 'd' * 40, 'sha256': 'c' * 64,
                              'url': 'https://example.org/libaribcaption.tar.gz',
                              'license': 'MIT AND ISC AND Zlib AND LicenseRef-Solar-MD5',
                              'patches': []},
        }}))
        self.solar = self.root / 'md5.c'
        self.solar.write_text('/* Solar-MD5 test notice */\nint implementation;\n')
        self.version = apple_package.SDKVersion('0.1.0', 1)
        self.source = {'revision': 'b' * 40, 'dirty': False, 'files': {}}

    def document(self):
        return sdk_sbom.runtime_sbom(self.version, self.source, self.lock, self.solar)

    def test_dirty_source_identifies_the_snapshot_without_linking_to_clean_sources(self):
        self.source['dirty'] = True

        def source_version(sha):
            self.source['files']['value.cpp'] = {'sha256': sha, 'mode': 0o644}
            graph = json.loads(self.document())['@graph']
            source = next(node for node in graph if node.get('name') == 'libkirino build source revision')
            self.assertNotIn('software_downloadLocation', source)
            return source['software_packageVersion']

        first = source_version('1' * 64)
        self.assertRegex(first, r'^b{40}-dirty\.[0-9a-f]{64}$')
        self.assertEqual(first, source_version('1' * 64))
        self.assertNotEqual(first, source_version('2' * 64))

    def test_runtime_document_preserves_licenses_without_self_hashes(self):
        document = json.loads(self.document())
        self.assertEqual(document['@context'], sdk_sbom.CONTEXT)
        graph = document['@graph']
        nodes = {node['spdxId']: node for node in graph if 'spdxId' in node}
        root = next(node for node in graph if node['type'] == 'software_Sbom')['rootElement'][0]
        self.assertEqual((nodes[root]['name'], nodes[root]['software_packageVersion']), ('KirinoPlayer', '0.1.0'))
        upstream = {node['name']: node['spdxId'] for node in graph if node['type'] == 'software_Package'
                    and '/upstream/' in node.get('spdxId', '')}
        self.assertEqual(set(upstream), {'ffmpeg', 'libaribcaption'})
        self.assertTrue(any(node.get('name') == 'node-aribts/src/char_table.ts' for node in graph))
        licenses = [nodes[target]['simplelicensing_licenseExpression'] for edge in graph
                    if edge.get('relationshipType') == 'hasDeclaredLicense'
                    and edge['from'] == upstream['libaribcaption'] for target in edge['to']]
        self.assertEqual(licenses, ['MIT AND ISC AND Zlib AND LicenseRef-Solar-MD5'])
        custom = next(node for node in graph if node['type'] == 'expandedlicensing_CustomLicense')
        self.assertEqual(custom['simplelicensing_licenseText'], '/* Solar-MD5 test notice */')
        self.assertTrue(any(node.get('name') == 'patches/fix.patch' for node in graph))
        revision = next(node for node in graph if node.get('name') == 'libkirino build source revision')
        self.assertTrue(any(edge.get('relationshipType') == 'hasPrerequisite' and edge['from'] == root
                            and revision['spdxId'] in edge['to'] for edge in graph))
        self.assertEqual(revision['software_packageVersion'], 'b' * 40)
        self.assertEqual(revision['software_downloadLocation'], sdk_sbom.REPOSITORY + '/tree/' + 'b' * 40)
        self.assertFalse(any(node.get('name') in {sdk_sbom.MTREE, sdk_sbom.SOURCE_ARCHIVE, sdk_sbom.SBOM}
                             for node in graph))
        self.assertNotIn('build_Build', {node['type'] for node in graph})
        for node in graph:
            for key in ('to', 'rootElement', 'element', 'createdBy'):
                for target in node.get(key, []):
                    self.assertIn(target, nodes)
            if 'from' in node:
                self.assertIn(node['from'], nodes)

    def test_each_signed_framework_slice_carries_readable_runtime_sbom(self):
        document = self.document()
        source = self.root / 'probe.c'
        source.write_text('int kirino_runtime_sbom_test(void) { return 1; }\n')
        for destination, (sdk, triple, _) in DESTINATIONS.items():
            with self.subTest(destination=destination):
                folder = self.root / destination
                framework = folder / 'KirinoAppleBridge.framework'
                framework.mkdir(parents=True)
                apple_package.bridge_headers(framework)
                subprocess.run(['xcrun', '--sdk', sdk, 'clang', '-dynamiclib', '-target', triple,
                                source, '-o', framework / 'KirinoAppleBridge',
                                '-Wl,-headerpad_max_install_names',
                                '-Wl,-install_name,@rpath/KirinoAppleBridge.framework/KirinoAppleBridge'], check=True)
                apple_package.finish_framework(framework, destination, {}, folder / 'package.log',
                                               self.version, sbom=document)
                resource = framework / ('Resources' if sdk == 'macosx' else '') / sdk_sbom.SBOM
                self.assertEqual(resource.read_bytes(), document)
                subprocess.run(['codesign', '--verify', '--strict', framework], check=True)
                sdk_path = subprocess.check_output(
                    ['xcrun', '--sdk', sdk, '--show-sdk-path'], text=True).strip()
                subprocess.run(['swiftc', '-typecheck', '-swift-version', '6', '-warnings-as-errors',
                                '-target', triple, '-sdk', sdk_path, API], check=True)
                if destination == 'macos-arm64':
                    self.verify_swiftpm(folder, framework, document)
                    self.verify_swift_api(folder, document)

    @staticmethod
    def consumer_source():
        return '''import Foundation
@main struct Consumer {
    static func main() throws {
        if CommandLine.arguments[1] == "--missing" {
            do {
                _ = try KirinoSDK.sbomData()
                fatalError("Missing SBOM did not throw")
            } catch let error as CocoaError {
                precondition(error.code == .fileReadNoSuchFile)
            }
            return
        }
        let data = try KirinoSDK.sbomData()
        try data.write(to: URL(fileURLWithPath: CommandLine.arguments[1]))
    }
}
'''

    def verify_swift_api(self, folder, document):
        consumer = folder / 'Consumer.swift'
        consumer.write_text(self.consumer_source())
        executable = folder / 'consumer'
        subprocess.run(['swiftc', '-parse-as-library', '-swift-version', '6', '-warnings-as-errors',
                        '-target', 'arm64-apple-macos15.4',
                        '-module-cache-path', folder / 'module-cache', '-F', folder,
                        API, consumer, '-framework', 'KirinoAppleBridge',
                        '-Xlinker', '-rpath', '-Xlinker', '@executable_path', '-o', executable], check=True)
        output = folder / 'copied.spdx.jsonld'
        subprocess.run([executable, output], check=True)
        self.assertEqual(output.read_bytes(), document)
        moved = self.root / 'relocated-consumer'
        shutil.move(folder, moved)
        subprocess.run([moved / 'consumer', moved / 'relocated.spdx.jsonld'], check=True)
        self.assertEqual((moved / 'relocated.spdx.jsonld').read_bytes(), document)
        framework = moved / 'KirinoAppleBridge.framework'
        (framework / 'Resources' / sdk_sbom.SBOM).unlink()
        subprocess.run(['codesign', '--force', '--sign', '-', '--timestamp=none', framework], check=True)
        subprocess.run([moved / 'consumer', '--missing'], check=True)

    def verify_swiftpm(self, folder, framework, document):
        sdk = folder / 'SDK'
        artifact = sdk / 'Artifacts/KirinoAppleBridge.xcframework'
        shutil.copytree(framework, artifact / 'macos-arm64/KirinoAppleBridge.framework', symlinks=True)
        (artifact / 'Info.plist').write_bytes(plistlib.dumps({
            'CFBundlePackageType': 'XFWK', 'XCFrameworkFormatVersion': '1.0',
            'AvailableLibraries': [{'LibraryIdentifier': 'macos-arm64',
                                   'LibraryPath': 'KirinoAppleBridge.framework',
                                   'SupportedArchitectures': ['arm64'], 'SupportedPlatform': 'macos'}],
        }))
        (sdk / 'Package.swift').write_text(apple_package.package_manifest({}))
        source = sdk / 'Sources/KirinoPlayer'
        source.mkdir(parents=True)
        shutil.copy2(API, source)
        shutil.copytree(ROOT / 'apple/Sources/KirinoPlayer/Output/Shaders', source / 'Output/Shaders')
        shutil.copy2(ROOT / 'apple/Sources/KirinoPlayer/PrivacyInfo.xcprivacy', source)
        consumer = folder / 'SwiftPMConsumer'
        consumer_source = consumer / 'Sources/Consumer/main.swift'
        consumer_source.parent.mkdir(parents=True)
        consumer_source.write_text('import KirinoPlayer\n' + self.consumer_source())
        (consumer / 'Package.swift').write_text('''// swift-tools-version: 6.0
import PackageDescription
let package = Package(
    name: "Consumer", platforms: [.macOS("15.4")],
    dependencies: [.package(name: "KirinoPlayer", path: "../SDK")],
    targets: [.executableTarget(name: "Consumer", dependencies: [
        .product(name: "KirinoPlayer", package: "KirinoPlayer")])])
''')
        command = ['swift', 'build', '--package-path', consumer, '--scratch-path', folder / 'spm-build',
                   '--build-system', 'native', '--disable-sandbox']
        subprocess.run(command, check=True)
        binary_path = subprocess.check_output([*command, '--show-bin-path'], text=True).strip()
        output = folder / 'swiftpm.spdx.jsonld'
        subprocess.run([Path(binary_path) / 'Consumer', output], check=True)
        self.assertEqual(output.read_bytes(), document)

    def test_missing_framework_does_not_use_main_bundle(self):
        (self.root / sdk_sbom.SBOM).write_bytes(self.document())
        consumer = self.root / 'Consumer.swift'
        consumer.write_text(self.consumer_source())
        executable = self.root / 'consumer'
        subprocess.run(['swiftc', '-parse-as-library', '-swift-version', '6', '-warnings-as-errors',
                        '-target', 'arm64-apple-macos15.4', API, consumer,
                        '-module-cache-path', self.root / 'module-cache', '-o', executable], check=True)
        subprocess.run([executable, '--missing'], check=True)
