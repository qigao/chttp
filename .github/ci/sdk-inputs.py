"""Prepare published split SDKs once, then restore only verified original TARs.

Base, vcpkg and compiler inputs use the immutable CMeta preparation entry point.
The repository .env is the sole source of upstream selections.
This file selects CMeta, CNet and Utils release assets for the CHttp graph.
"""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import subprocess
import tarfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('phase', choices=('prepare', 'restore'))
parser.add_argument('--profile')
parser.add_argument('--prefix', default='')
parser.add_argument('--package', choices=('cmeta', 'salts-cnet', 'salts-utils'))
args = parser.parse_args()
root = Path(__file__).resolve().parents[2]
inputs = root / 'build/ci-inputs'
upstream_fields = (
    'VCPKG_CACHE_VERSION', 'SALTS_BASE_VERSION', 'CMETA_VERSION', 'CMETA_REF',
    'SALTS_CNET_VERSION', 'SALTS_UTILS_VERSION', 'VCPKG_CACHE_REPOSITORY_ROOT',
)
upstream = {}
with (root / '.env').open(encoding='utf-8-sig') as source:
    for line in source:
        name, separator, value = line.rstrip('\r\n').partition('=')
        if name in upstream_fields:
            upstream[name] = value
for name in upstream_fields:
    os.environ[name] = upstream[name]
infra = Path(upstream['VCPKG_CACHE_REPOSITORY_ROOT'])
packages = [('cmeta', 'CMETA', 'CMeta'),
            ('salts-cnet', 'SALTS_CNET', 'SaltsCNet'),
            ('salts-utils', 'SALTS_UTILS', 'SaltsUtils')]
if args.package:
    packages = [package for package in packages if package[0] == args.package]
cnet_profiles = {'windows-llvm-mingw-x64':'windows-x64', 'windows-llvm-mingw-arm64':'windows-arm64',
                 'windows-msvc-x64':'windows-msvc-x64', 'linux-gcc-x64':'linux-gcc-x64',
                 'linux-clang-x64-tsan':'linux-x64-tsan',
                 'linux-clang-x64':'linux-x64', 'linux-clang-arm64':'linux-arm64',
                 'macos-clang-arm64':'macos-arm64', 'android-x64':'android-x64',
                 'android-arm64':'android-arm64'}


def read(path):
    return json.loads(path.read_text(encoding='utf-8-sig'))


def write(path, value):
    path.write_text(json.dumps(value, indent=2) + '\n', encoding='utf-8')


def digest(path):
    with path.open('rb') as source:
        return hashlib.file_digest(source, 'sha256').hexdigest()


def asset(release, name):
    matches = [a for a in release['assets'] if a['name'] == name]
    if len(matches) != 1 or not re.fullmatch(r'sha256:[0-9a-f]{64}', matches[0]['digest']):
        raise ValueError('Missing unique digest-qualified asset: ' + name)
    return matches[0]


def github(repo, path):
    return json.loads(subprocess.check_output(['gh', 'api', f'repos/qigao/{repo}/{path}']))


def sdk_entry(repo, manifest, platform):
    field = 'platform' if repo == 'cmeta' else 'profile'
    matches = [sdk for sdk in manifest['sdks'] if sdk[field] == platform]
    if len(matches) != 1:
        raise ValueError(repo + ' must publish exactly one SDK for ' + platform)
    sdk = matches[0]
    return {'file': sdk['asset'] if repo == 'salts-utils' else sdk['file'],
            'sha256': sdk['sha256'], 'size': sdk['sizeBytes'],
            'embedded': sdk['sdk_manifest']}


def check_cnet_composition(manifest):
    expected = (upstream['SALTS_BASE_VERSION'], upstream['VCPKG_CACHE_VERSION'])
    if (manifest['base_version'], manifest['cache_version']) != expected:
        raise ValueError('CNet dependency composition differs from selected SDK inputs')


