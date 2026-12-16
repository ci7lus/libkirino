# SPDX-License-Identifier: MPL-2.0
"""SPDX 3.0.1 SDK graph and its packaging projection."""
from dataclasses import dataclass
from datetime import datetime, timezone
import hashlib
import json
from pathlib import Path
import re
from urllib.parse import quote
from uuid import uuid4

from dependencies import digest
from verify_arib_gaiji_table import EXPECTED_SOURCE_REVISION, EXPECTED_SOURCE_SHA256

SBOM = 'SBOM.spdx.jsonld'
MTREE = 'Package.mtree'
SOURCE_ARCHIVE = 'CorrespondingSource.tar.xz'
CONTEXT = 'https://spdx.org/rdf/3.0.1/spdx-context.jsonld'
REPOSITORY = 'https://github.com/ci7lus/libkirino'
BRIDGE = 'KirinoAppleBridge'
READER = 'KirinoMediaReader'


def first_party_targets(destinations):
    return [BRIDGE, READER] if any(d.startswith('macos-') for d in destinations) else [BRIDGE]


def reader_dependencies(native_targets):
    # Only the player's deinterlacer uses avfilter.
    return sorted(name for name, dylib in native_targets.items()
                  if not re.fullmatch(r'libavfilter(?:\.\d+)*\.dylib', dylib))


DYLIB_DEPENDENCIES = {'libavcodec.dylib': 'ffmpeg', 'libavformat.dylib': 'ffmpeg',
    'libavutil.dylib': 'ffmpeg', 'libavfilter.dylib': 'ffmpeg',
    'libswscale.dylib': 'ffmpeg', 'libswresample.dylib': 'ffmpeg',
    'libaribcaption.dylib': 'libaribcaption', 'libaribtlv.dylib': 'libaribtlv',
    'libpng16.dylib': 'libpng', 'libplutovg.dylib': 'plutovg', 'libplutosvg.dylib': 'plutosvg'}


@dataclass(frozen=True)
class SDKRecord:
    version: str
    build: int
    build_revision: str
    revision: str
    dirty: bool
    release_tag: str | None
    destinations: dict
    native_targets: dict
    source_sha256: str
    mtree_sha256: str
    document_sha256: str


def _hash(value):
    if not isinstance(value, str) or not re.fullmatch('[0-9a-f]{64}', value):
        raise ValueError('invalid SHA-256 in SDK SBOM')
    return {'type': 'Hash', 'algorithm': 'sha256', 'hashValue': value}


def _parameters(values):
    return [{'type': 'DictionaryEntry', 'key': key, 'value': str(value)} for key, value in sorted(values.items())]


class _Graph:
    def __init__(self):
        self.namespace = f'{REPOSITORY}/spdx/{uuid4()}/'
        self.nodes = []

    def add(self, key, kind, name=None, **fields):
        identifier = self.namespace + quote(key, safe='/')
        node = {'type': kind, 'spdxId': identifier, 'creationInfo': '_:creationInfo', **fields}
        if name is not None:
            node['name'] = name
        self.nodes.append(node)
        return identifier

    def relationship(self, kind, origin, targets):
        if targets:
            scoped = kind in {'hasInput', 'hasOutput', 'invokedBy'}
            return self.add(f'relationship/{len(self.nodes)}', 'LifecycleScopedRelationship' if scoped else 'Relationship',
                            relationshipType=kind, **({'scope': 'build'} if scoped else {}),
                            **{'from': origin, 'to': list(targets)})

    def file(self, key, name, sha=None, **fields):
        if sha is not None:
            fields['verifiedUsing'] = [_hash(sha)]
        kind = 'software_Package' if 'software_downloadLocation' in fields else 'software_File'
        return self.add(key, kind, name, **fields)

    def license_for(self, element, expression):
        license_id = self.add(f'license/{len(self.nodes)}', 'simplelicensing_LicenseExpression',
                              simplelicensing_licenseExpression=expression)
        self.relationship('hasDeclaredLicense', element, [license_id])


def _new_graph():
    graph = _Graph()
    agent = graph.add('agent', 'Organization', 'libkirino SDK build')
    graph.nodes.insert(0, {'type': 'CreationInfo', '@id': '_:creationInfo', 'specVersion': '3.0.1',
                          'created': datetime.now(timezone.utc).isoformat(timespec='seconds').replace('+00:00', 'Z'),
                          'createdBy': [agent]})
    return graph, agent


