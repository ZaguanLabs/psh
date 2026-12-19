#!/usr/bin/env python3
"""Install a private candidate, refresh tested modules, or activate a verified psh release."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import stat
import tempfile
import time

import startup

ROOT = Path(__file__).resolve().parent.parent
BASE = Path("/usr/local/psh")


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def validated_native_loaders(work, shell):
    report = work / "native-loaders.json"
    if not report.is_file():
        raise RuntimeError("missing native library evidence; run Packaging/verify.py native-loaders as your normal user")
    evidence = json.loads(report.read_text())
    if (not evidence.get("passed")
            or evidence.get("binary_sha256", {}).get("candidate") != sha(shell)
            or evidence.get("shells", {}).get("candidate") != str(shell.resolve())
            or evidence.get("driver_sha256") != sha(ROOT / "Perf/check-convfloat-loaders.py")
            or evidence.get("library_source_sha256") != sha(ROOT / "Perf/convfloat-loader-library.c")):
        raise RuntimeError("native library evidence is failed, stale or selects another shell; rerun Packaging/verify.py native-loaders")
    return evidence


def manifest(folder):
    entries = {}
    for p in sorted(folder.rglob("*")):
        key = str(p.relative_to(folder))
        if key == "psh-install.json":
            continue
        if p.lstat().st_mode & 0o6000:
            raise RuntimeError(f"unexpected privileged mode: {p}")
        if p.is_symlink():
            target = (p.parent / os.readlink(p)).resolve()
            if not target.is_relative_to(folder.resolve()):
                raise RuntimeError(f"symlink escapes release: {p}")
            entries[key] = {"symlink": os.readlink(p)}
        elif p.is_file():
            entries[key] = {"sha256": sha(p), "mode": stat.S_IMODE(p.stat().st_mode)}
        elif not p.is_dir():
            raise RuntimeError(f"unexpected file type: {p}")
    return entries


def atomic_json(path, value):
    temporary = path.with_name(path.name + ".new")
    temporary.write_text(json.dumps(value, indent=2) + "\n")
    temporary.chmod(0o644)
    os.replace(temporary, path)


def check_link(path):
    if path.exists() or path.is_symlink():
        if not path.is_symlink() or not str(path.resolve()).startswith(str(BASE) + "/"):
            raise RuntimeError(f"refusing to replace unrelated entry: {path}")
    temporary = path.with_name(path.name + ".psh-new")
    if temporary.exists() or temporary.is_symlink():
        raise RuntimeError(f"temporary path already exists: {temporary}")


def link(path, target):
    check_link(path)
    temporary = path.with_name(path.name + ".psh-new")
    temporary.symlink_to(target)
    os.replace(temporary, path)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=["candidate", "refresh-modules", "startup", "activate"])
    parser.add_argument("--apply", action="store_true", help="create missing host startup defaults after preview (startup only)")
    parser.add_argument("--build", type=Path, default=ROOT / ".work/package/latest.json")
    args = parser.parse_args()
    if args.apply and args.action != "startup":
        parser.error("--apply is only valid with startup")
    if args.action == "startup":
        identity = startup.distribution()
        proposal = startup.plan(identity)
        print(json.dumps({"distribution": identity, "directory": str(startup.ETC), "files": proposal}, indent=2))
        if not proposal:
            print("No automatic defaults for this distribution. Configure private startup files for this host; verification compares with system Zsh.")
        if args.apply:
            if os.geteuid() != 0:
                parser.error("run startup --apply with sudo")
            startup.apply(proposal)
        return
    if os.geteuid() != 0:
        parser.error("run this installation step with sudo")
    b = json.loads(args.build.read_text())
    prefix, payload, work = Path(b["prefix"]), Path(b["payload"]), Path(b["work"])
    if prefix.parent != BASE / "releases" or prefix.name != b["release"]:
        raise RuntimeError("unexpected installation prefix")
    if not payload.resolve().is_relative_to(ROOT / ".work/package"):
        raise RuntimeError("payload is outside the build area")
    expected = manifest(payload)
    record = prefix / "psh-install.json"
    if args.action == "candidate":
        if prefix.exists():
            if manifest(prefix) != expected:
                raise RuntimeError("existing candidate differs; refusing to overwrite it")
        else:
            prefix.parent.mkdir(parents=True, exist_ok=True)
            temporary = prefix.with_name(prefix.name + ".installing")
            shutil.copytree(payload, temporary, symlinks=True)
            os.replace(temporary, prefix)
        atomic_json(record, {"release": b["release"], "files": expected})
        print(f"Installed inactive candidate: {prefix}")
    elif args.action == "refresh-modules":
        if (BASE / "current").resolve() == prefix:
            raise RuntimeError("cannot replace modules in an active release; build a new release")
        previous = json.loads(record.read_text())["files"]
        if manifest(prefix) != previous:
            raise RuntimeError("installed candidate was changed outside this installer")
        allowed = {f"lib/psh/5.9.2/{name}.so" for name in ["zdraw", "zcurl", "zmdown"]}
        if b.get("settings", {}).get("symbols") == "split":
            allowed |= {f"lib/psh/5.9.2/.debug/{name}.so.debug" for name in ["zdraw", "zcurl", "zmdown"]}
        differences = {p for p in set(previous) | set(expected) if previous.get(p) != expected.get(p)}
        if not differences <= allowed:
            raise RuntimeError(f"non-module payload changes: {differences - allowed}")
        for name in differences:
            destination = prefix / name
            destination.parent.mkdir(parents=True, exist_ok=True)
            temporary = destination.with_name(destination.name + ".new")
            shutil.copy2(payload / name, temporary)
            os.replace(temporary, destination)
        atomic_json(record, {"release": b["release"], "files": expected})
        print("Published exact tested native modules:", ", ".join(sorted(differences)))
    else:
        receipt = json.loads((work / "validation.json").read_text())
        if not receipt.get("passed") or receipt["release"] != b["release"]:
            raise RuntimeError("release has no passing validation receipt")
        if manifest(prefix) != expected or receipt["payload_manifest"] != expected:
            raise RuntimeError("release differs from the tested payload")
        validated_native_loaders(work, prefix / "bin/psh")
        startup_file = work / "startup-environment.json"
        if not startup_file.is_file():
            raise RuntimeError("missing global startup evidence; run Packaging/verify.py verify")
        environment = json.loads(startup_file.read_text())
        if (not environment.get("passed")
                or environment.get("binary_sha256", {}).get("candidate") != sha(prefix / "bin/psh")
                or environment.get("shells", {}).get("candidate") != str((prefix / "bin/psh").resolve())
                or environment.get("driver_sha256") != sha(ROOT / "Packaging/check-startup.py")
                or environment.get("policy_sha256") != sha(ROOT / "Packaging/startup.py")
                or environment.get("startup_snapshot") != startup.snapshot()):
            raise RuntimeError("global startup evidence is failed or stale; rerun Packaging/verify.py verify")
        # Run framework code only in the unprivileged verifier. Activation
        # consumes its evidence and binds it to this exact installed shell.
        omz_file = work / "ohmyzsh.json"
        if not omz_file.is_file():
            raise RuntimeError("missing required Oh My Zsh evidence; run Packaging/verify.py ohmyzsh as your normal user")
        omz = json.loads(omz_file.read_text())
        if (not omz.get("passed")
                or omz.get("binary_sha256", {}).get("candidate") != sha(prefix / "bin/psh")
                or omz.get("shells", {}).get("candidate") != str((prefix / "bin/psh").resolve())
                or omz.get("driver_sha256") != sha(ROOT / "Packaging/check-ohmyzsh.py")
                or omz.get("session_sha256") != sha(ROOT / "Perf/ohmyzsh-session.zsh")):
            raise RuntimeError("Oh My Zsh evidence is failed, stale or selects a different shell; rerun Packaging/verify.py ohmyzsh")
        if not omz.get("global_startup_enabled") or omz.get("startup_snapshot") != startup.snapshot():
            raise RuntimeError("Oh My Zsh global startup evidence is stale; rerun Packaging/verify.py ohmyzsh")
        links = [(BASE / "current", Path("releases") / b["release"]),
                 (Path("/usr/local/bin/psh"), BASE / "current/bin/psh"),
                 (Path("/usr/local/bin/psh-config"), BASE / "current/bin/psh-config")]
        for path, target in links:
            check_link(path)
        for p in [BASE / "etc", BASE / "site-functions", BASE / "state"]:
            p.mkdir(parents=True, exist_ok=True)
        shells = Path("/etc/shells")
        old = shells.read_bytes()
        for path, target in links:
            link(path, target)
        if b"/usr/local/bin/psh" not in old.splitlines():
            backup = BASE / "state" / ("shells.before-" + time.strftime("%Y%m%d-%H%M%S"))
            shutil.copy2(shells, backup)
            s = shells.stat()
            new = old + (b"" if not old or old.endswith(b"\n") else b"\n") + b"/usr/local/bin/psh\n"
            fd, temporary = tempfile.mkstemp(prefix=".psh-shells-", dir="/etc")
            try:
                with os.fdopen(fd, "wb") as out:
                    out.write(new)
                    out.flush()
                    os.fsync(out.fileno())
                os.chmod(temporary, stat.S_IMODE(s.st_mode))
                os.chown(temporary, s.st_uid, s.st_gid)
                os.replace(temporary, shells)
            finally:
                if os.path.exists(temporary):
                    os.unlink(temporary)
        atomic_json(BASE / "state/active.json", {"release": b["release"], "prefix": str(prefix)})
        print(f"Activated /usr/local/bin/psh -> {prefix}/bin/psh")


if __name__ == "__main__":
    main()