if args.phase == 'prepare':
    (inputs / 'blobs').mkdir(parents=True, exist_ok=True)
    spec = importlib.util.spec_from_file_location('transport', infra / 'scripts/setup-compiler-toolchain.py')
    transport = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(transport)

    def acquire(value):
        path = inputs / 'blobs' / value['digest'][7:]
        transport.verified_download(value['browser_download_url'], path, value['digest'][7:], value['size'])
        return path

    matrix = read(Path(__file__).with_name('sdk-matrix.json'))
    profiles = [args.profile] if args.profile else [p['sdk'] for p in matrix['include']]
    for repo, key, package in packages:
        version = upstream[key + '_VERSION']
        if not re.fullmatch(r'\d+\.\d+\.\d+', version):
            raise ValueError(key + '_VERSION must select a stable release')
        release = github(repo, f'releases/tags/v{version}')
        if release['draft'] or release['prerelease'] or not release['published_at']:
            raise ValueError('Expected published stable SDK: ' + repo)
        metadata = asset(release, f'{repo}-{version}-manifest.json')
        manifest = read(acquire(metadata))
        if repo == 'cmeta':
            package_matches = ('cmeta_cmeta' in manifest['slatePackages'] if 'slatePackages' in manifest
                               else manifest['cmakePackage'] == package)
            if (manifest['schemaVersion'] != 1 or manifest['version'] != version
                    or manifest['tag'] != f'v{version}'
                    or manifest['repository'] != 'https://github.com/qigao/cmeta'
                    or not package_matches
                    or manifest['commit'] != upstream['CMETA_REF']
                    or manifest['dependencies']['SaltsBase'] != upstream['SALTS_BASE_VERSION']
                    or manifest['dependencies']['vcpkg-cache'] != upstream['VCPKG_CACHE_VERSION']):
                raise ValueError('Unqualified CMeta release manifest')
        elif (manifest['schema'] != 1 or manifest['version'] != version
              or manifest['repository'] != 'qigao/' + repo):
            raise ValueError('Unqualified release manifest')
        if repo == 'salts-utils' and manifest['cmake_package'] != package:
            raise ValueError('Utils CMake package mismatch')
        tag = github(repo, f'git/ref/tags/v{version}')['object']
        if tag['type'] != 'commit' or tag['sha'] != manifest['commit']:
            raise ValueError('Manifest commit disagrees with release tag')
        if repo == 'cmeta':
            run_id = manifest['ci']['runId']
            attempt = manifest['ci']['runAttempt']
            producer = github(repo, f'actions/runs/{run_id}/attempts/{attempt}')
            if (producer['id'] != run_id or producer['run_attempt'] != attempt
                    or producer['conclusion'] != 'success'):
                raise ValueError('CMeta producer attempt did not qualify')
            if any(sdk['sdk_manifest']['source'] != sdk['checkout']
                   for sdk in manifest['sdks']):
                raise ValueError('CMeta SDK source differs from its checkout')
            checkouts = {sdk['checkout'] for sdk in manifest['sdks']}
            sources = checkouts | {manifest['commit'], producer['head_sha']}
            for source in sources:
                commit = github(repo, f'git/commits/{source}')
                if commit['tree']['sha'] != manifest['sourceTree']:
                    raise ValueError('CMeta release and producer trees differ')
                if source in checkouts and source != producer['head_sha'] and (
                        producer['event'] != 'pull_request'
                        or producer['head_sha'] not in {p['sha'] for p in commit['parents']}):
                    raise ValueError('CMeta SDK checkout is outside the producer run')
        elif repo == 'salts-cnet':
            run_id = str(manifest['ci']['runId'])
            attempt = str(manifest['ci']['runAttempt'])
            if (manifest['tag'] != f'v{version}'
                    or not re.fullmatch(r'[1-9][0-9]*', run_id)
                    or not re.fullmatch(r'[1-9][0-9]*', attempt)):
                raise ValueError('CNet release identity mismatch')
            check_cnet_composition(manifest)
            producer = github(repo, f'actions/runs/{run_id}/attempts/{attempt}')
            if (str(producer['id']) != run_id or str(producer['run_attempt']) != attempt
                    or producer['head_sha'] != manifest['commit']
                    or producer['conclusion'] != 'success'):
                raise ValueError('CNet producer attempt did not qualify')
            if any(sdk['sdk_manifest']['source'] != manifest['commit'] for sdk in manifest['sdks']):
                raise ValueError('CNet SDK source differs from release')
        else:
            run_id = manifest['producer_run']
            attempt = manifest.get('producer_attempt')
            producer_path = f'actions/runs/{run_id}'
            if attempt is not None:
                producer_path += f'/attempts/{attempt}'
            producer = github(repo, producer_path)
            if (producer['id'] != run_id or producer['conclusion'] != 'success'
                    or producer['html_url'] != manifest['producer_url']
                    or (attempt is not None and producer['run_attempt'] != attempt)):
                raise ValueError('Release producer did not qualify')
            sources = {manifest['commit'], producer['head_sha'],
                       *(sdk['sdk_manifest']['source'] for sdk in manifest['sdks'])}
            for source in sources:
                if github(repo, f'git/commits/{source}')['tree']['sha'] != manifest['tree']:
                    raise ValueError('Release and SDK source trees differ')
        if repo == 'salts-utils':
            required = {'SaltsBase': upstream['SALTS_BASE_VERSION'], 'CMeta': upstream['CMETA_VERSION'],
                        'cmetaCommit': upstream['CMETA_REF'], 'vcpkg-cache': upstream['VCPKG_CACHE_VERSION']}
            if any(manifest['dependencies'][k] != v for k, v in required.items()):
                raise ValueError('Utils dependency composition differs from selected SDK inputs')
        if repo == 'salts-cnet' and any(
                sdk['sdk_manifest']['base_version'] != upstream['SALTS_BASE_VERSION']
                or sdk['sdk_manifest']['cache_version'] != upstream['VCPKG_CACHE_VERSION']
                for sdk in manifest['sdks']):
            raise ValueError('CNet dependency composition differs from selected SDK inputs')
        selected = []
        for profile in profiles:
            platform = cnet_profiles[profile] if key == 'SALTS_CNET' else profile
            sdk = sdk_entry(repo, manifest, platform)
            if repo == 'salts-cnet':
                row = next(row for row in matrix['include'] if row['sdk'] == profile)
                embedded = sdk['embedded']
                # Older Android receipts identify the compiler by its NDK distribution.
                compiler = 'clang' if profile.startswith('android-') and embedded['compiler'] == 'ndk' else embedded['compiler']
                expected = {'schema': 1, 'version': version, 'source': manifest['commit'],
                            'profile': platform, 'triplet': row['triplet'], 'native_tests': row['test']}
                if (compiler != row['compiler'] or any(embedded[k] != v for k, v in expected.items())
                        or sdk['file'] != f'salts-cnet-{version}-{platform}.tar'
                        or sdk['size'] <= 0):
                    raise ValueError('CNet SDK identity mismatch: ' + profile)
            value = asset(release, sdk['file'])
            if value['digest'] != 'sha256:' + sdk['sha256'] or value['size'] != sdk['size']:
                raise ValueError('SDK manifest/asset mismatch: ' + sdk['file'])
            acquire(value)
            selected.append({'profile': profile, 'size': value['size']})
        write(inputs / (repo + '-release.json'), {'manifest':manifest,'asset':metadata,'selected':selected})
