"""Smoke-test fresh Desktop and Server packages from a different CWD, without a game."""
from pathlib import Path
import hashlib
import json
import subprocess
import sys
import tempfile
import zipfile

ROOT = Path(__file__).resolve().parents[1]


def inventory(root):
    return {p.relative_to(root): (hashlib.sha256(p.read_bytes()).digest(), p.stat().st_mtime_ns)
            for tree in ("mods", "shared_assets") for p in (root / tree).rglob("*") if p.is_file()}


def exercise(kind, folder):
    archive = folder / f"{kind}.zip"
    original = folder / kind
    subprocess.run([sys.executable, ROOT / "scripts/package.py", kind, "--out-dir", original,
                    "--out-zip", archive], cwd=ROOT, check=True)
    with zipfile.ZipFile(archive) as z:
        assert not z.testzip()
        assert "mods-data/@fc/" in z.namelist() and "shared_assets/" in z.namelist()
    print(kind, hashlib.sha256(archive.read_bytes()).hexdigest(), flush=True)
    root = folder / ("移动 安装 " + kind)
    original.rename(root)
    cli = root / "bin/fc_launcher.exe"

    def run(*args, ok=True):
        res = subprocess.run([cli, *args, "--json"], cwd=folder, capture_output=True, encoding="utf-8")
        assert (res.returncode == 0) == ok, (args, res.stdout, res.stderr)
        return json.loads(res.stdout) if ok else None

    assert run("mod", "list")["mods"] == []
    run("mod", "verify", "--profile", "server")
    run("asset", "list")
    src = root / "config/example"
    src.mkdir(parents=True)
    (src / "config.json").write_text("{}")
    (src / "config.meta.json").write_text('{"revision":1}')
    (root / "mods/enabled_mods.json").write_text("[]")
    raw = b"portable-asset" * 8192
    sha = hashlib.sha256(raw).hexdigest()
    legacy = folder / (kind + "-old")
    version = legacy / "sample" / sha
    version.mkdir(parents=True)
    (version / "data.bin").write_bytes(raw)
    (version / "asset.json").write_text(json.dumps(dict(schema_version=1, format="fcasset", asset_id="sample",
        version="1.0.0", payload_file="data.bin", size=len(raw), sha256=sha, target_host_build="5161504")))
    args = ["--legacy-assets-dir", legacy]
    check = run("state", "inspect", *args)
    assert Path(check["target_moddata_root"]) == root / "mods-data" and check["ready_count"] == 3, check
    assert run("state", "migrate", *args)["migrated_files"] == 3
    assert not list((root / "shared_assets").iterdir())
    assert run("state", "migrate", *args, "--import-assets")["imported_assets"] == 1
    before = inventory(root)
    verify = ["asset", "verify", "--asset-id", "sample", "--sha256", sha]
    cold = run(*verify, "--force-rehash")
    warm = run(*verify)
    assert cold["payload_bytes_read"] == len(raw)
    assert warm["payload_bytes_read"] in (0, len(raw))
    print(kind, "cold/warm", cold["payload_bytes_read"], warm["payload_bytes_read"])
    run("state", "backup", "--out", root / "backups/first")
    run("state", "backup", "--out", root / "mods/invalid", ok=False)
    run("state", "reset", "example")
    assert not (root / "mods-data/example").exists() and (src / "config.json").exists()
    assert before == inventory(root)
    assert not (folder / "mods-data").exists()
    # Junction to a protected directory. Use a temporary fixture with an explicitly bounded lifetime.
    junction = root / "mods-data/linked"
    subprocess.run(["pwsh", "-NoProfile", "-NonInteractive", "-Command",
                    "New-Item -ItemType Junction -Path ./mods-data/linked -Target (Resolve-Path ./mods).Path | Out-Null"],
                   cwd=root, check=True)
    try:
        run("state", "reset", "linked", ok=False)
        assert inventory(root) == before
    finally:
        junction.rmdir()


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="fc_portable_") as tmp:
        for layout in ("desktop", "server"):
            exercise(layout, Path(tmp))