def _dependencies(graph, lock_path, source_revision, source_node, solar_path):
    nodes, add = graph.nodes, graph.add
    relationship, file, license_for = graph.relationship, graph.file, graph.license_for
    lock_path = Path(lock_path)
    lock_node = file('lock', 'Provenance/dependencies/lock.json', digest(lock_path))
    lock = json.loads(lock_path.read_text())
    upstream = {}
    for name, dependency in sorted(lock['dependencies'].items()):
        origin = add(f'upstream/{name}', 'software_Package', name,
                     software_packageVersion=dependency['version'])
        license_for(origin, dependency['license'])
        archive = file(f'archive/{name}', dependency['url'].rsplit('/', 1)[-1], dependency['sha256'],
                       software_downloadLocation=dependency['url'])
        original = add(f'revision/{name}', 'software_Package', name + ' upstream revision',
                       software_packageVersion=dependency['revision'])
        relationship('hasDistributionArtifact', original, [archive])
        patches = [file(f'patch/{name}/{index}', patch['path'], patch['sha256'])
                   for index, patch in enumerate(dependency['patches'])]
        relationship('hasPrerequisite', origin, [original, lock_node])
        relationship('patchedBy', origin, patches)
        if source_node is not None:
            relationship('contains', source_node, [archive, *patches])
        upstream[name] = origin
    if 'libaribcaption' in upstream:
        if solar_path is None or not solar_path.is_file():
            raise ValueError('missing Solar-MD5 license source')
        text = solar_path.read_text()
        notice = text[:text.index('*/') + 2] if '*/' in text else text
        custom = add('license/Solar-MD5', 'expandedlicensing_CustomLicense', 'LicenseRef-Solar-MD5',
                     simplelicensing_licenseText=notice)
        for node in nodes:
            if node['type'] == 'simplelicensing_LicenseExpression' and 'LicenseRef-Solar-MD5' in node['simplelicensing_licenseExpression']:
                node['simplelicensing_customIdToUri'] = [{'type': 'DictionaryEntry', 'key': 'LicenseRef-Solar-MD5', 'value': custom}]
    arib_source = file('arib/source', 'node-aribts/src/char_table.ts',
                       EXPECTED_SOURCE_SHA256,
                       software_downloadLocation=f'https://raw.githubusercontent.com/Chinachu/node-aribts/{EXPECTED_SOURCE_REVISION}/src/char_table.ts')
    table = file('arib/table', 'core/src/si/arib_gaiji_table.hpp')
    license_for(arib_source, 'MIT')
    license_for(table, 'MIT')
    relationship('hasPrerequisite', table, [arib_source])
    relationship('contains', source_revision, [table])
    return upstream, lock_node, table


def _document_bytes(graph, product, title):
    nodes = graph.nodes
    profiles = ['core', 'software', 'simpleLicensing', 'expandedLicensing']
    if any(node['type'] == 'build_Build' for node in nodes):
        profiles.insert(2, 'build')
    bom = graph.add('sbom', 'software_Sbom', 'KirinoPlayer SBOM', rootElement=[product],
                    element=[node['spdxId'] for node in nodes if 'spdxId' in node],
                    profileConformance=profiles)
    graph.relationship('describes', bom, [product])
    graph.add('document', 'SpdxDocument', title, profileConformance=profiles,
              rootElement=[bom], element=[node['spdxId'] for node in nodes if 'spdxId' in node])
    return (json.dumps({'@context': CONTEXT, '@graph': nodes}, indent=2) + '\n').encode('utf-8')


def runtime_sbom(version, snapshot, lock_path, solar_path=None):
    graph, _ = _new_graph()
    product = graph.add('sdk', 'software_Package', 'KirinoPlayer', software_packageVersion=version.version)
    graph.license_for(product, 'MPL-2.0')
    revision = snapshot['revision']
    if snapshot['dirty']:
        files = json.dumps(snapshot['files'], sort_keys=True, separators=(',', ':')).encode('utf-8')
        source = {'software_packageVersion': f'{revision}-dirty.{hashlib.sha256(files).hexdigest()}'}
    else:
        source = {'software_packageVersion': revision, 'software_downloadLocation': f'{REPOSITORY}/tree/{revision}'}
    build_source = graph.add('build-revision', 'software_Package', 'libkirino build source revision', **source)
    graph.relationship('hasPrerequisite', product, [build_source])
    upstream, _, table = _dependencies(graph, lock_path, build_source, None, solar_path)
    graph.relationship('dependsOn', product, [*upstream.values(), table])
    return _document_bytes(graph, product, 'KirinoPlayer runtime SBOM')