else:
    if not args.profile:
        parser.error('restore requires --profile')
    values = {}
    for repo, key, package in packages:
        record = read(inputs / (repo + '-release.json'))
        metadata = record['asset']
        original = inputs / 'blobs' / metadata['digest'][7:]
        if original.stat().st_size != metadata['size'] or 'sha256:' + digest(original) != metadata['digest']:
            raise ValueError('Prepared release manifest failed integrity validation: ' + repo)
        manifest = read(original)
        if manifest['version'] != upstream[key + '_VERSION']:
            raise ValueError('Prepared version disagrees with selected environment: ' + repo)
        if repo == 'salts-cnet':
            check_cnet_composition(manifest)
        platform = cnet_profiles[args.profile] if key == 'SALTS_CNET' else args.profile
        sdk = sdk_entry(repo, manifest, platform)
        if repo == 'cmeta':
            base_root = Path(os.environ[args.prefix + 'SALTS_BASE_ROOT'])
            base = read(base_root / 'sdk-restore-receipt.json')
            if manifest['commit'] != upstream['CMETA_REF'] or sdk['embedded']['base'] != base:
                raise ValueError('Restored SaltsBase or CMeta source differs from the selected SDK')
        if repo == 'salts-utils' and 'cmeta' in sdk['embedded']:
            cmeta_key = args.prefix + 'CMETA_ROOT'
            cmeta_root = Path(values[cmeta_key] if cmeta_key in values else os.environ[cmeta_key])
            cmeta = read(cmeta_root / 'sdk-restore-receipt.json')
            if any(sdk['embedded']['cmeta'][field] != cmeta[field]
                   for field in ('version', 'source', 'profile', 'sha256', 'producer')):
                raise ValueError('Restored CMeta differs from the SaltsUtils SDK dependency')
        selected = next(s for s in record['selected'] if s['profile'] == args.profile)
        archive = inputs / 'blobs' / sdk['sha256']
        if archive.stat().st_size != selected['size'] or digest(archive) != sdk['sha256']:
            raise ValueError('Prepared SDK failed integrity validation: ' + repo)
        destination = root / 'build/dependencies' / (repo + '-' + manifest['version'] + '-' + args.profile)
        destination.mkdir(parents=True)
        with tarfile.open(archive) as source:
            source.extractall(destination, filter='data')
        restored = read(destination / (repo + '-sdk-manifest.json'))
        if restored != sdk['embedded']:
            raise ValueError('Restored SDK receipt disagrees with its release manifest: ' + repo)
        producer = manifest['producer_run'] if repo == 'salts-utils' else manifest['ci']['runId']
        receipt = {'version':manifest['version'],'source':manifest['commit'], 'sha256':sdk['sha256'],
                   'producer':producer, 'root':destination.as_posix(), 'profile':args.profile}
        if repo == 'cmeta':
            receipt['artifact_source'] = sdk['embedded']['source']
        write(destination / 'sdk-restore-receipt.json', receipt)
        values[args.prefix + key + '_ROOT'] = destination.as_posix()
    with Path(os.environ['GITHUB_ENV']).open('a',encoding='utf-8') as output:
        for key,value in values.items():
            if '\n' in value or '\r' in value:
                raise ValueError('Invalid environment path')
            output.write(key + '=' + value + '\n')
