"""Package a fresh Desktop, Server or full release from a tested native build."""
import argparse
import hashlib
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import zipfile

try:
    from scripts.release_notes import version_number
except ImportError:
    from release_notes import version_number

ROOT = Path(__file__).resolve().parents[1]
DIST = ROOT / 'dist'
NATIVE = ('fc_launcher.exe', 'fc_runtime.dll', 'fc_server.exe')
DEFAULT_DATAPACK = ROOT / 'datapack' / 'bf1-5161504-3.0.1.fcdatapack'
RELEASE_README_NAME = '使用说明.txt'
RELEASE_README_TEXT = '请在全英文目录下解压启动器，并根据指引导入datapack即可使用\r\n'


def wrap_release_bundle(inner_zip: Path, inner_name: str, datapack: Path, output: Path):
    """Wrap Frost-Compose-Launcher.zip + datapack + 使用说明.txt into a single release ZIP."""
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent) as tmp:
        path = Path(tmp) / output.name
        with zipfile.ZipFile(path, 'w', compression=zipfile.ZIP_STORED, allowZip64=True) as z:
            z.write(inner_zip, inner_name)
            z.write(datapack, datapack.name)
            z.writestr(RELEASE_README_NAME, RELEASE_README_TEXT.encode('utf-8'))
        with zipfile.ZipFile(path) as z:
            if z.testzip() is not None:
                raise SystemExit(f'Release bundle verification failed: {output}')
        path.replace(output)
    print(f'{output.name}: {output.stat().st_size:,} bytes (bundled with {datapack.name})', flush=True)


def archive(source, output, *, sdk=False):
    output.parent.mkdir(parents=True, exist_ok=True)
    if output.resolve().is_relative_to(source.resolve()):
        raise SystemExit('Keep the ZIP outside its input directory')
    with tempfile.TemporaryDirectory(dir=output.parent) as tmp:
        path = Path(tmp) / output.name
        with zipfile.ZipFile(path, 'w', zipfile.ZIP_DEFLATED) as z:
            for item in sorted(source.rglob('*')):
                rel = item.relative_to(source)
                if sdk and {'bin', 'obj'}.intersection(rel.parts):
                    continue
                if item.is_file() or (item.is_dir() and not any(item.iterdir())):
                    z.write(item, rel.as_posix())
        with zipfile.ZipFile(path) as z:
            if not z.namelist() or z.testzip() is not None:
                raise SystemExit(f'Archive verification failed: {output}')
        path.replace(output)
    print(f'{output.name}: {output.stat().st_size:,} bytes', flush=True)


def assemble(kind, folder, config, version, mods):
    folder.mkdir(parents=True, exist_ok=False)
    for sub in ('bin', 'mods', 'shared_assets', 'mods-data', 'logs', 'state', 'datapacks-v3'):
        (folder / sub).mkdir()
    server = kind == 'server'
    for name in NATIVE if server else NATIVE[:2]:
        shutil.copy2(ROOT / 'build' / name, folder / 'bin' / name)
    for mod in mods:
        subprocess.run([folder / 'bin/fc_launcher.exe', 'mod', 'install', '--file', mod.resolve(strict=True),
                        '--mods-dir', folder / 'mods'], cwd=folder, check=True)
    # A missing selection permits manifest defaults and first-time migration. [] means disable all.
    (folder / 'mods-data/@fc').mkdir(exist_ok=True)
    if server:
        subprocess.run([folder / 'bin/fc_server.exe', 'init-config', '--out', folder / 'server.example.json'],
                       cwd=folder, check=True)
        shutil.copy2(ROOT / 'server/README-Server.txt', folder)
        for item in folder.rglob('*'):
            if re.match(r'FrostCompose\.exe|PresentationFramework|WindowsBase|wpfgfx|coreclr|hostfxr', item.name, re.I):
                raise SystemExit(f'Desktop component in Server package: {item}')
        return
    (folder / 'backups').mkdir()
    publish = ['dotnet', 'publish', 'app/FrostCompose.App/FrostCompose.App.csproj', '-c', config,
               '-p:Platform=x64', '-p:Version=' + version, '--nologo']
    if kind == 'full':
        publish.extend(['-r', 'win-x64', '--self-contained', 'true', '-p:PublishTrimmed=false',
                        '-p:PublishSingleFile=false', '-p:SatelliteResourceLanguages=zh-Hans%3Bzh-Hant%3Ben'])
    else:
        publish.append('--no-self-contained')
    with tempfile.TemporaryDirectory(dir=DIST) as tmp:
        subprocess.run([*publish, '-o', tmp], cwd=ROOT, check=True)
        if not (Path(tmp) / 'FrostCompose.exe').is_file():
            raise SystemExit('Desktop executable missing')
        shutil.copytree(tmp, folder, dirs_exist_ok=True, ignore=shutil.ignore_patterns('*.pdb'))


