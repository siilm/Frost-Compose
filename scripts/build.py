"""Windows x64 builds and CI gates. Requires Python 3.11+, MSYS2 UCRT64 and .NET 10."""
import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

from release_notes import version_number

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / 'build'
CORE = ('log datapack memory pe_info pattern_scanner hook_hub vtable_hook ipc_server '
        'mod_audit mod_manager mod_state state_migration external_asset conflict_solver inline_hook resource_registry').split()
BF1 = ('typeinfo/typeinfo_scanner settings/settings_service world/world_service factory/world_composer '
       'assets/asset_composer tick/engine_tick_pump camera/camera_controller lsx/lsx_crypto '
       'lsx/native_lsx_server lsx/offline_bootstrap dedicated/dedicated_bootstrap').split()


def run(*cmd):
    subprocess.run(cmd, cwd=ROOT, check=True)


def toolchain(path):
    if not path:
        path = Path('C:/msys64/ucrt64/bin')
        if not (path / 'g++.exe').is_file() and (found := shutil.which('g++.exe')):
            path = Path(found).parent
    path = Path(path).resolve()
    if not (path / 'gcc.exe').is_file():
        raise SystemExit('Set FC_MSYS_BIN or --msys-bin to the UCRT64 bin directory')
    os.environ['PATH'] = str(path) + os.pathsep + os.environ['PATH']
    return path


def native(args, tools):
    obj = BUILD / 'obj'
    obj.mkdir(parents=True, exist_ok=True)
    binaries = ['fc_runtime.dll', 'fc_launcher.exe', 'fc_server.exe', 'fc_core_tests.exe', 'fc_dummy_host.exe']
    if args.clean:
        for f in [*obj.glob('*.o'), *(BUILD / n for n in binaries)]:
            f.unlink(missing_ok=True)
    flags = ['-std=c++20', '-m64', '-DUNICODE', '-D_UNICODE', '-DWIN32_LEAN_AND_MEAN', '-DNOMINMAX',
             '-Wall', '-Wextra', '-Werror', '-Wno-missing-field-initializers', '-Iruntime', '-Iserver']
    flags += ['-O0', '-g'] if args.config == 'Debug' else ['-O2', '-DNDEBUG']
    static = ['-static-libgcc', '-static-libstdc++', '-Wl,-Bstatic', '-lstdc++', '-lwinpthread', '-Wl,-Bdynamic']
    shell = ['-lshell32', '-lole32', '-luuid']
    libs = ['-lbcrypt', '-lpsapi', '-luser32', '-lws2_32', '-ladvapi32', *shell]
    cxx = tools / 'g++.exe'
    run(tools / 'gcc.exe', '-std=c11', '-m64', '-Wall', '-Wextra', '-Werror', '-Iruntime', '-c',
        'tests/sdk_c11_check.c', '-o', obj / 'sdk_c11_check.o')

    def compile_one(name):
        target = obj / (name.replace('/', '_') + '.cpp.o')
        extra = []
        if name in ('runtime/runtime_host', 'runtime/dllmain'):
            extra = ['-DFC_RUNTIME_EXPORTS', f'-DFC_RUNTIME_VERSION_RAW={args.version}']
        run(cxx, *flags, *extra, '-c', name + '.cpp', '-o', target)
        return target

    shared = ['runtime/core/' + s for s in CORE] + ['runtime/bf1/' + s for s in BF1]
    sources = shared + ['runtime/runtime_host', 'runtime/dllmain', 'launcher/main', 'server/server_core',
                        'server/main', 'tests/core_tests', 'tests/dummy_host']
    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        objs = dict(zip(sources, pool.map(compile_one, sources)))
    common = [objs[s] for s in shared]
    cli = [objs['runtime/core/' + s] for s in ('conflict_solver', 'mod_audit', 'mod_manager', 'mod_state',
                                              'state_migration', 'external_asset', 'datapack')]
    run(cxx, '-shared', '-m64', *common, objs['runtime/runtime_host'], objs['runtime/dllmain'], *static, *libs,
        '-o', BUILD / binaries[0])
    run(cxx, objs['launcher/main'], *cli, *static, '-lbcrypt', *shell, '-o', BUILD / binaries[1])
    run(cxx, objs['server/main'], objs['server/server_core'], *static, '-lws2_32', *shell, '-o', BUILD / binaries[2])
    run(cxx, objs['tests/core_tests'], objs['server/server_core'], *common, *static, *libs, '-o', BUILD / binaries[3])
    run(cxx, objs['tests/dummy_host'], *static, '-luser32', '-o', BUILD / binaries[4])
    for name in binaries[:3]:
        dump = subprocess.check_output([tools / 'objdump.exe', '-p', BUILD / name])
        imports = re.findall(rb'DLL Name:\s*(\S+)', dump)
        if not imports or re.search(rb'libstdc\+\+|libgcc|libwinpthread|msys-', b' '.join(imports), re.I):
            raise SystemExit(f'Invalid imports for {name}: {imports}')
        if name == 'fc_runtime.dll' and b'fc_runtime_request_exit' not in dump:
            raise SystemExit('Missing server exit export')
    if not args.skip_tests:
        run(BUILD / 'fc_core_tests.exe')