def write_sbom(package, version, build_revision, source, destinations, native_targets, *, checksums=None):
    package = Path(package)
    if type(source['dirty']) is not bool:
        raise ValueError('source dirty state must be boolean')
    own = first_party_targets(destinations)
    if {BRIDGE, READER}.intersection(native_targets):
        raise ValueError('first-party frameworks must not be listed as native targets')
    if (Path(source['path']).name != source['path'] or
            (checksums is None and source['path'] != SOURCE_ARCHIVE) or
            digest(package / SOURCE_ARCHIVE) != source['sha256']):
        raise ValueError('corresponding source archive checksum mismatch')
    if checksums is not None and (source['dirty'] or set(checksums) != {*own, *native_targets}):
        raise ValueError('release requires clean source and complete framework checksums')
    graph, agent = _new_graph()
    nodes, add = graph.nodes, graph.add
    relationship, file, license_for = graph.relationship, graph.file, graph.license_for
    product = add('sdk', 'software_Package', 'KirinoPlayer', software_packageVersion=version.version)
    license_for(product, 'MPL-2.0')
    source_node = file('source', SOURCE_ARCHIVE, source['sha256'])
    source_revision = add('source-revision', 'software_Package', 'libkirino corresponding source revision',
                          software_packageVersion=source['revision'], software_downloadLocation=f'{REPOSITORY}/tree/{source["revision"]}')
    build_source = add('build-revision', 'software_Package', 'libkirino build source revision',
                       software_packageVersion=build_revision, software_downloadLocation=f'{REPOSITORY}/tree/{build_revision}')
    relationship('contains', source_node, [source_revision])
    mtree = file('mtree', MTREE, digest(package / MTREE))
    solar = sorted(package.glob('Licenses/*/libaribcaption/md5.c'))
    upstream, lock_node, table = _dependencies(
        graph, package / 'Provenance/dependencies/lock.json', source_revision, source_node,
        solar[0] if solar else None)
    frameworks = {}
    for target in [*own, *sorted(native_targets)]:
        node = add(f'framework/{target}', 'software_Package', target,
                   software_packageVersion=version.version)
        frameworks[target] = node
        if target in native_targets:
            original = file(f'dylib/{target}', native_targets[target])
            relationship('hasPrerequisite', node, [original])
            dylib = native_targets[target]
            stem = re.sub(r'(?:\.[0-9]+)+(?=\.dylib$)', '', dylib)
            dep = DYLIB_DEPENDENCIES.get(stem)
            if dep not in upstream:
                raise ValueError(f'no locked dependency for native library: {dylib}')
            relationship('hasPrerequisite', original, [upstream[dep]])
        else:
            relationship('hasPrerequisite', node, [build_source, *upstream.values()])
    if READER in frameworks:
        license_for(frameworks[READER], 'MPL-2.0')
        relationship('hasPrerequisite', frameworks[READER], [table])
        relationship('dependsOn', frameworks[READER],
                     [frameworks[name] for name in reader_dependencies(native_targets)])
    relationship('contains', product, list(frameworks.values()))
    relationship('dependsOn', product, list(frameworks.values()))
    relationship('hasPrerequisite', frameworks[BRIDGE], [table])
    relationship('hasDistributionArtifact', product, [source_node])
    relationship('hasMetadata', product, [mtree])
    relationship('hasDependencyManifest', product, [lock_node])
    slice_outputs = []
    for destination, values in sorted(destinations.items()):
        build = add(f'build/destination/{destination}', 'build_Build', destination,
                    build_buildType=REPOSITORY + '/build/native-slice',
                    build_parameter=_parameters({key: value for key, value in values.items() if key not in {'sdkVersion', 'prefixManifestSHA256'}}),
                    build_environment=_parameters({'sdkVersion': values['sdkVersion']}))
        prefix = file(f'prefix/{destination}', f'{destination}/manifest.json', values['prefixManifestSHA256'])
        relationship('hasInput', build, [prefix])
        relationship('invokedBy', build, [agent])
        relationship('hasInput', build, [build_source, lock_node, *upstream.values()])
        names = [*first_party_targets([destination]), *sorted(native_targets)]
        slices = [file(f'slice/{destination}/{target}', f'{destination}/{target}.framework')
                  for target in names]
        relationship('hasOutput', build, slices)
        for name, output in zip(names, slices):
            relationship('hasPrerequisite', frameworks[name], [output])
        slice_outputs.extend(slices)
    parameters = {'version': version.version, 'build': version.build,
                  'dirty': str(source['dirty']).lower()}
    packaging = add('build/package', 'build_Build', 'SDK packaging',
                    build_buildType=REPOSITORY + '/build/package',
                    build_parameter=_parameters(parameters))
    relationship('invokedBy', packaging, [agent])
    relationship('hasInput', packaging, [build_source, lock_node, *slice_outputs])
    relationship('hasOutput', packaging, [product])
    if checksums is not None:
        release = add('build/release', 'build_Build', 'SDK release',
                      build_buildType=REPOSITORY + '/build/release',
                      build_parameter=_parameters({'releaseTag': version.tag}))
        relationship('invokedBy', release, [agent])
        relationship('hasInput', release, [product, source_node])
        outputs = []
        for target, sha in sorted(checksums.items()):
            name = target + '.xcframework.zip'
            output = file(f'release/{target}', name, sha,
                          software_downloadLocation=f'{REPOSITORY}/releases/download/{version.tag}/{name}')
            relationship('hasDistributionArtifact', frameworks[target], [output])
            outputs.append(output)
        remote_source = file('release/source', source['path'], source['sha256'],
                             software_downloadLocation=f'{REPOSITORY}/releases/download/{version.tag}/{source["path"]}')
        relationship('contains', remote_source, [source_revision])
        relationship('hasOutput', release, [*outputs, remote_source])
    (package / SBOM).write_bytes(_document_bytes(graph, product, 'KirinoPlayer SDK SBOM'))
    return read_sbom(package)


