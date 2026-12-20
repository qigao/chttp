"""Qualify upstream release metadata and issue CHttp SDK restore receipts."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('phase', choices=('qualify', 'check-inputs', 'receipts'))
args = parser.parse_args()
root = Path(__file__).resolve().parents[2]
inputs = root / 'build/ci-inputs/chttp-sdks'
upstream_fields = (
    'SALTS_BASE_VERSION', 'CMETA_VERSION', 'CMETA_REF',
    'SALTS_CNET_VERSION', 'SALTS_UTILS_VERSION',
)
upstream = {key: os.environ[key] for key in upstream_fields}
packages = [('cmeta', 'CMETA'),
            ('salts-cnet', 'SALTS_CNET'),
            ('salts-utils', 'SALTS_UTILS')]
profile = os.environ['CHTTP_SDK_PROFILE']
cnet_profiles = {'windows-llvm-mingw-x64':'windows-x64', 'windows-llvm-mingw-arm64':'windows-arm64',
                 'windows-msvc-x64':'windows-msvc-x64', 'windows-msvc-arm64':'windows-msvc-arm64',
                 'linux-gcc-x64':'linux-gcc-x64', 'linux-gcc-arm64':'linux-gcc-arm64',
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
    if (manifest['base_version'] != upstream['SALTS_BASE_VERSION']
            or not re.fullmatch(r'[0-9a-f]{40}', manifest['cache_source'])):
        raise ValueError('CNet dependency composition differs from selected SDK inputs')


matrix = {row['sdk']: row for row in read(Path(__file__).with_name('sdk-matrix.json'))['include']}
if profile not in matrix and (profile != 'all' or args.phase != 'qualify'):
    raise ValueError('Unsupported CHttp SDK profile: ' + profile)

if args.phase == 'qualify':
    downloads = []
    checksums = {}
    profiles = matrix if profile == 'all' else [profile]
    for repo, key in packages:
        version = upstream[key + '_VERSION']
        if not re.fullmatch(r'\d+\.\d+\.\d+', version):
            raise ValueError(key + '_VERSION must select a stable release')
        release = github(repo, f'releases/tags/v{version}')
        if (release['draft'] or release['prerelease'] or not release['published_at']
                or release['tag_name'] != f'v{version}'):
            raise ValueError('Expected published stable SDK: ' + repo)
        metadata = asset(release, f'{repo}-{version}-manifest.json')
        original = inputs / (repo + '-manifest.json')
        if original.stat().st_size != metadata['size'] or 'sha256:' + digest(original) != metadata['digest']:
            raise ValueError('Release manifest differs from its published asset: ' + repo)
        manifest = read(original)
        if repo == 'cmeta':
            if (manifest['schemaVersion'] != 1 or manifest['version'] != version
                    or manifest['tag'] != f'v{version}'
                    or manifest['repository'] != 'https://github.com/qigao/cmeta'
                    or manifest['commit'] != upstream['CMETA_REF']
                    or manifest['dependencies']['SaltsBase'] != upstream['SALTS_BASE_VERSION']
                    or manifest['dependencies']['vcpkg-cache'] != 'master'
                    or not re.fullmatch(r'[0-9a-f]{40}', manifest['cache_source'])
                    or manifest['dependencies']['SaltsCNet'] != upstream['SALTS_CNET_VERSION']):
                raise ValueError('Unqualified CMeta release manifest')
            cmeta_cnet_source = manifest['dependencies']['SaltsCNetSource']
        elif (manifest['schema'] != 1 or manifest['version'] != version
              or manifest['repository'] != 'qigao/' + repo):
            raise ValueError('Unqualified release manifest')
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
            cache_source = manifest['cache_source']
            if github('vcpkg-cache', 'git/commits/' + cache_source)['sha'] != cache_source:
                raise ValueError('CNet cache source does not match the published commit')
            if manifest['commit'] != cmeta_cnet_source:
                raise ValueError('CNet release source differs from the CMeta dependency')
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
                        'cmetaCommit': upstream['CMETA_REF'], 'vcpkg-cache': 'master'}
            if (any(manifest['dependencies'][k] != v for k, v in required.items())
                    or not re.fullmatch(r'[0-9a-f]{40}', manifest['cache_source'])):
                raise ValueError('Utils dependency composition differs from selected SDK inputs')
        if repo == 'salts-cnet' and any(
                sdk['sdk_manifest']['base_version'] != upstream['SALTS_BASE_VERSION']
                or sdk['sdk_manifest']['cache_source'] != manifest['cache_source']
                for sdk in manifest['sdks']):
            raise ValueError('CNet dependency composition differs from selected SDK inputs')
        selected = []
        for sdk_profile in profiles:
            platform = cnet_profiles[sdk_profile] if key == 'SALTS_CNET' else sdk_profile
            sdk = sdk_entry(repo, manifest, platform)
            if repo == 'salts-cnet':
                row = matrix[sdk_profile]
                embedded = sdk['embedded']
                # Older Android receipts identify the compiler by its NDK distribution.
                compiler = 'clang' if sdk_profile.startswith('android-') and embedded['compiler'] == 'ndk' else embedded['compiler']
                expected = {'schema': 1, 'version': version, 'source': manifest['commit'],
                            'profile': platform, 'triplet': row['triplet'], 'native_tests': row['test']}
                if (compiler != row['compiler'] or any(embedded[k] != v for k, v in expected.items())
                        or sdk['file'] != f'salts-cnet-{version}-{platform}.tar'
                        or sdk['size'] <= 0):
                    raise ValueError('CNet SDK identity mismatch: ' + sdk_profile)
            value = asset(release, sdk['file'])
            if value['digest'] != 'sha256:' + sdk['sha256'] or value['size'] != sdk['size']:
                raise ValueError('SDK manifest/asset mismatch: ' + sdk['file'])
            expected_url = f'https://github.com/qigao/{repo}/releases/download/v{version}/{sdk["file"]}'
            if (not re.fullmatch(r'[a-zA-Z0-9_.-]+[.]tar', sdk['file'])
                    or not re.fullmatch(r'[a-zA-Z0-9_-]+', sdk_profile)
                    or value['browser_download_url'] != expected_url):
                raise ValueError('Unexpected SDK asset path: ' + repo)
            output = f'{sdk_profile}/{repo}.tar'
            downloads.extend([f'url = "{expected_url}"', f'output = "{output}"'])
            checksums.setdefault(sdk_profile, []).append(f"{sdk['sha256']} *{output}")
            selected.append(sdk_profile)
        write(inputs / (repo + '-release.json'), {'asset': metadata, 'selected': selected})
    (inputs / 'download.curl').write_text('\n'.join(downloads) + '\n', encoding='utf-8')
    for profile, sums in checksums.items():
        (inputs / (profile + '.sha256')).write_text('\n'.join(sums) + '\n', encoding='utf-8')
    (inputs / 'archives.sha256').write_text(
        ''.join(line + '\n' for sums in checksums.values() for line in sums), encoding='utf-8')
else:
    base = read(Path(os.environ['SALTS_BASE_ROOT']) / 'sdk-restore-receipt.json')
    values = {}
    expected_checksums = []
    destinations = []
    for repo, key in packages:
        record = read(inputs / (repo + '-release.json'))
        metadata = record['asset']
        original = inputs / (repo + '-manifest.json')
        if original.stat().st_size != metadata['size'] or 'sha256:' + digest(original) != metadata['digest']:
            raise ValueError('Prepared release manifest failed integrity validation: ' + repo)
        manifest = read(original)
        if manifest['version'] != upstream[key + '_VERSION']:
            raise ValueError('Prepared version disagrees with selected environment: ' + repo)
        if repo == 'salts-cnet':
            check_cnet_composition(manifest)
        platform = cnet_profiles[profile] if key == 'SALTS_CNET' else profile
        sdk = sdk_entry(repo, manifest, platform)
        if repo == 'cmeta':
            if manifest['commit'] != upstream['CMETA_REF'] or sdk['embedded']['base'] != base:
                raise ValueError('Restored SaltsBase or CMeta source differs from the selected SDK')
            cmeta_dependency = {'version': manifest['version'], 'source': manifest['commit'],
                                'profile': profile, 'sha256': sdk['sha256'],
                                'producer': manifest['ci']['runId'], 'attempt': manifest['ci']['runAttempt']}
        if repo == 'salts-utils':
            if sdk['embedded']['base'] != base or sdk['embedded']['cmeta'] != cmeta_dependency:
                raise ValueError('SaltsUtils SDK dependencies differ from the selected Base and CMeta SDKs')
        archive = inputs / profile / (repo + '.tar')
        if profile not in record['selected'] or archive.stat().st_size != sdk['size']:
            raise ValueError('Prepared SDK failed integrity validation: ' + repo)
        destination = root / 'build/dependencies' / (repo + '-' + manifest['version'] + '-' + profile)
        if args.phase == 'check-inputs':
            expected_checksums.append(f"{sdk['sha256']} *{profile}/{repo}.tar")
            destinations.append(destination)
            continue
        restored = read(destination / (repo + '-sdk-manifest.json'))
        if restored != sdk['embedded']:
            raise ValueError('Restored SDK receipt disagrees with its release manifest: ' + repo)
        producer = manifest['producer_run'] if repo == 'salts-utils' else manifest['ci']['runId']
        receipt = {'version':manifest['version'],'source':manifest['commit'], 'sha256':sdk['sha256'],
                   'producer':producer, 'root':destination.as_posix(), 'profile':profile}
        if repo == 'cmeta':
            receipt['artifact_source'] = sdk['embedded']['source']
        write(destination / 'sdk-restore-receipt.json', receipt)
        values[key + '_ROOT'] = destination.as_posix()
    if args.phase == 'check-inputs':
        sums = (inputs / (profile + '.sha256')).read_text(encoding='utf-8').splitlines()
        if sums != expected_checksums:
            raise ValueError('Prepared archive checksums differ from the qualified release manifests')
        # Reserve the fresh roots before Slate extracts into them. A concurrent
        # restore must not merge files into a directory owned by another run.
        reserved = []
        try:
            for destination in destinations:
                destination.mkdir(parents=True)
                reserved.append(destination)
        except OSError:
            for destination in reversed(reserved):
                destination.rmdir()
            raise
    else:
        if any('\n' in value or '\r' in value for value in values.values()):
            raise ValueError('Invalid environment path')
        assignments = ''.join(f'{key}={value}\n' for key, value in values.items())
        if 'GITHUB_ENV' in os.environ:
            with Path(os.environ['GITHUB_ENV']).open('a', encoding='utf-8') as output:
                output.write(assignments)
        else:
            print(assignments, end='')
