#!/usr/bin/env python3
"""Snapshot stable Zsh, stage tested modules, or verify an inactive psh release."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import pty
import pwd
import select
import shutil
import signal
import tempfile
import time
import subprocess

from audit import stable_snapshot
from install import manifest
from elf import allocated_sections, dynamic_exports, split_symbols

ROOT = Path(__file__).resolve().parent.parent
SUITES = ["core", "pshd", "zdraw", "zmdown", "zcurl", "zjson", "zhtml2md", "zoup", "ztoml"]


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def check_ohmyzsh(build, omz_root):
    work = Path(build["work"])
    log = work / "logs/ohmyzsh.log"
    report = work / "ohmyzsh.json"
    report.unlink(missing_ok=True)
    shell = Path(build["prefix"]) / "bin/psh"
    with log.open("wb") as out:
        result = subprocess.run(["python3", str(ROOT / "Packaging/check-ohmyzsh.py"),
                                 "--candidate", str(shell), "--omz", str(omz_root),
                                 "--output", str(report)],
                                stdout=out, stderr=subprocess.STDOUT, timeout=600)
    if result.returncode:
        raise RuntimeError(f"required Oh My Zsh compatibility check failed; see {log}")
    evidence = json.loads(report.read_text())
    assert evidence["passed"] and evidence["binary_sha256"]["candidate"] == sha(shell)
    return {"passed": True, "report": str(report), "report_sha256": sha(report),
            "sessions": len(evidence["runs"]), "omz": evidence["omz"],
            "theme": evidence["theme"], "configured_plugins": evidence["configured_plugins"]}


def check_native_loaders(build):
    work = Path(build["work"])
    report = work / "native-loaders.json"
    log = work / "logs/native-loaders.log"
    shell = Path(build["prefix"]) / "bin/psh"
    with log.open("wb") as out:
        result = subprocess.run(["python3", str(ROOT / "Perf/check-convfloat-loaders.py"),
                                 "--candidate", str(shell), "--output", str(report)],
                                stdout=out, stderr=subprocess.STDOUT, timeout=120)
    if result.returncode:
        raise RuntimeError(f"native library compatibility gate failed; see {log}")
    evidence = json.loads(report.read_text())
    assert evidence["passed"] and evidence["binary_sha256"]["candidate"] == sha(shell)
    return {"passed": True, "report": str(report), "report_sha256": sha(report),
            "supported": evidence["supported"], "observations": len(evidence["runs"]),
            "skips": evidence["skips"]}


def check_startup_environment(build):
    work = Path(build["work"])
    report = work / "startup-environment.json"
    log = work / "logs/startup-environment.log"
    with log.open("wb") as out:
        result = subprocess.run(["python3", str(ROOT / "Packaging/check-startup.py"),
                                 "--candidate", str(Path(build["prefix"]) / "bin/psh"),
                                 "--output", str(report)], stdout=out, stderr=subprocess.STDOUT, timeout=600)
    if result.returncode:
        raise RuntimeError(f"global startup environment gate failed; see {log}")
    evidence = json.loads(report.read_text())
    assert evidence["passed"]
    return {"passed": True, "report": str(report), "report_sha256": sha(report),
            "comparisons": len(evidence["runs"])}


def startup(shell):
    with tempfile.TemporaryDirectory(prefix="psh-startup-") as directory:
        home = Path(directory)
        trace = home / "trace"
        for name in ["zshenv", "zprofile", "zshrc", "zlogin", "zlogout"]:
            content = f"print -r -- {name} >> \"$PSH_STARTUP_TRACE\"\n"
            if name == "zshrc":
                content += "PROMPT='psh-test> '; HISTFILE=''\n"
            (home / ("." + name)).write_text(content)
        env = {"HOME": directory, "ZDOTDIR": directory, "PATH": "/usr/bin:/bin",
               "TERM": "xterm-256color", "LC_ALL": "C.UTF-8", "PSH_STARTUP_TRACE": str(trace)}
        pid, fd = pty.fork()
        if pid == 0:
            os.execve(shell, [str(shell), "-dil"], env)
        transcript = b""
        completed = False
        try:
            deadline = time.monotonic() + 15
            sent = False
            while time.monotonic() < deadline:
                if select.select([fd], [], [], 0.1)[0]:
                    try:
                        data = os.read(fd, 65536)
                    except OSError:
                        break
                    if not data:
                        break
                    transcript += data
                    if b"psh-test> " in transcript and not sent:
                        os.write(fd, b"print -r -- PSH_INTERACTIVE_OK:$options[interactive]:$options[login]; exit\n")
                        sent = True
            # Drain the PTY through EOF before reaping: a fast child can exit
            # while its final output is still waiting in the terminal buffer.
            while not completed and time.monotonic() < deadline:
                exited, status = os.waitpid(pid, os.WNOHANG)
                completed = bool(exited)
                if not completed:
                    time.sleep(0.01)
            if not completed:
                raise RuntimeError("interactive startup did not exit promptly")
            if os.waitstatus_to_exitcode(status) != 0 or b"PSH_INTERACTIVE_OK:on:on" not in transcript:
                raise RuntimeError(f"interactive login smoke failed: {transcript!r}")
            assert trace.read_text().splitlines() == ["zshenv", "zprofile", "zshrc", "zlogin", "zlogout"]
        finally:
            os.close(fd)
            if not completed:
                os.kill(pid, signal.SIGKILL)
                os.waitpid(pid, 0)
    return "interactive login PTY and all five original startup filenames passed"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=["snapshot", "stage-modules", "verify", "ohmyzsh", "native-loaders"])
    parser.add_argument("--build", type=Path, default=ROOT / ".work/package/latest.json")
    parser.add_argument("--ohmyzsh-root", type=Path, default=Path.home() / ".oh-my-zsh")
    args = parser.parse_args()
    b = json.loads(args.build.read_text())
    work, prefix, payload = map(Path, [b["work"], b["prefix"], b["payload"]])
    if args.action == "snapshot":
        for name, value in [("stable-before.json", json.dumps(stable_snapshot(), indent=2) + "\n"),
                            ("login-shell-before.txt", pwd.getpwuid(os.getuid()).pw_shell + "\n")]:
            with (work / name).open("x") as out:
                out.write(value)
        print("Saved local-only stable Zsh and login-shell snapshots")
        return
    if args.action == "ohmyzsh":
        evidence = check_ohmyzsh(b, args.ohmyzsh_root)
        print(f"Required Oh My Zsh gate passed: {evidence['sessions']} interactive sessions")
        return
    if args.action == "native-loaders":
        evidence = check_native_loaders(b)
        print(f"Native library compatibility gate passed: {evidence['observations']} observations")
        return
    reports = {name: json.loads((work / f"test-{name}.json").read_text()) for name in SUITES}
    shell = prefix / "bin/psh"
    for name, report in reports.items():
        if not report["passed"] or report["release"] != b["release"] or report["shell"] != str(shell):
            raise RuntimeError(f"suite did not pass with this psh: {name}")
        if report.get("shell_sha256", sha(shell)) != sha(shell):
            raise RuntimeError(f"suite tested a different psh: {name}")
    default_tested = {"zdraw": ROOT / "Vendor/zdraw/.build/modules/zdraw.so",
                      "zmdown": ROOT / "Vendor/zmdown/.build/modules/zmdown.so",
                      "zcurl": ROOT / "Vendor/zcurl/build/zcurl.so"}
    tested = {name: Path(reports[name]["tested_module"]) if "tested_module" in reports[name] else path
              for name, path in default_tested.items()}
    modules = Path("lib/psh/5.9.2")
    if args.action == "stage-modules":
        for name, path in tested.items():
            dst = payload / modules / (name + ".so")
            shutil.copy2(path, dst)
            if b.get("settings", {}).get("symbols") == "split":
                split_symbols(dst, dst.parent / ".debug" / (dst.name + ".debug"))
        print("Staged the three exact native modules exercised by the project suites")
        return
    before = json.loads((work / "stable-before.json").read_text())
    after = stable_snapshot()
    if before != after:
        changed = [p for p in set(before) | set(after) if before.get(p) != after.get(p)]
        raise RuntimeError(f"protected Zsh installation changed: {changed}")
    assert pwd.getpwuid(os.getuid()).pw_shell == (work / "login-shell-before.txt").read_text().strip()
    for name, entry in json.loads((ROOT / "Vendor/sources.json").read_text()).items():
        for file, digest in entry["files"].items():
            assert sha(ROOT / "Vendor" / name / file) == digest, f"vendor source changed: {name}/{file}"
        for spec in entry.get("psh_patches", []):
            if spec.get("patch"):
                assert sha(ROOT / spec["patch"]) == spec["patch_sha256"], f"vendor patch changed: {spec['patch']}"
    for file, digest in b["core_source_sha256"].items():
        assert sha(ROOT / file) == digest, f"build input changed: {file}"
    raw_shell = Path(b["core"]) / "Src/zsh"
    if b.get("settings", {}).get("profile"):
        assertions = b["settings"]["debug_assertions"]
        assert assertions == (b["settings"]["profile"] == "debug")
        for config in [Path(b["core"]) / "config.h", prefix / "include/psh/config.h"]:
            assert ("#define DEBUG 1" in config.read_text().splitlines()) == assertions, config
        if not assertions:
            profile_log = work / "logs/terminal-profile.log"
            with profile_log.open("wb") as out:
                profile = subprocess.run(["python3", str(ROOT / "Packaging/check-profile.py"),
                                          "--build", str(args.build.resolve()),
                                          "--output", str(work / "terminal-profile.json")],
                                         stdout=out, stderr=subprocess.STDOUT, timeout=90)
            if profile.returncode:
                raise RuntimeError(f"release-profile checks failed; see {profile_log}")
    assert sha(shell) == sha(payload / "bin/psh")
    if b.get("settings", {}).get("symbols") == "split":
        assert sha(raw_shell) == b["raw_shell_sha256"]
        assert sha(shell) == b["installed_shell_sha256"]
        assert allocated_sections(raw_shell) == allocated_sections(shell) == b["runtime_sections"]
        assert dynamic_exports(raw_shell) == dynamic_exports(shell)
        assert sha(prefix / b["debug_file"]) == b["debug_file_sha256"]
    else:
        assert sha(shell) == sha(raw_shell)
    if b.get("project_version"):
        harness = json.loads((work / "installed-core-harness.json").read_text())
        assert harness["status"] == 0 and harness["launcher_resolves_to_installed_shell"]
        assert harness["shell"] == str(shell) and harness["shell_sha256"] == sha(shell)
        expected_version = f"psh {b['project_version']} (zsh {b['zsh_version']})\n"
        version_env = {"PATH": "/usr/bin:/bin", "LC_ALL": "C.UTF-8"}
        assert subprocess.check_output([str(shell), "--version"], env=version_env, text=True) == expected_version
        for option, expected_value in [("--version", b["project_version"]),
                                       ("--zsh-version", b["zsh_version"]),
                                       ("--pshd", str(prefix / "libexec/pshd"))]:
            assert subprocess.check_output([str(prefix / "bin/psh-config"), option],
                                           env=version_env, text=True).strip() == expected_value
    for name, file in tested.items():
        installed_mod = prefix / modules / (name + ".so")
        staged_mod = payload / modules / (name + ".so")
        assert sha(installed_mod) == sha(staged_mod)
        if b.get("settings", {}).get("symbols") == "split":
            assert allocated_sections(file) == allocated_sections(installed_mod)
            assert dynamic_exports(file) == dynamic_exports(installed_mod)
            assert (prefix / modules / ".debug" / (name + ".so.debug")).is_file()
        else:
            assert sha(file) == sha(installed_mod)
    expected = manifest(payload)
    assert manifest(prefix) == expected
    env = {"PATH": "/usr/bin:/bin", "LC_ALL": "C.UTF-8", "PSH_PREFIX": str(prefix)}
    stable_paths = subprocess.run(["/usr/bin/zsh", "-dfc", "print -rl -- $module_path"],
                                  env=env, text=True, capture_output=True, check=True).stdout.splitlines()
    stable_modules = set()
    for directory in stable_paths:
        folder = Path(directory)
        if folder.is_dir():
            stable_modules.update(str(file.relative_to(folder)) for file in folder.rglob("*.so"))
    package_modules = {str(file.relative_to(prefix / modules)) for file in (prefix / modules).rglob("*.so")}
    if stable_modules - package_modules:
        raise RuntimeError(f"stock modules missing from psh: {sorted(stable_modules - package_modules)}")
    script = r'''
setopt errexit
[[ $ZSH_VERSION == 5.9.2 ]]
[[ $module_path == "$PSH_PREFIX/lib/psh/5.9.2" ]]
[[ ${(j.:.)fpath} == "/usr/local/psh/site-functions:$PSH_PREFIX/share/psh/5.9.2/functions" ]]
zmodload zsh/system zsh/parameter zsh/curses zsh/pcre zdraw zcurl zmdown psh/pshd psh/json psh/toml psh/sqlite psh/util psh/prof
pshd_submit -t 5000 -- /bin/echo pshd-verify-ok
pshd_poll -t 5000
[[ $PSHD_EVENT == done && $PSHD_EXIT == 0 && $PSHD_OUTPUT == $'pshd-verify-ok\n' ]]
PSHD_SIGNAL=15
pshd_exec -t 5000 -- /bin/echo pshd-exec-ok
[[ $? == 0 && $REPLY == $'pshd-exec-ok\n' && $PSHD_EVENT == done ]]
unset PSHD_SIGNAL
pshd_close
unset REPLY
psh_monons && (( REPLY > 0 )) && [[ ${(t)REPLY} == scalar ]]
psh_b64enc -- "abc" && [[ ${(t)REPLY} == scalar && $REPLY == "YWJj" ]]
unset REPLY
psh_strwidth -a -- $'\e[31mhi界\e[0m' && (( REPLY == 4 )) && [[ ${(t)REPLY} == scalar ]]
psh_b64enc -- "hello psh" && [[ $REPLY == "aGVsbG8gcHNo" ]]
psh_b64dec -- "$REPLY" && [[ $REPLY == "hello psh" ]]
psh_b64dec -- "YQ" && [[ $REPLY == "a" ]]
psh_b64dec -- "YQ==" && [[ $REPLY == "a" ]]
psh_b64dec -- "YWI" && [[ $REPLY == "ab" ]]
psh_b64dec -- "YWI=" && [[ $REPLY == "ab" ]]
! psh_b64dec -- "YQ=" 2>/dev/null
! psh_b64dec -- "YQ===" 2>/dev/null
! psh_b64dec -- "====" 2>/dev/null
! psh_b64dec -- "YWI==" 2>/dev/null
! psh_b64dec -- "ab=c" 2>/dev/null
typeset -i psh_int_stamp=0
psh_monons -v psh_int_stamp && (( psh_int_stamp > 0 )) && [[ ${(t)psh_int_stamp} == integer ]]
psh_urlencode -- "a b/c?d=1" && [[ $REPLY == "a%20b%2Fc%3Fd%3D1" ]]
psh_urldecode -- "$REPLY" && [[ $REPLY == "a b/c?d=1" ]]
psh_sha256 -- "abc" && [[ $REPLY == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad" ]]
psh_memstat && (( PSH_MEMSTAT[maxrss_kb] > 0 )) && [[ -n $REPLY ]]
autoload -Uz pshd_zle_attach pshd_zle_detach
(( $+functions[pshd_zle_attach] && $+functions[pshd_zle_detach] ))
"$PSH_PREFIX/libexec/pshd" run --psh "$PSH_PREFIX/bin/psh" -- -dfc 'zmodload psh/pshd; pshd_submit -t 5000 -- /bin/echo pshd-run-ok; pshd_poll -t 5000; [[ $PSHD_EVENT == done && $PSHD_OUTPUT == $'\''pshd-run-ok\n'\'' ]]'
setopt rematchpcre
[[ psh =~ '^p(sh)$' && $match[1] == sh ]]
unsetopt rematchpcre
autoload -Uz zjson_quote zhtml2md zoup zdraw-ui zdraw-color
zjson_quote 'psh'; [[ $REPLY == '"psh"' ]]
zjson_quote 'again'; [[ $REPLY == '"again"' ]]
zjson_get '{"app":"psh"}' /app; [[ $REPLY == psh ]]
autoload -Uz zjson
zjson
zjson_validate '{"bundled":true}'
autoload -Uz ztoml_parse
ztoml_parse $'[app]\nports = [8080, 8081]'
ztoml_get app ports 2
[[ $ZTOML_TYPE == integer && $REPLY == 8081 ]]
autoload -Uz ztoml
ztoml
ztoml_read 0 <<< 'enabled = true'
ztoml_keys
[[ ${#reply} == 1 && $reply[1] == enabled ]]
[[ $(zhtml2md <<< '<p>&copy; psh</p>') == '© psh' ]]
[[ $(zhtml2md <<< '<p>again</p>') == again ]]
zoup clean -- '<p>hello<script>bad()</script></p>'; [[ $REPLY == '<p>hello</p>' ]]
[[ $(zmdown --plain --text '**hello**') == hello ]]
typeset -A zdraw_color=(profile 16 encoding indexed)
REPLY=sentinel
zdraw-color 1; [[ $REPLY == 1 ]]
zdraw-color 2; [[ $REPLY == 2 ]]
zdraw-ui
[[ -n $functions[zdraw-ui-theme] ]]
zmodload -u zcurl
source "$PSH_PREFIX/share/psh/5.9.2/scripts/zcurl/zcurl.zsh"
zmodload -e zcurl
print -r -- PSH_PACKAGE_OK
while IFS= read -r entry; do
  if [[ $entry == *'/zsh/'*'.so'* || $entry == *'/zdraw.so'* || $entry == *'/zcurl.so'* || $entry == *'/zmdown.so'* ]]; then
    print -r -- "${entry##* }"
  fi
done < /proc/$$/maps
'''
    with tempfile.TemporaryDirectory(prefix="psh-installed-") as cwd:
        result = subprocess.run([str(shell), "-dfc", script], cwd=cwd, env=env,
                                text=True, capture_output=True, timeout=30)
    (work / "logs/installed-smoke.log").write_text(result.stdout + result.stderr)
    if result.returncode != 0 or not result.stdout.startswith("PSH_PACKAGE_OK\n"):
        raise RuntimeError(f"installed package smoke failed: {result.returncode}; see installed-smoke.log")
    mapped = sorted(set(result.stdout.splitlines()[1:]))
    assert mapped and all(path.startswith(str(prefix) + "/") for path in mapped), mapped
    for name in ["zdraw.so", "zcurl.so", "zmdown.so", "curses.so"]:
        assert any(path.endswith("/" + name) for path in mapped), name
    component_log = work / "logs/installed-components.log"
    with component_log.open("wb") as out:
        components = subprocess.run(["/usr/bin/python3", str(ROOT / "Packaging/test-installed-components.py"),
                                     "--prefix", str(prefix)], env=env,
                                    stdout=out, stderr=subprocess.STDOUT, timeout=45)
    if components.returncode != 0:
        raise RuntimeError(f"installed component tests failed; see {component_log}")
    startup_result = startup(shell)
    environment_result = check_startup_environment(b)
    native_loaders = check_native_loaders(b)
    omz_result = check_ohmyzsh(b, args.ohmyzsh_root)
    receipt = {"passed": True, "release": b["release"], "payload_manifest": expected,
               "shell_sha256": sha(shell), "native_sha256": {name: sha(file) for name, file in tested.items()},
               "suites": reports, "stable_protected_entries": len(before), "stable_unchanged": True,
               "login_shell_unchanged": True, "mapped_modules": mapped, "startup": startup_result,
               "stock_modules_preserved": sorted(stable_modules),
               "ohmyzsh": omz_result,
               "startup_environment": environment_result,
               "native_loaders": native_loaders,
               "installed_component_tests": "file hashes, relative dependencies and change-gutter PTY rendering passed"}
    if b.get("project_version"):
        receipt.update(project_version=b["project_version"], zsh_version=b["zsh_version"],
                       symbols=b["settings"]["symbols"], runtime_sections_preserved=True,
                       core_harness=harness)
        if "profile" in b["settings"]:
            receipt.update(profile=b["settings"]["profile"],
                           debug_assertions=b["settings"]["debug_assertions"])
    (work / "validation.json").write_text(json.dumps(receipt, indent=2) + "\n")
    print(f"Verified {len(before)} protected entries unchanged; all {len(reports)} suites passed")
    print(startup_result)
    print("Installed zdraw components: source loading and native change-gutter rendering passed")
    print(f"Oh My Zsh: {omz_result['sessions']} interactive sessions passed")
    print(f"Native library compatibility: {native_loaders['observations']} observations passed")
    print("Validation receipt:", work / "validation.json")


if __name__ == "__main__":
    main()
