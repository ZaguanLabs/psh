#!/usr/bin/env python3
"""Verify invocation-name diagnostic and prompt prefixes for psh and zsh."""
import argparse
import os
from pathlib import Path
import pty
import select
import subprocess
import tempfile
import time


def run_cmd(exe, argv0, args, *, stdin_data=b"", env=None, timeout=15):
    merged_env = dict(PATH="/usr/bin:/bin", LC_ALL="C.UTF-8")
    if env:
        merged_env.update(env)
    return subprocess.run(
        [argv0, *args],
        executable=str(exe),
        input=stdin_data,
        env=merged_env,
        capture_output=True,
        timeout=timeout,
    )


def run_pty(exe, argv0, args, keys, *, env=None, wait_after=0.35, timeout=10):
    merged_env = dict(PATH="/usr/bin:/bin", LC_ALL="C.UTF-8", TERM="xterm-256color")
    if env:
        merged_env.update(env)
    pid, fd = pty.fork()
    if pid == 0:
        os.execve(str(exe), [argv0, *args], merged_env)
    out = bytearray()
    try:
        deadline = time.monotonic() + timeout
        for delay, chunk in keys:
            t_end = time.monotonic() + delay
            while time.monotonic() < t_end:
                r, _, _ = select.select([fd], [], [], 0.05)
                if r:
                    try:
                        data = os.read(fd, 65536)
                        if not data:
                            break
                        out.extend(data)
                    except OSError:
                        break
            os.write(fd, chunk)
        t_end = min(time.monotonic() + wait_after, deadline)
        while time.monotonic() < deadline:
            r, _, _ = select.select([fd], [], [], 0.05)
            if r:
                try:
                    data = os.read(fd, 65536)
                    if not data:
                        break
                    out.extend(data)
                except OSError:
                    break
            wpid, status = os.waitpid(pid, os.WNOHANG)
            if wpid:
                break
            if time.monotonic() > t_end:
                break
        wpid, status = os.waitpid(pid, os.WNOHANG)
        if not wpid:
            os.kill(pid, 9)
            _, status = os.waitpid(pid, 0)
    finally:
        os.close(fd)
    return bytes(out)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--shell", type=Path, required=True)
    parser.add_argument("--module-dir", type=Path)
    args = parser.parse_args()
    exe = args.shell.resolve(strict=True)
    mod_cmd = f'module_path=({args.module_dir}); ' if args.module_dir else ''

    with tempfile.TemporaryDirectory(prefix="psh-diag-") as td:
        tmp = Path(td)
        base_env = {"HOME": td, "ZDOTDIR": td}

        for argv0, expected in [
            ("psh", "psh"),
            ("/usr/local/bin/psh", "psh"),
            ("-psh", "psh"),
            ("psh-5.9.2", "psh"),
            ("zsh", "zsh"),
            ("/usr/bin/zsh", "zsh"),
            ("-zsh", "zsh"),
            ("/", "zsh"),
            ("-", "zsh"),
        ]:
            # 1. Exact user reproducer (-fc with broken coproc pipe)
            r = run_cmd(
                exe, argv0,
                ["-fc", 'coproc /bin/false; exec {fd}>&p; sleep 0.1; trap "" PIPE; print -ru "$fd" -- x; print status=$?'],
                env=base_env,
            )
            assert r.returncode == 0, (argv0, r)
            assert r.stdout == b"status=1\n", (argv0, r.stdout)
            want_err = f"{expected}:print:1: write error: broken pipe\n".encode()
            assert r.stderr == want_err, (argv0, r.stderr, want_err)

            # 2. -c %N and $ZSH_NAME
            r = run_cmd(exe, argv0, ["-fc", 'print -r -- "${(%):-%N}"'], env=base_env)
            assert r.returncode == 0 and r.stdout == f"{expected}\n".encode(), (argv0, r)

            # 3. SHINSTDIN command not found
            r = run_cmd(exe, argv0, ["-f"], stdin_data=b"nosuchcmd_psh_diag_test\n", env=base_env)
            want_cnf = f"{expected}: command not found: nosuchcmd_psh_diag_test\n".encode()
            assert r.stderr == want_cnf, (argv0, r.stderr, want_cnf)

            # 4. PRINTEXITVALUE on stdin
            r = run_cmd(exe, argv0, ["-f"], stdin_data=b"setopt printexitvalue\nfalse\n", env=base_env)
            want_pev = f"{expected}: exit 1\n".encode()
            assert r.stderr == want_pev, (argv0, r.stderr, want_pev)

            # 5. SPROMPT default value & literal expansion (checks % escaping!)
            r = run_cmd(exe, argv0, ["-fc", 'print -r -- "$SPROMPT"'], env=base_env)
            escaped = expected.replace("%", "%%")
            want_sp = f"{escaped}: correct '%R' to '%r' [nyae]? \n".encode()
            assert r.stdout == want_sp, (argv0, r.stdout, want_sp)

            # 6. source from stdin -> funcstack/funcfiletrace caller
            src = tmp / "sourced.zsh"
            src.write_text('print -r -- "${funcfiletrace[1]}"\n')
            r = run_cmd(exe, argv0, ["-f"], stdin_data=f"source {src}\n".encode(), env=base_env)
            assert r.returncode == 0 and r.stdout == f"{expected}:1\n".encode(), (argv0, r)

            # 7. Running a script file still uses the script filename
            scr = tmp / "sample.zsh"
            scr.write_text("print -u 99 x\n")
            r = run_cmd(exe, argv0, ["-f", str(scr)], env=base_env)
            assert r.stderr.startswith(f"{scr}:print:1: ".encode()), (argv0, r.stderr)

        # 7b. Restricted psh (rpsh) uses psh: prefix; sh/ksh emulation retains zsh: (B01cd.ztst)
        r = run_cmd(exe, "rpsh", ["-fc", "/bin/false"], env=base_env)
        assert r.stderr == b"psh:1: /bin/false: restricted\n", r
        for emul in ("sh", "ksh"):
            r = run_cmd(exe, emul, ["-fc", "cd"], env={"ZDOTDIR": td})
            assert r.stderr == b"zsh:cd:1: HOME not set\n", (emul, r)

        # 8. Verify dynamic modules (zsh/zle, zsh/complete, and zsh/pcre when enabled) resolve symbols cleanly
        r = run_cmd(exe, "psh", ["-fc", f"{mod_cmd}zmodload zsh/zle zsh/complete && print ok"], env=base_env)
        assert r.returncode == 0 and r.stdout == b"ok\n" and not r.stderr, r
        if args.module_dir and (args.module_dir / "zsh/pcre.so").is_file():
            r = run_cmd(exe, "psh", ["-fc", f"{mod_cmd}zmodload zsh/pcre && [[ abc =~ b ]] && print ok"], env=base_env)
            assert r.returncode == 0 and r.stdout == b"ok\n" and not r.stderr, r

        # 9. Interactive PTY checks for IGNOREEOF (ZLE & non-ZLE), rm *, and SIGHUPed jobs
        rm_dir = tmp / "rmdir"
        rm_dir.mkdir()
        (rm_dir / "a.txt").write_text("1\n")
        (rm_dir / "b.txt").write_text("2\n")

        for argv0, expected in [("psh", "psh"), ("zsh", "zsh")]:
            # ZLE IGNOREEOF
            out = run_pty(
                exe, argv0, ["-fi"],
                [(0.3, b"setopt ignoreeof\n"), (0.2, b"\x04"), (0.2, b"exit\n")],
                env=base_env,
            )
            assert f"{expected}: use 'exit' to exit.".encode() in out, (argv0, out)

            # Non-ZLE IGNOREEOF (Src/init.c:1833)
            out = run_pty(
                exe, argv0, ["-fi", "+Z"],
                [(0.3, b"setopt ignoreeof\n"), (0.2, b"\x04"), (0.2, b"exit\n")],
                env=base_env,
            )
            assert f"{expected}: use 'exit' to exit.".encode() in out, (argv0, out)

            # rm * confirmation (Src/utils.c checkrmall)
            out = run_pty(
                exe, argv0, ["-fi", "+Z"],
                [(0.3, f"cd {rm_dir}; unsetopt rmstarsilent\n".encode()), (0.2, b"rm *\n"), (0.2, b"n\n"), (0.2, b"exit\n")],
                env=base_env,
            )
            assert f"{expected}: sure you want to delete all 2 files in ".encode() in out, (argv0, out)
            assert (rm_dir / "a.txt").exists() and (rm_dir / "b.txt").exists()

            # Job termination message (Src/jobs.c printjob)
            out = run_pty(
                exe, argv0, ["-fi", "+Z"],
                [(0.3, b"setopt monitor notify\n"), (0.2, b"sleep 10 &\n"), (0.2, b"kill -TERM $!; wait\n"), (0.2, b"exit\n")],
                env=base_env,
            )
            assert f"{expected}: ".encode() in out or b"terminated" in out, (argv0, out)

    print("All invocation-name diagnostic and prompt prefix checks passed!")


if __name__ == "__main__":
    main()