def release(folder, version, config, datapack: Path | None = None):
    if folder.exists() and any(folder.iterdir()):
        raise SystemExit(f'Choose an empty --out-dir for the release: {folder}')
    folder.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=folder.parent) as tmp:
        stage = Path(tmp) / 'release'
        stage.mkdir()
        for kind, suffix, inner_name in [
            ('desktop', '', 'Frost-Compose-Launcher.zip'),
            ('full', '-full', 'Frost-Compose-Launcher.zip'),
            ('server', '-server', 'Frost-Compose-Server.zip'),
        ]:
            src = Path(tmp) / kind
            assemble(kind, src, config, version, [])
            out_zip = stage / f'Frost Compose_{version}{suffix}.zip'
            if datapack is not None:
                inner_zip = Path(tmp) / f'{kind}-{inner_name}'
                archive(src, inner_zip)
                wrap_release_bundle(inner_zip, inner_name, datapack, out_zip)
            else:
                archive(src, out_zip)
        archive(ROOT / 'docs/dev', stage / f'FrostCompose-ModSDK-{version}.zip', sdk=True)
        with (stage / 'SHA256SUMS.txt').open('w', encoding='utf-8', newline='\n') as sums:
            for path in sorted(stage.glob('*.zip')):
                with path.open('rb') as f:
                    print(hashlib.file_digest(f, 'sha256').hexdigest(), path.name, sep='  ', file=sums)
        if folder.exists():
            folder.rmdir()
        stage.rename(folder)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('kind', choices=['desktop', 'full', 'server', 'release'])
    parser.add_argument('--config', choices=['Debug', 'Release'], default='Release')
    parser.add_argument('--version', type=version_number, default='0.3.0')
    parser.add_argument('--bundle-mod', action='append', type=Path, default=[])
    parser.add_argument('--datapack', type=Path, default=None,
                        help='Optional .fcdatapack to bundle into release ZIPs (defaults to tracked datapack if present)')
    parser.add_argument('--no-datapack', action='store_true',
                        help='Do not wrap release ZIPs with the tracked datapack')
    parser.add_argument('--out-dir', type=Path, help='Fresh unpacked directory, or release destination')
    parser.add_argument('--out-zip', type=Path)
    args = parser.parse_args()
    DIST.mkdir(exist_ok=True)
    if args.kind == 'release':
        if args.bundle_mod or args.out_zip:
            parser.error('release generates framework-only packages; use --out-dir')
        dp = None
        if not args.no_datapack:
            cand = args.datapack or (DEFAULT_DATAPACK if DEFAULT_DATAPACK.is_file() else None)
            if cand is not None:
                if not cand.is_file():
                    raise SystemExit(f'Datapack not found: {cand}')
                dp = cand
        release((args.out_dir or DIST / 'release').absolute(), args.version, args.config, datapack=dp)
        return
    name = {'desktop': 'Portable', 'full': 'Full', 'server': 'Server'}[args.kind]
    output = args.out_zip or DIST / f'FrostCompose-{name}.zip'
    with tempfile.TemporaryDirectory(dir=DIST) as tmp:
        folder = (args.out_dir or Path(tmp) / name).absolute()
        if folder.exists():
            parser.error(f'Choose a new --out-dir; directory already exists: {folder}')
        assemble(args.kind, folder, args.config, args.version, args.bundle_mod)
        archive(folder, output)


if __name__ == '__main__':
    main()