def read_sbom(package):
    """Read the SDK projection from graph elements, rejecting ambiguous graphs."""
    try:
        path = Path(package) / SBOM
        if path.is_symlink() or not path.is_file():
            raise ValueError(f'{SBOM} must be a regular file')
        data = path.read_bytes()

        def unique_object(pairs):
            result = {}
            for key, value in pairs:
                if key in result:
                    raise ValueError(f'duplicate JSON property in SDK SBOM: {key}')
                result[key] = value
            return result

        document = json.loads(data, object_pairs_hook=unique_object)
        if document.get('@context') != CONTEXT or not isinstance(document.get('@graph'), list):
            raise ValueError('unsupported SDK SPDX context or graph')
        nodes = {}
        for node in document['@graph']:
            identifier = node.get('spdxId', node.get('@id'))
            if not isinstance(identifier, str) or identifier in nodes:
                raise ValueError('missing or duplicate SPDX element identifier')
            nodes[identifier] = node
        for node in nodes.values():
            refs = [node['creationInfo']] if 'creationInfo' in node else []
            for field in ('from',):
                if field in node:
                    refs.append(node[field])
            for field in ('to', 'createdBy', 'rootElement', 'element'):
                refs.extend(node.get(field, []))
            if any(ref not in nodes for ref in refs):
                raise ValueError('dangling SPDX graph reference')

        def one(kind, name=None):
            found = [node for node in nodes.values() if node['type'] == kind and (name is None or node.get('name') == name)]
            if len(found) != 1:
                raise ValueError(f'expected one SPDX {kind}: {name}')
            return found[0]

        def params(node, field='build_parameter'):
            values = {}
            for entry in node.get(field, []):
                key = entry['key']
                if key in values:
                    raise ValueError('duplicate SPDX build parameter')
                values[key] = entry['value']
            return values

        def sha(node):
            hashes = [entry['hashValue'] for entry in node.get('verifiedUsing', []) if entry.get('algorithm') == 'sha256']
            if len(hashes) != 1:
                raise ValueError('expected one SPDX SHA-256')
            _hash(hashes[0])
            return hashes[0]

        def targets(origin, relation):
            return [nodes[target] for node in nodes.values()
                    if node['type'] in ('Relationship', 'LifecycleScopedRelationship')
                    and node['from'] == origin['spdxId'] and node['relationshipType'] == relation
                    for target in node['to']]

        if one('CreationInfo').get('specVersion') != '3.0.1':
            raise ValueError('unsupported SDK SPDX version')
        spdx_document = one('SpdxDocument')
        bom = one('software_Sbom')
        product = one('software_Package', 'KirinoPlayer')
        if spdx_document.get('rootElement') != [bom['spdxId']] or bom.get('rootElement') != [product['spdxId']]:
            raise ValueError('invalid SDK SPDX root graph')
        packaging = one('build_Build', 'SDK packaging')
        values = params(packaging)
        if values['dirty'] not in ('true', 'false') or values['version'] != product['software_packageVersion']:
            raise ValueError('inconsistent SDK version or dirty state')
        build_number = int(values['build'])
        if build_number < 1:
            raise ValueError('invalid SDK build number')
        destinations = {}
        assembly_inputs = {node['spdxId'] for node in targets(packaging, 'hasInput')}
        for node in nodes.values():
            if (node['type'] == 'build_Build' and node.get('build_buildType') == REPOSITORY + '/build/native-slice'
                    and any(output['spdxId'] in assembly_inputs for output in targets(node, 'hasOutput'))):
                if node['name'] in destinations:
                    raise ValueError('duplicate SPDX destination build')
                prefixes = [entry for entry in targets(node, 'hasInput') if entry['type'] == 'software_File'
                            and entry.get('name') == node['name'] + '/manifest.json']
                if len(prefixes) != 1:
                    raise ValueError('ambiguous SPDX prefix manifest input')
                parameters, environment = params(node), params(node, 'build_environment')
                if set(parameters) != {'target', 'minimumOS'} or set(environment) != {'sdkVersion'}:
                    raise ValueError('inconsistent SPDX destination parameters')
                destinations[node['name']] = {**parameters, **environment,
                                             'prefixManifestSHA256': sha(prefixes[0])}
        all_slices = [node for node in nodes.values() if node['type'] == 'build_Build'
                      and node.get('build_buildType') == REPOSITORY + '/build/native-slice']
        if len(all_slices) != len(destinations):
            raise ValueError('duplicate or disconnected SPDX destination build')
        native_targets = {}
        frameworks = targets(product, 'contains')
        if sum(node.get('name') == BRIDGE for node in frameworks) != 1:
            raise ValueError('missing or duplicate SDK bridge')
        readers = [f for f in frameworks if f['name'] == READER]
        if len(readers) != int(READER in first_party_targets(destinations)):
            raise ValueError('unexpected SDK reader count')
        for framework in frameworks:
            if framework['type'] != 'software_Package':
                raise ValueError('invalid SDK framework element')
            if framework['name'] in (BRIDGE, READER):
                continue
            originals = [node for node in targets(framework, 'hasPrerequisite')
                         if node['type'] == 'software_File' and node.get('name', '').endswith('.dylib')]
            if len(originals) != 1 or framework['name'] in native_targets:
                raise ValueError('ambiguous SDK framework original dylib')
            native_targets[framework['name']] = originals[0]['name']
        if readers:
            deps = sorted(node['name'] for node in targets(readers[0], 'dependsOn'))
            if deps != reader_dependencies(native_targets):
                raise ValueError('inconsistent SDK reader dependencies')
            slices = sorted(node['name'] for node in targets(readers[0], 'hasPrerequisite')
                            if node['type'] == 'software_File' and node['name'].endswith('.framework'))
            if slices != sorted(f'{d}/{READER}.framework' for d in destinations if d.startswith('macos-')):
                raise ValueError('inconsistent SDK reader slices')
        releases = [node for node in nodes.values() if node['type'] == 'build_Build' and node.get('name') == 'SDK release']
        if len(releases) > 1:
            raise ValueError('duplicate SPDX release build')
        source_nodes = [node for node in nodes.values() if node['type'] == 'software_File' and node.get('name') == SOURCE_ARCHIVE
                        and not node.get('software_downloadLocation')]
        if len(source_nodes) != 1:
            raise ValueError('ambiguous corresponding source artifact')
        build_sources = [entry for entry in targets(packaging, 'hasInput')
                         if entry.get('name') == 'libkirino build source revision']
        source_revisions = [entry for entry in targets(source_nodes[0], 'contains')
                            if entry.get('name') == 'libkirino corresponding source revision']
        if len(build_sources) != 1 or len(source_revisions) != 1:
            raise ValueError('ambiguous SDK source revisions')
        build_revision = build_sources[0]['software_packageVersion']
        revision = source_revisions[0]['software_packageVersion']
        for build_node in all_slices:
            revisions = [entry for entry in targets(build_node, 'hasInput')
                         if entry.get('name') == 'libkirino build source revision']
            if [entry['spdxId'] for entry in revisions] != [build_sources[0]['spdxId']]:
                raise ValueError('inconsistent native build source revision')
        if releases and values['dirty'] != 'false':
            raise ValueError('release SDK has dirty source')
        if not releases and revision != build_revision:
            raise ValueError('local SDK source differs from its build revision')
        for entry in [build_sources[0], source_revisions[0]]:
            if entry.get('software_downloadLocation') != REPOSITORY + '/tree/' + entry['software_packageVersion']:
                raise ValueError('inconsistent SDK source revision URI')
        return SDKRecord(values['version'], build_number, build_revision, revision,
                         values['dirty'] == 'true', params(releases[0])['releaseTag'] if releases else None,
                         destinations, native_targets, sha(source_nodes[0]), sha(one('software_File', MTREE)), hashlib.sha256(data).hexdigest())
    except (KeyError, TypeError, AttributeError, json.JSONDecodeError) as error:
        raise ValueError(f'malformed SDK SPDX graph: {error}') from error
