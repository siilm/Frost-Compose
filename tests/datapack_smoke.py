"""Run the local dummy host twice through the portable v3 Stage 0 path, without BF1 or mods."""
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import time
import uuid
import zipfile


BUILD = Path(__file__).resolve().parents[1] / 'build'


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def write(path, value):
    path.write_text(json.dumps(value), encoding='utf-8')


def smoke(root):
    binary = root / 'bin'
    binary.mkdir()
    for file in ('fc_launcher.exe', 'fc_runtime.dll'):
        shutil.copyfile(BUILD / file, binary / file)
    assets = root / 'test assets'
    for name in ('Core', 'Data', 'Patch'):
        (assets / name).mkdir(parents=True)
    (assets / 'bf1.exe').write_bytes(b'fixture')
    write(assets / 'version.json', {'build': '5161504'})
    generation = uuid.uuid4().hex
    pack = root / 'datapacks-v3-dev' / generation
    pack.mkdir(parents=True)
    host = pack / 'fixture.exe'
    shutil.copyfile(BUILD / 'fc_dummy_host.exe', host)
    manifest = pack / 'datapack.json'
    write(manifest, dict(schema_version=3, format='fc-bf1-offline-datapack', target_game='bf1',
                         id='fixture', version='3.0.0', target_game_build='5161504', host_profile='dummy',
                         host_exe=host.name, min_framework_version='0.3.0',
                         files=[dict(path=host.name, role='host_executable', size=host.stat().st_size, sha256=digest(host))]))
    archive = root / 'fixture.zip'
    with zipfile.ZipFile(archive, 'w') as z:
        for file in (manifest, host):
            z.write(file, file.name)
    state = root / 'state' / 'v3-dev'
    state.mkdir(parents=True)
    write(state / 'installed_datapack.json', dict(generation=generation, archive_sha256=digest(archive)))
    write(state / 'official_datapack_releases_v3.json', [dict(archive_sha256=digest(archive), manifest_sha256=digest(manifest))])
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith('FC_')}

    env['PATH'] = str(assets) + os.pathsep + env['PATH']

    def run(*args, expected=0, error=None):
        result = subprocess.run([binary / 'fc_launcher.exe', *args], cwd=root, env=env, timeout=20,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, encoding='utf-8', errors='replace')
        if result.returncode != expected:
            raise RuntimeError(f'{args[0]}: {result.returncode}: {result.stderr}')
        if error is not None:
            assert error in result.stderr, result.stderr
        return result.stdout

    common = ['--datapack-dir', pack, '--game-assets-dir', assets]
    run('preflight', *common, expected=4)
    run('preflight', *common, '--profile', 'invalid', expected=1)
    run('launch', '--exe', host, '--force-launch', expected=1)
    run('preflight', *common, '--dev-mode')
    fixture_mod = root / 'audit-fixtures' / 'audit-sample'
    fixture_mod.mkdir(parents=True)
    write(fixture_mod / 'mod.json', dict(schema_version=4, id='audit-sample', version='1.0.0',
         enabled_by_default=True, target_host_build='5161504', config_file='defaults.json',
         network=dict(side='both', scope='gameplay_shared', sync_config=True)))
    check = ['preflight', *common, '--dev-mode', '--force-launch', '--json', '--mods-dir', fixture_mod.parent]
    (fixture_mod / 'defaults.json').write_text('{', encoding='utf-8')
    assert json.loads(run(*check, expected=2))['error'] == 'mod_fatal'
    write(fixture_mod / 'defaults.json', {'scale': 0.00001})
    assert json.loads(run(*check))['mods_active'] == 1
    for args, code in [('0', 0), ('180 --exit-test', 37)]:
        report = json.loads(run('launch', *common, '--dev-mode', '--instance-id', 'early_' + generation,
                                '--args', args, '--observe-ms', '1200', '--json', expected=8))
        assert report['error'] == 'host_early_exit' and report['exit_code'] == code, report
        assert report['elapsed_ms'] >= int(args.split()[0]) - 20, report
        print('PASS: early exit', report['stage'], code)
    instances = []
    for n in range(2):
        instance = f'test_{generation}_{n}'
        pipe = rf'\\.\pipe\FrostCompose_{instance}'
        start = time.monotonic()
        report = run('launch', *common, '--dev-mode', '--instance-id', instance, '--args', '6000 --window', '--json')
        assert json.loads(report)['pipe'] == pipe
        print(f'Launch {n} returned in {time.monotonic() - start:.2f}s: {report.strip()}')
        instances.append((instance, pipe))
    results = []
    for instance, pipe in instances:
        status = json.loads(run('ipc', 'status', '--pipe', pipe))['result']
        assert status['instance_id'] == instance and status['ipc_pipe'] == pipe
        actual = Path(status['module_path'])
        assert actual.parent == state / 'runtime' / generation and actual.name == host.name
        assert digest(actual) == digest(host) and not actual.samefile(host)
        assert status['host_profile'] == 'dummy' and status['runtime_profile'] == 'standard'
        assert status['host_build'] == '5161504' and status['loaded_mods'] == 0
        assert status['offline_platform']['active']
        results.append(status)
    assert results[0]['pid'] != results[1]['pid']
    assert results[0]['module_path'] == results[1]['module_path']
    for field in ('lsx_port', 'persona_id'):
        assert results[0]['offline_platform'][field] != results[1]['offline_platform'][field]
    assert set(pack.iterdir()) == {manifest, host}
    assert digest(host) == digest(BUILD / 'fc_dummy_host.exe')
    assert not (root / 'mods').exists() or not list((root / 'mods').iterdir())
    assert len(list((state / 'runtime').iterdir())) == 1
    for work in (state / 'runtime').iterdir():
        for name in ('Core', 'Data', 'Patch'):
            link = work / name
            assert link.is_junction() and link.resolve() == (assets / name).resolve()
    deadline = time.monotonic() + 3
    while True:
        markers = [p.read_text().splitlines() for p in (state / 'runs').glob('cwd_*/fixture.cwd')]
        if len(markers) == 2 and all(len(m) == 2 for m in markers):
            break
        assert time.monotonic() < deadline, markers
        time.sleep(0.02)
    assert {int(m[0]) for m in markers} == {r['pid'] for r in results}
    assert all(str(assets).lower() not in m[1].lower() for m in markers)
    assert not (assets / 'fixture.cwd').exists()
    print('PASS: distinct relative writes, no vanilla PATH fallback')

    work = state / 'runtime' / generation
    stale = work / 'undeclared.txt'
    stale.write_bytes(b'sentinel')
    mounts = {name: (work / name).lstat().st_ino for name in ('Core', 'Data', 'Patch')}
    for n, (_, pipe) in enumerate(instances):
        run('launch', *common, '--dev-mode', '--args', '0', expected=4, error='Workspace in use')
        assert stale.read_bytes() == b'sentinel'
        assert all((work / name).lstat().st_ino == inode for name, inode in mounts.items())
        assert json.loads(run('status', '--pipe', pipe))['pid'] == results[n]['pid']
        assert json.loads(run('stop', '--pipe', pipe))['pid'] == results[n]['pid']
        run('status', '--pipe', pipe, expected=6)
    print('PASS: two isolated Stage 0 instances, distinct platform and IPC, immutable fixture, graceful stops')

    # Repair after the final exit must unlink, not overwrite, a hard-linked cache entry.
    external = root / 'external.txt'
    external.write_bytes(b'untouched')
    actual.unlink()
    actual.hardlink_to(external)
    run('launch', *common, '--dev-mode', '--instance-id', 'repaired_' + generation,
        '--args', '0', '--observe-ms', '1200', '--json', expected=8)
    assert not stale.exists() and digest(actual) == digest(host)
    assert external.read_bytes() == b'untouched' and not actual.samefile(external)
    print('PASS: no live repair even with one remaining holder; idle repair preserves hard-link targets')


if __name__ == '__main__':
    with tempfile.TemporaryDirectory(dir=BUILD, prefix='fc smoke ') as folder:
        root = Path(folder)
        try:
            smoke(root)
        finally:
            deadline = time.monotonic() + 10
            for work in (root / 'state' / 'v3-dev' / 'runtime').glob('*'):
                for name in ('Core', 'Data', 'Patch'):
                    link = work / name
                    if link.is_junction():
                        link.rmdir()
            for file in (root / 'datapacks-v3-dev').glob('*/fixture.exe'):
                while True:
                    try:
                        file.unlink()
                        break
                    except PermissionError:
                        if time.monotonic() > deadline:
                            raise
                        time.sleep(0.1)