def desktop(args):
    run('dotnet', 'build', 'app/FrostCompose.App.sln', '-c', args.config, '-p:Platform=x64',
        '-p:Version=' + args.version, '--nologo')
    output = Path('bin/x64') / args.config / 'net10.0-windows'
    if not args.skip_tests:
        run(ROOT / 'app/FrostCompose.App.Tests' / output / 'FrostCompose.App.Tests.exe')
    shutil.copytree(ROOT / 'app/FrostCompose.App' / output, BUILD / 'app', dirs_exist_ok=True)


def verify(tools):
    dirs = ['app/FrostCompose.App', 'app/FrostCompose.ModUI.Contracts', 'runtime', 'launcher', 'server', 'docs/dev']
    for folder in dirs:
        for f in (ROOT / folder).rglob('*'):
            if f.is_file() and not {'bin', 'obj'}.intersection(f.parts):
                if re.search(rb'bf1bot|bf1-robot|Battlefield-Director', f.read_bytes(), re.I):
                    raise SystemExit(f'Mod-specific identifier in {f}')
    contracts = Path('FrostCompose.ModUI.Contracts')
    sdk = ROOT / 'docs/dev/api'
    pairs = [(ROOT / 'runtime/sdk/fc_sdk.h', sdk / 'native/fc_sdk.h')]
    for name in ('FrostCompose.ModUI.Contracts.csproj', 'IModConfigProvider.cs', 'ModManifest.cs'):
        pairs.append((ROOT / 'app' / contracts / name, sdk / 'dotnet' / contracts / name))
    for source, mirror in pairs:
        if source.read_bytes() != mirror.read_bytes():
            raise SystemExit(f'SDK mismatch: {source} and {mirror}')
    run(tools / 'gcc.exe', '-std=c11', '-Wall', '-Wextra', '-Werror', '-fsyntax-only', '-x', 'c', pairs[0][1])
    BUILD.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=BUILD) as tmp:
        run('dotnet', 'build', pairs[1][1], '-c', 'Release', '-p:Platform=x64', '--artifacts-path', tmp, '--nologo')
    print('Core isolation and SDK parity passed', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('target', nargs='?', default='all', choices=['all', 'native', 'app', 'verify', 'ci'])
    parser.add_argument('--config', choices=['Debug', 'Release'], default='Release')
    parser.add_argument('--version', type=version_number, default='0.3.0')
    parser.add_argument('--msys-bin', default=os.environ.get('FC_MSYS_BIN'))
    parser.add_argument('--jobs', '-j', type=int, default=min(os.cpu_count() or 2, 4))
    parser.add_argument('--clean', action='store_true')
    parser.add_argument('--skip-tests', action='store_true')
    args = parser.parse_args()
    if args.target == 'ci' and args.skip_tests:
        parser.error('CI requires tests')
    if args.target != 'app':
        tools = toolchain(args.msys_bin)
        if args.target in ('verify', 'ci'):
            verify(tools)
        if args.target != 'verify':
            native(args, tools)
    if args.target in ('all', 'app', 'ci'):
        desktop(args)
    if args.target == 'ci':
        run('pwsh', '-NoProfile', '-File', 'tests/inspect_bf1_host.ps1')
        run(sys.executable, '-X', 'utf8', 'tests/datapack_smoke.py')
        run(sys.executable, '-X', 'utf8', '-m', 'unittest', 'discover', '-s', 'tests', '-p', 'test_release.py')
        run(sys.executable, '-X', 'utf8', 'tests/portable_smoke.py')


if __name__ == '__main__':
    main()
