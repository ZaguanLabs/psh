#!/usr/bin/env python3
"""Test bundled projects with the installed inactive psh; do not activate it."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import time

ROOT = Path(__file__).resolve().parent.parent


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def stage_native_project(name, entry, work):
    source_root = ROOT / "Vendor" / name
    target_root = work / "test-native" / name
    if target_root.exists():
        shutil.rmtree(target_root)
    for rel, digest in entry["files"].items():
        src = source_root / rel
        if sha(src) != digest:
            raise RuntimeError(f"vendored source changed: {name}/{rel}")
        dst = target_root / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src, dst)
    for spec in entry.get("psh_patches", []):
        patch_rel = spec.get("patch")
        if not patch_rel:
            continue
        patch_path = ROOT / patch_rel
        if sha(patch_path) != spec["patch_sha256"]:
            raise RuntimeError(f"vendor patch changed: {patch_rel}")
        target = target_root / spec["file"]
        if sha(target) != spec["upstream_sha256"]:
            raise RuntimeError(f"unexpected pre-patch bytes for {name}/{spec['file']}")
        with patch_path.open("rb") as data:
            subprocess.run(["patch", "--batch", "--silent", str(target)], stdin=data, check=True)
        if sha(target) != spec["patched_sha256"]:
            raise RuntimeError(f"unexpected post-patch bytes for {name}/{spec['file']}")
    return target_root


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, default=ROOT / ".work/package/latest.json")
    parser.add_argument("--suite", action="append", choices=["core", "pshd", "zdraw", "zmdown", "zcurl", "zjson", "zhtml2md", "zoup", "ztoml"])
    parser.add_argument("--jobs", type=int, default=3)
    args = parser.parse_args()
    b = json.loads(args.build.read_text())
    work, core = Path(b["work"]), Path(b["core"])
    shell = Path(b["prefix"]) / "bin/psh"
    sources = json.loads((ROOT / "Vendor/sources.json").read_text())
    shim = work / "test-bin"
    shim.mkdir(exist_ok=True)
    if not (shim / "zsh").exists():
        (shim / "zsh").symlink_to(shell)
    if (shim / "zsh").resolve() != shell.resolve():
        raise RuntimeError("test shim does not select this psh")
    env = dict(os.environ, PATH=f"{shim}:/usr/bin:/bin", LC_ALL="C.UTF-8",
               ZSH_TEST_SHELL=str(shell), ZSH_BIN=str(shell), ZSH_BUILD_ROOT=str(core),
               ZHTML2MD_TEST_ZSH=str(shell))
    # An interactive parent can export its own system Zsh function path.
    # Let this candidate initialize fpath from its compiled private defaults.
    env.pop("FPATH", None)
    selected = args.suite or ["core", "pshd", "zdraw", "zmdown", "zcurl", "zjson", "zhtml2md", "zoup", "ztoml"]
    native_roots = {}
    tested_modules = {}
    native_outputs = {
        "zdraw": ".build/modules/zdraw.so",
        "zmdown": ".build/modules/zmdown.so",
        "zcurl": "build/zcurl.so",
    }
    for name in ("zdraw", "zmdown", "zcurl"):
        if name in selected:
            native_roots[name] = stage_native_project(name, sources[name], work)
            tested_modules[name] = native_roots[name] / native_outputs[name]
    zjson_source = ROOT / "Vendor/zjson"
    zjson_root = stage_native_project("zjson", sources["zjson"], work) if "zjson" in selected else zjson_source
    zjson_installed = Path(b["prefix"]) / "share/psh" / b["zsh_version"] / "scripts/zjson"
    zjson_tests = [
        (zjson_root, ["tests/run.zsh"]),
        (ROOT, [ROOT / "Packaging/test-zjson-index.zsh",
                zjson_source / "zjson.zsh", zjson_installed / "zjson.zsh"]),
    ]
    suites = {
        "core": [(core, ["python3", str(ROOT / "Packaging/core-test.py"),
                         "--build", str(args.build.resolve())], {})],
        "pshd": [(ROOT / "Pshd", ["make", "fuzz", f"BUILD_DIR={work / 'pshd-test'}"], {}),
                 (ROOT / "Pshd", ["python3", "tests/test_pshd.py",
                                  str(Path(b["prefix"]) / "libexec/pshd"),
                                  str(Path(b["prefix"]) / "lib/psh" / b["zsh_version"]),
                                  str(shell),
                                  str(Path(b["prefix"]) / "bin/psh-config")], {})],
        "zdraw": [(native_roots.get("zdraw", ROOT / "Vendor/zdraw"),
                   ["make", "test", f"ZSH_BIN={shell}"], {})],
        "zmdown": [(native_roots.get("zmdown", ROOT / "Vendor/zmdown"),
                    ["make", "test"], {})],
        "zcurl": [(native_roots.get("zcurl", ROOT / "Vendor/zcurl"),
                   ["make", "test", f"ZSH_SRC={core}"], {})],
        "zjson": [(cwd, [str(shell), "-df", *map(str, script)], {"LC_ALL": locale})
                  for locale in ["C", "C.UTF-8"]
                  for cwd, script in zjson_tests],
        "zhtml2md": [(ROOT / "Vendor/zhtml2md", [str(shell), "-df", "tests/run.zsh"], {})],
        "zoup": [(ROOT / "Vendor/zoup", [str(shell), "-df", "scripts/test.zsh"], {})],
        "ztoml": [(ROOT / "Vendor/ztoml", [str(shell), "-df", "tests/smoke.zsh"], {"LC_ALL": locale})
                  for locale in ["C", "C.UTF-8"]],
    }

    def run(name):
        host_digest = hashlib.sha256(shell.read_bytes()).hexdigest()
        rows = []
        for number, (cwd, command, overrides) in enumerate(suites[name]):
            log = work / "logs" / f"test-{name}-{number}.log"
            started = time.monotonic()
            print(f"Testing {name} ({overrides.get('LC_ALL', 'C.UTF-8')}); log: {log}", flush=True)
            with log.open("wb") as out:
                try:
                    result = subprocess.run(command, cwd=cwd, env=dict(env, **overrides),
                                            stdin=subprocess.DEVNULL,
                                            stdout=out, stderr=subprocess.STDOUT, timeout=1800)
                    status = result.returncode
                except subprocess.TimeoutExpired:
                    status = 124
            rows.append({"command": command, "cwd": str(cwd), "overrides": overrides,
                         "status": status, "seconds": round(time.monotonic() - started, 3), "log": str(log)})
            print(f"{name}: exit {status} ({rows[-1]['seconds']}s)", flush=True)
        if hashlib.sha256(shell.read_bytes()).hexdigest() != host_digest:
            raise RuntimeError("installed test shell changed during the suite")
        report = {"release": b["release"], "shell": str(shell), "shell_sha256": host_digest, "FPATH_unset": True, "environment": {
            key: env[key] for key in ["PATH", "LC_ALL", "ZSH_TEST_SHELL", "ZSH_BIN", "ZSH_BUILD_ROOT", "ZHTML2MD_TEST_ZSH"]},
                  "runs": rows, "passed": all(row["status"] == 0 for row in rows)}
        if name in tested_modules:
            report["tested_module"] = str(tested_modules[name])
        (work / f"test-{name}.json").write_text(json.dumps(report, indent=2) + "\n")
        return report["passed"]

    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        passed = list(pool.map(run, selected))
    raise SystemExit(0 if all(passed) else 1)


if __name__ == "__main__":
    main()
