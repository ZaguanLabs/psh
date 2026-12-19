#!/usr/bin/env python3
"""Comprehensive unit, PTY, flow-control, security, chaos, and soak tests for pshd + psh/pshd."""
import http.server
import os
import re
import signal
import socket
import socketserver
import ssl
import stat
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

PSHD_BIN = sys.argv[1]
MOD_DIR = sys.argv[2]
PSH_BIN = sys.argv[3] if len(sys.argv) > 3 else "psh"
PSH_CONFIG_BIN = sys.argv[4] if len(sys.argv) > 4 else "psh-config"
BUILD_ID = subprocess.check_output([PSH_CONFIG_BIN, "--build-id"], text=True).strip()


def run_psh(script: str, env=None, timeout=30):
    full = (
        f'emulate -R zsh\n'
        f'module_path=("{MOD_DIR}" $module_path)\n'
        f'zmodload psh/pshd || exit 99\n'
        f'PSHD_BIN="{PSHD_BIN}"\n'
        f'BUILD_ID="{BUILD_ID}"\n'
        f'{script}\n'
    )
    return subprocess.run(
        [PSH_BIN, "-fc", full],
        env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        text=True, timeout=timeout,
    )


def pid_alive(pid: int) -> bool:
    if pid <= 1:
        return False
    p = Path(f"/proc/{pid}/stat")
    if not p.exists():
        return False
    try:
        txt = p.read_text()
        state = txt[txt.rfind(")") + 2:].split()[0]
        return state != "Z"
    except OSError:
        return False


def wait_ints(path: Path, count: int, timeout: float = 4.0):
    dl = time.monotonic() + timeout
    while time.monotonic() < dl:
        if path.exists():
            vals = [int(x) for x in path.read_text().split() if x.isdigit()]
            if len(vals) >= count:
                return vals
        time.sleep(0.02)
    return []


def test_handshake_and_basic():
    # Wrong build-id must fail fast (spawned pshd expects exact build-id; simulate mismatch by binary wrapper)
    r = run_psh('''
        pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
        pshd_submit -c /tmp -S -- /bin/sh -c 'pwd; echo err_line >&2; exit 7' || exit 2
        jid=$REPLY
        pshd_poll || exit 3
        print -r -- "ev=$PSHD_EVENT id=$PSHD_JOB_ID exit=$PSHD_EXIT spawn_err=$PSHD_SPAWN_ERR out=[$PSHD_OUTPUT] err=[$PSHD_STDERR]"
        pshd_submit -- /nonexistent_pshd_cmd_xyz || exit 4
        pshd_poll || exit 5
        print -r -- "bad_exit=$PSHD_EXIT bad_spawn=$PSHD_SPAWN_ERR"
        pshd_close
    ''')
    assert r.returncode == 0, r.stderr
    assert "ev=done id=1 exit=7 spawn_err=0 out=[/tmp\n] err=[err_line\n]" in r.stdout, r.stdout
    assert "bad_exit=127 bad_spawn=1" in r.stdout, r.stdout


def test_env_scrub_and_deltas_and_rlimit():
    env = dict(os.environ, CODEX_API_KEY="topsecret-key", OPENAI_API_KEY="openai-secret",
               CUSTOM_APP_SECRET="my-secret", KEEP_ME="yes")
    r = run_psh('''
        pshd_open -u CUSTOM_APP_SECRET "$PSHD_BIN" "$BUILD_ID" || exit 1
        pshd_submit -e ADDED=hello -u KEEP_ME -- /bin/sh -c 'echo "C=${CODEX_API_KEY:-NONE} O=${OPENAI_API_KEY:-NONE} X=${CUSTOM_APP_SECRET:-NONE} K=${KEEP_ME:-NONE} A=${ADDED:-NONE}"' || exit 2
        pshd_poll || exit 3
        print -r -- "$PSHD_OUTPUT"
        # RLIMIT_FSIZE = 4096 bytes -> writing 32 KiB to file must fail / truncate at <=4096
        tmpf=$(mktemp)
        pshd_submit -f 4096 -- /bin/sh -c "dd if=/dev/zero of=$tmpf bs=1024 count=32 2>/dev/null; echo rc=\\$?" || exit 4
        pshd_poll || exit 5
        sz=$(stat -c %s "$tmpf")
        rm -f "$tmpf"
        print -r -- "fsize=$sz"
        pshd_close
    ''', env=env)
    assert r.returncode == 0, r.stderr
    assert "C=NONE O=NONE X=NONE K=NONE A=hello" in r.stdout, r.stdout
    m = re.search(r"fsize=(\d+)", r.stdout)
    assert m and int(m.group(1)) <= 4096, r.stdout


def test_large_stdin_and_bidirectional_no_deadlock():
    """Send 300 KiB (>64 KiB pipe buffer) over MSG_STDIN while 6 jobs blast 200 KiB back each."""
    r = run_psh('''
        pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
        # Build a 300 KiB payload in Zsh
        local chunk="${(pl:1024::Z:)}" payload=""
        for _ in {1..300}; do payload+="$chunk"; done
        # Queue 6 jobs that each emit 200 KiB back to fill the daemon->client socket buffer
        for _ in {1..6}; do
            pshd_submit -m 262144 -t 10000 -- python3 -c 'import sys; sys.stdout.write("B"*204800)' || exit 2
        done
        # Submit a stdin-pipe job and push 300 KiB (>64 KiB pipe) + EOF while responses are queued!
        pshd_submit -I -t 10000 -- /usr/bin/wc -c || exit 3
        wc_id=$REPLY
        pshd_send "$wc_id" -e "$payload" || exit 4
        local -i done_cnt=0 wc_bytes=0 big_ok=0
        while (( done_cnt < 7 )); do
            pshd_poll -t 10000 || exit 5
            [[ $PSHD_EVENT == done ]] || continue
            (( done_cnt++ ))
            if (( PSHD_JOB_ID == wc_id )); then
                wc_bytes=${PSHD_OUTPUT//[^0-9]/}
            elif (( ${#PSHD_OUTPUT} == 204800 )); then
                (( big_ok++ ))
            fi
        done
        print -r -- "wc_bytes=$wc_bytes big_ok=$big_ok"
        pshd_close
    ''')
    assert r.returncode == 0, f"rc={r.returncode} err={r.stderr} out={r.stdout}"
    assert "wc_bytes=307200 big_ok=6" in r.stdout, r.stdout


def test_explicit_cancel_emits_done():
    """Explicit pshd_cancel (immediate & graceful) must emit MSG_DONE with PSHD_CANCELLED=1."""
    r = run_psh('''
        pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
        pshd_submit -t 10000 -- /bin/sleep 20 || exit 2
        j1=$REPLY
        pshd_cancel "$j1" || exit 3
        pshd_poll -t 3000 || exit 4
        print -r -- "j1 ev=$PSHD_EVENT id=$PSHD_JOB_ID canc=$PSHD_CANCELLED exit=$PSHD_EXIT"

        # Graceful cancel on SIGTERM-ignoring job -> escalates after 100ms grace
        pshd_submit -t 10000 -g 100 -- /bin/sh -c 'trap "" TERM; sleep 20' || exit 5
        j2=$REPLY
        pshd_cancel "$j2" -g || exit 6
        pshd_poll -t 3000 || exit 7
        print -r -- "j2 ev=$PSHD_EVENT id=$PSHD_JOB_ID canc=$PSHD_CANCELLED exit=$PSHD_EXIT"
        pshd_close
    ''')
    assert r.returncode == 0, r.stderr
    assert "j1 ev=done id=1 canc=1 exit=130" in r.stdout, r.stdout
    assert "j2 ev=done id=2 canc=1 exit=130" in r.stdout, r.stdout


def test_multi_fd_poll():
    """pshd_poll -i fd1 -i fd2 must wake immediately on external FD readiness."""
    with tempfile.TemporaryDirectory(prefix="pshd-mfd-") as td:
        f1 = Path(td) / "p1"
        f2 = Path(td) / "p2"
        os.mkfifo(f1)
        os.mkfifo(f2)
        r = run_psh(f'''
            zmodload zsh/system
            pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
            sysopen -rw -o nonblock,cloexec -u fd1 "{f1}" || exit 2
            sysopen -rw -o nonblock,cloexec -u fd2 "{f2}" || exit 3
            print -ru "$fd2" -- wake
            pshd_poll -i "$fd1" -i "$fd2" -t 2000
            rc=$?
            print -r -- "rc=$rc ev=$PSHD_EVENT ready=$PSHD_READY_FD list=${{(j:,:)PSHD_READY_FDS}} expect=$fd2"
            exec {{fd1}}<&- {{fd2}}<&-
            pshd_close
        ''')
        assert r.returncode == 0, r.stderr
        m = re.search(r"rc=3 ev=fd ready=(\d+) list=(\d+) expect=(\d+)", r.stdout)
        assert m and m.group(1) == m.group(3) and m.group(2) == m.group(3), r.stdout


def test_scoped_child_lease_isolation():
    """Delegated child attached via pshd_lease/pshd_attach cannot touch parent jobs;
    child death cleans up only child jobs while parent jobs continue."""
    with tempfile.TemporaryDirectory(prefix="pshd-lease-") as td:
        child_pid_f = Path(td) / "child_job.pid"
        r = run_psh(f'''
            zmodload zsh/zselect
            pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
            # Parent starts job #1 that sleeps 0.4s then prints parent-ok
            pshd_submit -t 5000 -- /bin/sh -c 'sleep 0.4; echo parent-ok' || exit 2
            pjob=$REPLY
            pshd_lease || exit 3
            lease_fd=$PSHD_LEASE_FD
            # Spawn child shell inheriting lease_fd
            "{PSH_BIN}" -fc '
                module_path=("{MOD_DIR}" $module_path)
                zmodload psh/pshd zsh/zselect || exit 1
                pshd_attach '"$lease_fd"' || exit 2
                # Try to cancel parent job #1 -> must be ignored!
                pshd_cancel '"$pjob"' || true
                # Run child own job
                pshd_submit -t 5000 -- /bin/echo child-ok || exit 3
                pshd_poll -t 3000 || exit 4
                print -r -- "child_out=$PSHD_OUTPUT"
                # Start a long child job then exit without closing -> pshd must kill it!
                pshd_submit -t 30000 -- /bin/sh -c "echo \\$\\$ > {child_pid_f}; exec sleep 30" || exit 5
                zselect -t 15 || true
            '
            child_rc=$?
            exec {{lease_fd}}>&-
            # Wait for parent job #1 to finish intact
            pshd_poll -t 3000 || exit 6
            print -r -- "child_rc=$child_rc parent_ev=$PSHD_EVENT parent_id=$PSHD_JOB_ID parent_out=[$PSHD_OUTPUT]"
            pshd_close
        ''')
        assert r.returncode == 0, f"rc={r.returncode} err={r.stderr} out={r.stdout}"
        assert "child_out=child-ok" in r.stdout, r.stdout
        assert "child_rc=0 parent_ev=done parent_id=1 parent_out=[parent-ok\n]" in r.stdout, r.stdout
        cpids = wait_ints(child_pid_f, 1, timeout=1.0)
        assert len(cpids) == 1
        time.sleep(0.2)
        alive = pid_alive(cpids[0])
        if alive:
            os.kill(cpids[0], signal.SIGKILL)
        assert not alive, f"Leased child job {cpids[0]} survived child disconnect!"


def test_stdin_pipe():
    r = run_psh('''
        pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
        pshd_submit -I -t 5000 -- /bin/cat || exit 2
        jid=$REPLY
        pshd_send "$jid" "hello " || exit 3
        pshd_send "$jid" -e "stdin!" || exit 4
        pshd_poll || exit 5
        print -r -- "out=[$PSHD_OUTPUT] exit=$PSHD_EXIT"
        pshd_close
    ''')
    assert r.returncode == 0, r.stderr
    assert "out=[hello stdin!] exit=0" in r.stdout, r.stdout


def test_pty_interactive_and_resize():
    r = run_psh('''
        zmodload zsh/zselect
        pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
        pshd_submit -p 25x90 -t 5000 -- /bin/sh -c 'stty size; read line; echo "GOT:$line"; stty size' || exit 2
        jid=$REPLY
        zselect -t 10
        pshd_resize "$jid" 40 120 || exit 3
        zselect -t 5
        pshd_send "$jid" $'ping\\n' || exit 4
        pshd_poll || exit 5
        print -r -- "exit=$PSHD_EXIT"
        print -r -- "$PSHD_OUTPUT"
        pshd_close
    ''')
    assert r.returncode == 0, r.stderr
    assert "exit=0" in r.stdout, r.stdout
    assert "25 90" in r.stdout and "GOT:ping" in r.stdout and "40 120" in r.stdout, r.stdout


def test_slot_supersede_and_monotonic_debounce():
    with tempfile.TemporaryDirectory(prefix="pshd-deb-") as td:
        log = Path(td) / "ran.log"
        r = run_psh(f'''
            zmodload zsh/zselect
            pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
            for k in 1 2 3 4 5; do
                pshd_submit -s preview -d 70 -t 5000 -- /bin/sh -c "echo run-$k >> '{log}'; echo res-$k" || exit 2
                zselect -t 1
            done
            pshd_poll -t 2000 || exit 3
            print -r -- "ev=$PSHD_EVENT out=[$PSHD_OUTPUT]"
            pshd_close
        ''')
        assert r.returncode == 0, r.stderr
        assert "ev=done out=[res-5\n]" in r.stdout, r.stdout
        ran = log.read_text().strip().splitlines()
        assert ran == ["run-5"], f"Expected only run-5 to execute, got: {ran}"


def test_utf8_and_ansi_safe_truncation():
    r = run_psh('''
        pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
        pshd_submit -m 1024 -t 5000 -- python3 -c '
import sys
chunk = "nål 🎉 \x1b[38;5;208mcolored\x1b[0m line\\n"
sys.stdout.write(chunk * 300)
sys.stdout.write("FINAL_UTF8_✓\\n")
' || exit 2
        pshd_poll || exit 3
        print -r -- "trunc=$PSHD_TRUNCATED"
        print -rn -- "$PSHD_OUTPUT"
        pshd_close
    ''')
    assert r.returncode == 0, r.stderr
    assert "trunc=1" in r.stdout
    assert "[... output omitted ...]" in r.stdout
    assert "FINAL_UTF8_✓" in r.stdout
    # Also verify raw bytes are valid UTF-8 with no trailing split ESC before marker
    marker_idx = r.stdout.index("\n[... output omitted ...]\n")
    assert r.stdout[marker_idx - 1] != "\x1b"


def test_credit_flow_control_and_interleaved_async():
    """Noisy streaming job with 0 remaining credits must not head-of-line-block a quick job or stats."""
    r = run_psh('''
        zmodload zsh/zselect
        pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
        # Start noisy progress-streaming job (max_bytes=2048 -> initial credit 2048)
        pshd_submit -P -m 2048 -t 5000 -- python3 -c '
import sys, time
for i in range(40):
    sys.stdout.write(("x" * 200) + "\\n")
    sys.stdout.flush()
    time.sleep(0.015)
' || exit 2
        noisy=$REPLY
        # Concurrently submit a fast job and query stats (tests interleaved async queueing in psh_pshd.c!)
        pshd_submit -t 5000 -- /bin/echo fast-ok || exit 3
        fast=$REPLY
        pshd_stats || exit 4
        saw_fast=0
        saw_prog=0
        for _ in {1..20}; do
            pshd_poll -t 2000 || break
            if [[ $PSHD_EVENT == progress && $PSHD_JOB_ID == $noisy ]]; then
                (( saw_prog++ ))
            elif [[ $PSHD_EVENT == done && $PSHD_JOB_ID == $fast ]]; then
                saw_fast=1
                print -r -- "fast_out=[$PSHD_OUTPUT]"
                break
            fi
        done
        pshd_cancel "$noisy" || true
        print -r -- "saw_fast=$saw_fast saw_prog=$saw_prog"
        pshd_close
    ''')
    assert r.returncode == 0, r.stderr
    assert "fast_out=[fast-ok\n]" in r.stdout and "saw_fast=1" in r.stdout, r.stdout


def test_detached_job_policy():
    """JOB_DETACHED (-D) must survive pshd exit, whereas default jobs are killed."""
    with tempfile.TemporaryDirectory(prefix="pshd-det-") as td:
        pidfile = Path(td) / "det.pid"
        r = run_psh(f'''
            zmodload zsh/zselect
            pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
            pshd_submit -D -- /bin/sh -c 'echo $$ > "{pidfile}"; exec sleep 20' || exit 2
            zselect -t 15
            pshd_close
        ''')
        assert r.returncode == 0, r.stderr
        pids = wait_ints(pidfile, 1, timeout=2.0)
        assert len(pids) == 1
        time.sleep(0.2)
        survived = pid_alive(pids[0])
        if survived:
            os.kill(pids[0], signal.SIGKILL)
        assert survived, "Detached job (-D) should have survived pshd shutdown"


def test_chaos_sigkill_orphan_blocked_backpressure_dual():
    # 1. App SIGKILL with double-fork + setsid orphan
    with tempfile.TemporaryDirectory(prefix="pshd-chaos-") as td:
        pidfile = Path(td) / "orphan.pid"
        code = (
            f"import os, time; "
            f"p=os.fork(); (os._exit(0) if p>0 else None); os.setsid(); "
            f"p2=os.fork(); (os._exit(0) if p2>0 else None); "
            f"open({str(pidfile)!r},'w').write(str(os.getpid())+'\\n'); time.sleep(30)"
        )
        app = subprocess.Popen(
            [PSH_BIN, "-fc",
             f'module_path=("{MOD_DIR}" $module_path); zmodload psh/pshd zsh/zselect; '
             f'pshd_open "{PSHD_BIN}" "{BUILD_ID}" || exit 1; '
             f'pshd_submit -t 30000 -- python3 -c {code!r}; zselect -t 3000'],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )
        pids = wait_ints(pidfile, 1, timeout=4.0)
        assert len(pids) == 1
        app.kill()
        app.wait()
        time.sleep(0.35)
        alive = pid_alive(pids[0])
        if alive:
            os.kill(pids[0], signal.SIGKILL)
        assert not alive, f"Orphan {pids[0]} survived app SIGKILL!"

    # 2. Blocked-shell timeout + SIGTERM->grace->SIGKILL
    with tempfile.TemporaryDirectory(prefix="pshd-to-") as td:
        pidfile = Path(td) / "to.pid"
        sh = f'trap "" TERM; echo $$ > "{pidfile}"; sleep 30'
        t0 = time.monotonic()
        app = subprocess.Popen(
            [PSH_BIN, "-fc",
             f'module_path=("{MOD_DIR}" $module_path); zmodload psh/pshd zsh/zselect; '
             f'pshd_open "{PSHD_BIN}" "{BUILD_ID}" || exit 1; '
             f'pshd_submit -t 250 -g 150 -- /bin/sh -c {sh!r}; '
             f'zselect -t 100; '
             f'pshd_poll -t 2000; print -r -- "exit=$PSHD_EXIT to=$PSHD_TIMED_OUT"; pshd_close'],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        pids = wait_ints(pidfile, 1, timeout=3.0)
        assert pids
        while time.monotonic() - t0 < 0.65:
            time.sleep(0.02)
        alive_while_blocked = pid_alive(pids[0])
        out, _ = app.communicate(timeout=5)
        if pid_alive(pids[0]):
            os.kill(pids[0], signal.SIGKILL)
        assert not alive_while_blocked, "Job was not killed while shell was blocked!"
        assert "exit=124 to=1" in out, out

    # 3. 128 MiB backpressure + 0 leftover spill files + dumpable check + dual-daemon isolation
    with tempfile.TemporaryDirectory(prefix="pshd-bp-") as td:
        emitter = Path(td) / "emit_128m"
        src = Path(td) / "emit_128m.c"
        src.write_text(
            '#include <string.h>\n#include <unistd.h>\n'
            'int main(void){ static char b[65536]; memset(b,65,sizeof(b)); b[sizeof(b)-1]=10;'
            ' for(int i=0;i<2048;i++) if(write(1,b,sizeof(b))<=0) return 1;'
            ' const char *e="TAIL_OK\\n"; return write(1,e,strlen(e))>0?0:1; }\n'
        )
        subprocess.run(["cc", "-O2", str(src), "-o", str(emitter)], check=True)
        env = dict(os.environ, XDG_RUNTIME_DIR=td)
        r = run_psh(f'''
            zmodload zsh/zselect
            pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
            # Verify PR_SET_DUMPABLE=0 blocks reading /proc/$PSHD_PID/fd
            ls "/proc/$PSHD_PID/fd" >/dev/null 2>&1 && exit 77
            pshd_submit -F -m 16384 -t 10000 -- "{emitter}" || exit 2
            zselect -t 45
            pshd_poll -t 5000 || exit 3
            print -r -- "exit=$PSHD_EXIT trunc=$PSHD_TRUNCATED tail=${{PSHD_OUTPUT[-8,-1]}}"
            pshd_stats; print -r -- "$REPLY"
            pshd_close
        ''', env=env)
        assert r.returncode == 0, f"rc={r.returncode} err={r.stderr} out={r.stdout}"
        assert "exit=0 trunc=1 tail=TAIL_OK\n" in r.stdout, r.stdout
        assert list(Path(td).glob("pshd-spill-*")) == []

    # 4. Dual-app isolation: kill daemon 1 mid-job, verify app 1 gets dead cleanly & app 2 keeps working
    with tempfile.TemporaryDirectory(prefix="pshd-dual-") as td:
        d1_pid_f = Path(td) / "d1.pid"
        a1 = subprocess.Popen(
            [PSH_BIN, "-fc",
             f'module_path=("{MOD_DIR}" $module_path); zmodload psh/pshd; '
             f'pshd_open "{PSHD_BIN}" "{BUILD_ID}" || exit 1; '
             f'print -r -- "$PSHD_PID" > "{d1_pid_f}"; '
             f'pshd_submit -t 10000 -- /bin/sleep 10 || exit 1; '
             f'pshd_poll -t 5000; print -r -- "a1_rc=$? a1_ev=$PSHD_EVENT"'],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        a2 = subprocess.Popen(
            [PSH_BIN, "-fc",
             f'module_path=("{MOD_DIR}" $module_path); zmodload psh/pshd zsh/zselect; '
             f'pshd_open "{PSHD_BIN}" "{BUILD_ID}" || exit 1; '
             f'zselect -t 30; '
             f'pshd_submit -t 5000 -- /bin/echo app2-alive || exit 1; '
             f'pshd_poll -t 5000 || exit 1; print -r -- "a2_out=$PSHD_OUTPUT"; pshd_close'],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        d1_pids = wait_ints(d1_pid_f, 1, timeout=3.0)
        assert d1_pids
        os.kill(d1_pids[0], signal.SIGKILL)
        out1, _ = a1.communicate(timeout=5)
        out2, _ = a2.communicate(timeout=5)
        assert "a1_rc=2 a1_ev=dead" in out1, out1
        assert "a2_out=app2-alive" in out2, out2


def test_500_job_soak_and_flight_recorder():
    r = run_psh('''
        pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
        pshd_stats; s0="$REPLY"
        for i in {1..500}; do
            pshd_submit -t 5000 -- /bin/true || exit 1
            pshd_poll -t 5000 || exit 1
        done
        pshd_stats; s1="$REPLY"
        pshd_close
        print -r -- "S0: $s0"
        print -r -- "S1: $s1"
    ''')
    assert r.returncode == 0, r.stderr
    m0 = re.search(r"S0: .*open_fds=(\d+).*pss_kb=(\d+)", r.stdout)
    m1 = re.search(r"S1: .*open_fds=(\d+).*completed=(\d+).*pss_kb=(\d+)", r.stdout)
    assert m0 and m1, r.stdout
    fd0, pss0 = int(m0.group(1)), int(m0.group(2))
    fd1, comp1, pss1 = int(m1.group(1)), int(m1.group(2)), int(m1.group(3))
    assert fd0 == fd1, f"FD leak: {fd0} -> {fd1}"
    assert comp1 == 500, comp1
    assert pss1 < 1024, f"PSS grew unexpectedly: {pss0} -> {pss1} kB"
    assert "\ntrace id=500 " in r.stdout, "Missing flight-recorder trace entries"


def test_auto_bootstrap_and_pshd_run():
    """1) Zero-boilerplate auto-bootstrap via compiled-in defaults (no PSHD_BIN/PSHD_BUILD_ID).
    2) Single-entry `pshd run` launcher mode (0 handshake RTT, native exit code, orphan cleanup)."""
    env = dict(os.environ)
    env.pop("PSHD_BIN", None)
    env.pop("PSHD_BUILD_ID", None)
    env.pop("PSHD_INHERITED_FD", None)
    # 1. Auto-bootstrap without calling pshd_open or setting env vars!
    r = run_psh('''
        pshd_submit -t 5000 -- /bin/echo auto-ok || exit 1
        pshd_poll -t 5000 || exit 2
        print -r -- "ev=$PSHD_EVENT exit=$PSHD_EXIT out=[$PSHD_OUTPUT]"
        pshd_close
    ''', env=env)
    assert r.returncode == 0, f"rc={r.returncode} err={r.stderr} out={r.stdout}"
    assert "ev=done exit=0 out=[auto-ok\n]" in r.stdout, r.stdout

    # 2. `pshd run` launcher mode: zero pshd_open, propagates exit code 42, cleans up orphaned job!
    with tempfile.TemporaryDirectory(prefix="pshd-run-") as td:
        pidf = Path(td) / "bg.pid"
        script = (
            f'emulate -R zsh; module_path=("{MOD_DIR}" $module_path); zmodload psh/pshd || exit 99; '
            f'pshd_submit -t 5000 -- /bin/echo launched-ok || exit 1; '
            f'pshd_poll -t 5000 || exit 2; '
            f'print -r -- "run_out=$PSHD_OUTPUT"; '
            f'pshd_submit -t 30000 -- /bin/sh -c "echo \\$\\$ > {pidf}; exec sleep 30" || exit 3; '
            f'zmodload zsh/zselect; zselect -t 15 || true; '
            f'exit 42'
        )
        p = subprocess.run(
            [PSHD_BIN, "run", "--psh", PSH_BIN, "--", "-fc", script],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=15,
        )
        assert p.returncode == 42, f"Expected exit 42, got {p.returncode}: {p.stderr}"
        assert "run_out=launched-ok" in p.stdout, p.stdout
        pids = wait_ints(pidf, 1, timeout=1.0)
        assert len(pids) == 1
        time.sleep(0.25)
        alive = pid_alive(pids[0])
        if alive:
            os.kill(pids[0], signal.SIGKILL)
        assert not alive, f"Background job {pids[0]} survived `pshd run` exit!"


def test_bidirectional_child_streams():
    """Long-lived bidirectional child stream (MCP/ACP model): line framing, separate stderr,
    backpressure credits, and clean EOF termination."""
    r = run_psh('''
        pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
        pshd_stream -l -S -m 4096 -- python3 -u -c '
import sys
sys.stderr.write("ready-err\\n")
sys.stderr.flush()
for line in sys.stdin:
    sys.stdout.write("ECHO:" + line)
    sys.stdout.flush()
' || exit 2
        sid=$REPLY
        pshd_send "$sid" $'req-1\\nreq-2\\n' || exit 3
        pshd_send "$sid" -e $'req-3\\n' || exit 4
        local -a out_lines=() err_lines=()
        while true; do
            pshd_poll -t 5000 || exit 5
            if [[ $PSHD_EVENT == stream_data ]]; then
                pshd_credit "$sid" 4096 || exit 6
                if [[ $PSHD_STREAM == stdout ]]; then out_lines+=("${PSHD_OUTPUT%$'\\n'}")
                else err_lines+=("${PSHD_OUTPUT%$'\\n'}"); fi
            elif [[ $PSHD_EVENT == done && $PSHD_JOB_ID == $sid ]]; then
                print -r -- "exit=$PSHD_EXIT out=${(j:,:)out_lines} err=${(j:,:)err_lines}"
                break
            fi
        done
        pshd_close
    ''')
    assert r.returncode == 0, f"rc={r.returncode} err={r.stderr} out={r.stdout}"
    assert "exit=0 out=ECHO:req-1,ECHO:req-2,ECHO:req-3 err=ready-err" in r.stdout, r.stdout


def test_unix_socket_listener_and_connect():
    """AF_UNIX listener + client inside one pshd: 0600 perms, line framing, half-close, auto-unlink."""
    with tempfile.TemporaryDirectory(prefix="pshd-ux-") as td:
        sock_path = Path(td) / "relay.sock"
        r = run_psh(f'''
            pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
            pshd_listen -l -r -m 0600 "{sock_path}" || exit 2
            lid=$REPLY
            perm=$(stat -c %a "{sock_path}")
            pshd_connect -l "{sock_path}" || exit 3
            cid=$REPLY
            pshd_sock_send "$cid" -e $'hello-relay\\nsecond-line\\n' || exit 4
            local srv_conn=0 closed=0
            local -a received=()
            for _ in {{1..12}}; do
                pshd_poll -t 3000 || break
                case "$PSHD_EVENT" in
                    sock_accept) srv_conn=$PSHD_CONN_ID ;;
                    sock_data)
                        if (( PSHD_CONN_ID == srv_conn )); then
                            received+=("${{PSHD_OUTPUT%$'\\n'}}")
                        elif (( PSHD_CONN_ID == cid )); then
                            print -r -- "cli_got=${{PSHD_OUTPUT%$'\\n'}}"
                        fi ;;
                    sock_eof)
                        if (( PSHD_CONN_ID == srv_conn )); then
                            pshd_sock_send "$srv_conn" -e $'pong\\n' || exit 5
                        fi ;;
                    sock_closed)
                        (( closed++ ))
                        (( closed >= 2 )) && break ;;
                esac
            done
            pshd_sock_close "$lid"
            print -r -- "perm=$perm srv_got=${{(j:,:)received}} closed=$closed"
            pshd_close
        ''')
        assert r.returncode == 0, f"rc={r.returncode} err={r.stderr} out={r.stdout}"
        assert "cli_got=pong" in r.stdout, r.stdout
        assert "perm=600 srv_got=hello-relay,second-line" in r.stdout, r.stdout
        assert not sock_path.exists(), "Listener socket file was not unlinked on close!"


def test_http_lazy_dlopen_buffered_sse_https_unix_and_cancel():
    """Lazy-dlopen libcurl HTTP/SSE:
    1) Verify libcurl is NOT loaded (0 overhead) until first pshd_http call.
    2) Buffered POST with secret Authorization header (never leaked to children).
    3) Line-delimited SSE streaming interleaved with concurrent subprocess job.
    4) Instant mid-stream cancel on infinite SSE endpoint.
    5) Local AF_UNIX HTTP (--unix-socket) and HTTPS (--cacert)."""

    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, fmt, *args):
            pass

        def do_POST(self):
            n = int(self.headers.get("Content-Length", "0"))
            body = self.rfile.read(n)
            auth = self.headers.get("Authorization", "")
            resp = f"auth={auth} body={body.decode()}".encode()
            self.send_response(200)
            self.send_header("X-Echo", "yes")
            self.send_header("Content-Length", str(len(resp)))
            self.end_headers()
            self.wfile.write(resp)

        def do_GET(self):
            if self.path == "/sse":
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.end_headers()
                for i in range(1, 5):
                    self.wfile.write(f"data: token-{i}\n".encode())
                    self.wfile.flush()
                    time.sleep(0.02)
            elif self.path == "/infinite":
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.end_headers()
                try:
                    for i in range(1000):
                        self.wfile.write(f"data: tick-{i}\n".encode())
                        self.wfile.flush()
                        time.sleep(0.05)
                except OSError:
                    pass
            elif self.path == "/bigstream":
                payload = b"A" * 262144
                self.send_response(200)
                self.send_header("Content-Length", str(len(payload)))
                self.end_headers()
                for off in range(0, len(payload), 8192):
                    self.wfile.write(payload[off:off + 8192])
                    self.wfile.flush()
            else:
                self.send_response(200)
                self.send_header("Content-Length", "2")
                self.end_headers()
                self.wfile.write(b"ok")

    class ThreadedHTTP(socketserver.ThreadingMixIn, http.server.HTTPServer):
        daemon_threads = True

    srv = ThreadedHTTP(("127.0.0.1", 0), Handler)
    port = srv.server_address[1]
    t = threading.Thread(target=srv.serve_forever, daemon=True)
    t.start()

    # Also start a small HTTPS server with self-signed cert & Unix-socket HTTP server
    with tempfile.TemporaryDirectory(prefix="pshd-http-") as td:
        cert = Path(td) / "cert.pem"
        key = Path(td) / "key.pem"
        subprocess.run(
            ["openssl", "req", "-x509", "-nodes", "-newkey", "rsa:2048",
             "-keyout", str(key), "-out", str(cert), "-days", "1",
             "-subj", "/CN=127.0.0.1", "-addext", "subjectAltName=IP:127.0.0.1"],
            check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )
        tls_srv = ThreadedHTTP(("127.0.0.1", 0), Handler)
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.load_cert_chain(str(cert), str(key))
        tls_srv.socket = ctx.wrap_socket(tls_srv.socket, server_side=True)
        tls_port = tls_srv.server_address[1]
        threading.Thread(target=tls_srv.serve_forever, daemon=True).start()

        usock_path = Path(td) / "http.sock"

        class UnixHTTPServer(socketserver.ThreadingMixIn, socketserver.UnixStreamServer):
            daemon_threads = True
            def finish_request(self, request, client_address):
                Handler(request, ("unix", 0), self)

        usrv = UnixHTTPServer(str(usock_path), Handler)
        threading.Thread(target=usrv.serve_forever, daemon=True).start()

        try:
            r = run_psh(f'''
                pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
                # 1. Before any HTTP call: cap bit 4 (HTTP_LOADED) must be 0 and PSS tiny!
                pshd_stats; s_before="$REPLY"
                print -r -- "BEFORE: $s_before"

                # 2. Buffered POST with secret header
                pshd_http -X POST -H "Authorization: Bearer supersecret-123" -d '{{"hi":1}}' -t 5000 "http://127.0.0.1:{port}/post" || exit 2
                h1=$REPLY
                pshd_poll -t 5000 || exit 3
                print -r -- "POST: ev=$PSHD_EVENT st=$PSHD_HTTP_STATUS out=[$PSHD_OUTPUT] err=[$PSHD_ERROR]"

                # 3. Streaming SSE (-l) concurrent with a subprocess job!
                pshd_http -l -t 5000 "http://127.0.0.1:{port}/sse" || exit 4
                h_sse=$REPLY
                pshd_submit -t 5000 -- /bin/echo concurrent-job-ok || exit 5
                j_con=$REPLY
                local -a sse_lines=()
                local sse_done=0 job_done=0 got_head=0
                while (( ! sse_done || ! job_done )); do
                    pshd_poll -t 5000 || exit 6
                    case "$PSHD_EVENT" in
                        http_head) (( PSHD_HTTP_ID == h_sse )) && got_head=$PSHD_HTTP_STATUS ;;
                        http_data)
                            if (( PSHD_HTTP_ID == h_sse )); then
                                sse_lines+=("${{PSHD_OUTPUT%$'\\n'}}")
                                pshd_credit "$h_sse" 16384 || exit 7
                            fi ;;
                        http_done) (( PSHD_HTTP_ID == h_sse )) && sse_done=1 ;;
                        done) (( PSHD_JOB_ID == j_con )) && {{ job_done=1; print -r -- "CONCUR=[$PSHD_OUTPUT]"; }} ;;
                    esac
                done
                print -r -- "SSE: head=$got_head lines=${{(j:|:)sse_lines}}"

                # 4. Infinite SSE cancelled mid-stream -> instant http_done cancelled=1
                pshd_http -l -t 10000 "http://127.0.0.1:{port}/infinite" || exit 8
                h_inf=$REPLY
                while true; do
                    pshd_poll -t 5000 || exit 9
                    if [[ $PSHD_EVENT == http_data && $PSHD_HTTP_ID == $h_inf ]]; then
                        pshd_cancel "$h_inf" || exit 10
                    elif [[ $PSHD_EVENT == http_done && $PSHD_HTTP_ID == $h_inf ]]; then
                        print -r -- "INF_CANCEL: canc=$PSHD_CANCELLED"
                        break
                    fi
                done

                # 5. HTTPS with --cacert
                pshd_http --cacert "{cert}" -t 5000 "https://127.0.0.1:{tls_port}/ok" || exit 11
                pshd_poll -t 5000 || exit 12
                print -r -- "HTTPS: st=$PSHD_HTTP_STATUS out=[$PSHD_OUTPUT]"

                # 6. Unix-socket HTTP (--unix-socket)
                pshd_http --unix-socket "{usock_path}" -t 5000 "http://localhost/ok" || exit 13
                pshd_poll -t 5000 || exit 14
                print -r -- "UNIX_HTTP: st=$PSHD_HTTP_STATUS out=[$PSHD_OUTPUT]"

                # 7. Chunked stream backpressure (CURL_WRITEFUNC_PAUSE + pshd_credit resume)
                pshd_http -s -m 4096 -t 5000 "http://127.0.0.1:{port}/bigstream" || exit 15
                h_big=$REPLY
                local big_bytes=0
                while true; do
                    pshd_poll -t 5000 || exit 16
                    if [[ $PSHD_EVENT == http_data && $PSHD_HTTP_ID == $h_big ]]; then
                        (( big_bytes += ${{#PSHD_OUTPUT}} ))
                        pshd_credit "$h_big" 8192 || exit 17
                    elif [[ $PSHD_EVENT == http_done && $PSHD_HTTP_ID == $h_big ]]; then
                        print -r -- "BIGSTREAM: st=$PSHD_HTTP_STATUS bytes=$big_bytes"
                        break
                    fi
                done

                pshd_stats; print -r -- "AFTER: $REPLY"
                pshd_close
            ''')
            assert r.returncode == 0, f"rc={r.returncode} err={r.stderr} out={r.stdout}"
            m_before = re.search(r"BEFORE: .*caps=(\d+).*pss_kb=(\d+)", r.stdout)
            m_after = re.search(r"AFTER: .*caps=(\d+).*pss_kb=(\d+)", r.stdout)
            assert m_before and m_after, r.stdout
            assert (int(m_before.group(1)) & 4) == 0, "libcurl should NOT be loaded before first HTTP call!"
            assert int(m_before.group(2)) < 512, f"Idle PSS too high before HTTP: {m_before.group(2)} kB"
            assert (int(m_after.group(1)) & 4) == 4, "PSHD_CAP_HTTP_LOADED should be set after HTTP!"
            assert 'POST: ev=http_done st=200 out=[auth=Bearer supersecret-123 body={"hi":1}] err=[]' in r.stdout, r.stdout
            assert "CONCUR=[concurrent-job-ok\n]" in r.stdout, r.stdout
            assert "SSE: head=200 lines=data: token-1|data: token-2|data: token-3|data: token-4" in r.stdout, r.stdout
            assert "INF_CANCEL: canc=1" in r.stdout, r.stdout
            assert "HTTPS: st=200 out=[ok]" in r.stdout, r.stdout
            assert "UNIX_HTTP: st=200 out=[ok]" in r.stdout, r.stdout
            assert "BIGSTREAM: st=200 bytes=262144" in r.stdout, r.stdout
        finally:
            srv.shutdown()
            tls_srv.shutdown()
            usrv.shutdown()


def test_timers_oneshot_repeat_slot_and_cancel():
    """Native monotonic timers: one-shot, named slot supersede (debounce), repeating + cancel."""
    r = run_psh('''
        pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
        # 1. Named slot debounce: first timer in slot 'deb' should be replaced by second
        pshd_timer -s deb 40 old-tag || exit 2
        pshd_timer -s deb 60 new-tag || exit 3
        t_deb=$REPLY

        # 2. Repeating timer every 30ms
        pshd_timer -r 30 heartbeat || exit 4
        t_rep=$REPLY

        local -a tags=()
        local rep_count=0
        while (( rep_count < 3 )); do
            pshd_poll -t 3000 || exit 5
            if [[ $PSHD_EVENT == timer ]]; then
                tags+=("$PSHD_TAG:$PSHD_TIMER_FIRES")
                if (( PSHD_TIMER_ID == t_rep )); then
                    rep_count=$PSHD_TIMER_FIRES
                    (( rep_count == 3 )) && pshd_cancel "$t_rep"
                fi
            fi
        done
        # Wait briefly to confirm repeating timer stopped and old-tag never fired
        pshd_poll -t 120
        local after_rc=$?
        if (( after_rc == 0 && PSHD_EVENT == timer )); then
            tags+=("$PSHD_TAG:$PSHD_TIMER_FIRES")
            pshd_poll -t 120
            after_rc=$?
        fi
        print -r -- "TAGS=${(j:,:)tags} AFTER_RC=$after_rc"
        pshd_close
    ''')
    assert r.returncode == 0, f"rc={r.returncode} err={r.stderr} out={r.stdout}"
    assert "old-tag" not in r.stdout, f"Superseded slot timer fired! {r.stdout}"
    assert "new-tag:1" in r.stdout, r.stdout
    assert "heartbeat:1" in r.stdout and "heartbeat:2" in r.stdout and "heartbeat:3" in r.stdout, r.stdout
    assert "heartbeat:4" not in r.stdout, f"Cancelled repeating timer still fired! {r.stdout}"
    assert "AFTER_RC=4" in r.stdout, r.stdout


def test_watch_inotify_file_dir_debounce_and_unwatch():
    """Lazy Linux inotify watcher: 0 FDs before use, coalescing debounce, create/modify, unwatch."""
    if sys.platform != "linux":
        return
    with tempfile.TemporaryDirectory(prefix="pshd-watch-") as td:
        r = run_psh(f'''
            pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
            pshd_stats; print -r -- "BEFORE: $REPLY"
            pshd_watch -d 30 "{td}" || exit 2
            wid=$REPLY
            pshd_stats; print -r -- "AFTER: $REPLY"
            # Burst of writes should coalesce via -d 30
            print -r -- "v1" > "{td}/notes.txt"
            print -r -- "v2" >> "{td}/notes.txt"
            pshd_poll -t 3000 || exit 3
            print -r -- "EV=$PSHD_EVENT ID=$PSHD_WATCH_ID NAME=$PSHD_WATCH_NAME MASK=$PSHD_WATCH_MASK"
            pshd_unwatch "$wid" || exit 4
            print -r -- "v3" >> "{td}/notes.txt"
            pshd_poll -t 120
            print -r -- "AFTER_UNWATCH_RC=$?"
            pshd_close
        ''')
        assert r.returncode == 0, f"rc={r.returncode} err={r.stderr} out={r.stdout}"
        mb = re.search(r"BEFORE: .*caps=(\d+)", r.stdout)
        ma = re.search(r"AFTER: .*caps=(\d+)", r.stdout)
        assert mb and ma, r.stdout
        assert (int(mb.group(1)) & 8) == 0, "inotify should be lazy (caps bit 8 == 0 before watch)"
        assert (int(ma.group(1)) & 8) == 8, "PSHD_CAP_WATCH should be set after pshd_watch"
        assert "EV=watch" in r.stdout and "NAME=notes.txt" in r.stdout, r.stdout
        assert ("create" in r.stdout or "modify" in r.stdout), r.stdout
        assert "AFTER_UNWATCH_RC=4" in r.stdout, r.stdout


def test_http_head_upload_download_connect_timeout_and_reuse():
    """HTTP v3: -I HEAD, -f 2 MiB streaming upload, -o 2 MiB streaming download, keep-alive reuse."""
    import hashlib
    peer_ports = set()
    big_blob = (b"0123456789ABCDEF" * (131072))  # 2 MiB (> PSHD_MAX_FRAME & > PSHD_MAX_CAPTURE)
    big_sha = hashlib.sha256(big_blob).hexdigest()

    class H(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"
        disable_nagle_algorithm = True
        def log_message(self, *a): pass

        def do_HEAD(self):
            peer_ports.add(self.client_address[1])
            self.send_response(200)
            self.send_header("Content-Length", "12345")
            self.send_header("X-Head-Ok", "yes")
            self.send_header("Connection", "keep-alive")
            self.end_headers()

        def do_POST(self):
            peer_ports.add(self.client_address[1])
            n = int(self.headers.get("Content-Length", "0"))
            data = self.rfile.read(n)
            digest = hashlib.sha256(data).hexdigest().encode()
            self.send_response(200)
            self.send_header("Content-Length", str(len(digest)))
            self.send_header("Connection", "keep-alive")
            self.end_headers()
            self.wfile.write(digest)

        def do_GET(self):
            peer_ports.add(self.client_address[1])
            if self.path == "/big":
                self.send_response(200)
                self.send_header("Content-Length", str(len(big_blob)))
                self.send_header("Connection", "keep-alive")
                self.end_headers()
                self.wfile.write(big_blob)
            else:
                self.send_response(200)
                self.send_header("Content-Length", "2")
                self.send_header("Connection", "keep-alive")
                self.end_headers()
                self.wfile.write(b"ok")

    class S(socketserver.ThreadingMixIn, http.server.HTTPServer):
        daemon_threads = True

    srv = S(("127.0.0.1", 0), H)
    port = srv.server_address[1]
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    try:
        with tempfile.TemporaryDirectory(prefix="pshd-http3-") as td:
            up_file = Path(td) / "upload.bin"
            down_file = Path(td) / "download.bin"
            up_file.write_bytes(big_blob)
            r = run_psh(f'''
                pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
                # 1. HEAD (-I) must complete immediately with headers and empty body
                pshd_http -I --connect-timeout 2000 -t 5000 "http://127.0.0.1:{port}/head" || exit 2
                pshd_poll -t 5000 || exit 3
                print -r -- "HEAD: st=$PSHD_HTTP_STATUS len=${{#PSHD_OUTPUT}} has_hdr=${{${{PSHD_HTTP_HEADERS[(I)X-Head-Ok]}}:+yes}}"

                # 2. Streaming 2 MiB file upload (-f)
                pshd_http -X POST -f "{up_file}" -t 10000 "http://127.0.0.1:{port}/up" || exit 4
                pshd_poll -t 10000 || exit 5
                print -r -- "UPLOAD: st=$PSHD_HTTP_STATUS sha=$PSHD_OUTPUT"

                # 3. Streaming 2 MiB file download (-o) in O(1) RAM
                pshd_http -o "{down_file}" -t 10000 "http://127.0.0.1:{port}/big" || exit 6
                pshd_poll -t 10000 || exit 7
                print -r -- "DOWN: st=$PSHD_HTTP_STATUS bytes=$PSHD_BYTES outlen=${{#PSHD_OUTPUT}}"

                # 4. Keep-alive connection reuse over 4 sequential requests
                for _ in {{1..4}}; do
                    pshd_http -t 5000 "http://127.0.0.1:{port}/ok" || exit 8
                    pshd_poll -t 5000 || exit 9
                done
                pshd_close
            ''')
            assert r.returncode == 0, f"rc={r.returncode} err={r.stderr} out={r.stdout}"
            assert "HEAD: st=200 len=0 has_hdr=yes" in r.stdout, r.stdout
            assert f"UPLOAD: st=200 sha={big_sha}" in r.stdout, r.stdout
            assert "DOWN: st=200 bytes=2097152 outlen=0" in r.stdout, r.stdout
            assert hashlib.sha256(down_file.read_bytes()).hexdigest() == big_sha
            assert len(peer_ports) == 1, f"Expected keep-alive reuse (1 TCP conn), got {len(peer_ports)} ports: {peer_ports}"
    finally:
        srv.shutdown()


def test_signal_wait_out_file_and_peercred():
    """pshd_signal (SIGINT to job PGID), pshd_wait (targeted wait preserving FIFO queue),
    pshd_submit -o <file> (1.5 MiB O(1) RAM), and AF_UNIX SO_PEERCRED (-U)."""
    with tempfile.TemporaryDirectory(prefix="pshd-v3-") as td:
        out_file = Path(td) / "big.out"
        sock_path = Path(td) / "cred.sock"
        r = run_psh(f'''
            pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
            # 1. pshd_signal INT to a job that traps SIGINT
            pshd_submit -t 5000 -- /bin/sh -c 'trap "echo GOT_SIGINT; exit 7" INT; echo READY; sleep 5' || exit 2
            j_sig=$REPLY
            zmodload zsh/zselect; zselect -t 10 || true
            pshd_signal "$j_sig" INT || exit 3
            pshd_wait "$j_sig" -t 5000 || exit 4
            print -r -- "SIG: exit=$PSHD_EXIT out=[$PSHD_OUTPUT]"

            # 2. pshd_submit -o <file> streams 1.5 MiB directly to disk
            pshd_submit -o "{out_file}" -t 5000 -- python3 -c 'import sys; sys.stdout.buffer.write(b"X" * 1572864)' || exit 5
            j_of=$REPLY
            pshd_wait "$j_of" -t 5000 || exit 6
            print -r -- "OUTFILE: exit=$PSHD_EXIT bytes=$PSHD_BYTES outlen=${{#PSHD_OUTPUT}}"

            # 3. pshd_wait targets slow job while preserving fast job's done event in FIFO queue!
            pshd_submit -t 5000 -- /bin/echo fast-first || exit 7
            j_fast=$REPLY
            pshd_submit -t 5000 -- /bin/sh -c 'sleep 0.08; echo slow-target' || exit 8
            j_slow=$REPLY
            pshd_wait "$j_slow" -t 5000 || exit 9
            print -r -- "WAIT_TARGET: id=$PSHD_ID out=[${{PSHD_OUTPUT%$'\\n'}}]"
            pshd_poll -t 5000 || exit 10
            print -r -- "PRESERVED_FAST: id=$PSHD_ID fast=$j_fast out=[${{PSHD_OUTPUT%$'\\n'}}]"

            # 4. AF_UNIX -U same-UID + SO_PEERCRED PID/UID reporting
            pshd_listen -U -r -m 0600 "{sock_path}" || exit 11
            lid=$REPLY
            pshd_connect "{sock_path}" || exit 12
            cid=$REPLY
            pshd_poll -t 3000 || exit 13
            print -r -- "CRED: ev=$PSHD_EVENT pid=$PSHD_PEER_PID uid=$PSHD_PEER_UID"
            pshd_sock_close "$cid"
            pshd_sock_close "$lid"
            pshd_close
        ''')
        assert r.returncode == 0, f"rc={r.returncode} err={r.stderr} out={r.stdout}"
        assert "SIG: exit=7 out=[READY\nGOT_SIGINT\n]" in r.stdout, r.stdout
        assert "OUTFILE: exit=0 bytes=1572864 outlen=0" in r.stdout, r.stdout
        assert out_file.stat().st_size == 1572864
        assert "WAIT_TARGET:" in r.stdout and "out=[slow-target]" in r.stdout, r.stdout
        assert "PRESERVED_FAST:" in r.stdout and "out=[fast-first]" in r.stdout, r.stdout
        m = re.search(r"CRED: ev=sock_accept pid=(\d+) uid=(-?\d+)", r.stdout)
        assert m and int(m.group(1)) > 0 and int(m.group(2)) == os.geteuid(), r.stdout


def _ws_read_exact(sock, n):
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            return None
        buf.extend(chunk)
    return bytes(buf)


def _ws_read_frame(sock):
    hdr = _ws_read_exact(sock, 2)
    if not hdr:
        return None
    fin = (hdr[0] >> 7) & 1
    opcode = hdr[0] & 0x0F
    masked = (hdr[1] >> 7) & 1
    length = hdr[1] & 0x7F
    if length == 126:
        ext = _ws_read_exact(sock, 2)
        if not ext:
            return None
        length = int.from_bytes(ext, "big")
    elif length == 127:
        ext = _ws_read_exact(sock, 8)
        if not ext:
            return None
        length = int.from_bytes(ext, "big")
    mask = _ws_read_exact(sock, 4) if masked else b""
    payload = _ws_read_exact(sock, length) if length > 0 else b""
    if payload is None:
        return None
    if masked:
        payload = bytes(b ^ mask[i & 3] for i, b in enumerate(payload))
    return fin, opcode, payload


def _ws_send_frame(sock, opcode, payload=b"", fin=1):
    b0 = ((1 if fin else 0) << 7) | (opcode & 0x0F)
    n = len(payload)
    if n < 126:
        hdr = bytes([b0, n])
    elif n < 65536:
        hdr = bytes([b0, 126]) + n.to_bytes(2, "big")
    else:
        hdr = bytes([b0, 127]) + n.to_bytes(8, "big")
    sock.sendall(hdr + payload)


def _start_ws_server(tls_ctx=None):
    import base64
    import hashlib
    import socket as pysock

    stats = {"auths": [], "pongs": []}
    lsock = pysock.socket(pysock.AF_INET, pysock.SOCK_STREAM)
    lsock.setsockopt(pysock.SOL_SOCKET, pysock.SO_REUSEADDR, 1)
    lsock.bind(("127.0.0.1", 0))
    lsock.listen(32)
    port = lsock.getsockname()[1]
    stop = threading.Event()

    def handle_conn(raw_conn):
        conn = raw_conn
        try:
            conn.setsockopt(pysock.IPPROTO_TCP, pysock.TCP_NODELAY, 1)
            if tls_ctx is not None:
                conn = tls_ctx.wrap_socket(raw_conn, server_side=True)
            req = b""
            while b"\r\n\r\n" not in req:
                c = conn.recv(4096)
                if not c:
                    return
                req += c
            lines = req.decode("latin1").split("\r\n")
            path = lines[0].split(" ")[1] if len(lines[0].split(" ")) > 1 else "/"
            hdrs = {}
            for ln in lines[1:]:
                if ":" in ln:
                    k, v = ln.split(":", 1)
                    hdrs[k.strip().lower()] = v.strip()
            if "authorization" in hdrs:
                stats["auths"].append(hdrs["authorization"])
            key = hdrs["sec-websocket-key"]
            acc = base64.b64encode(
                hashlib.sha1((key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest()
            ).decode()
            resp = (
                "HTTP/1.1 101 Switching Protocols\r\n"
                "Upgrade: websocket\r\n"
                "Connection: Upgrade\r\n"
                f"Sec-WebSocket-Accept: {acc}\r\n\r\n"
            )
            conn.sendall(resp.encode())

            if path == "/frag-ping-close":
                # 1. Send PING and verify pshd auto-replies PONG
                _ws_send_frame(conn, 0x9, b"hb-ping")
                # 2. Send 3-fragment text message
                _ws_send_frame(conn, 0x1, b"part1-", fin=0)
                _ws_send_frame(conn, 0x0, b"part2-", fin=0)
                _ws_send_frame(conn, 0x0, b"part3", fin=1)
                # Read PONG + echo loop until client sends "bye"
                while True:
                    fr = _ws_read_frame(conn)
                    if fr is None:
                        break
                    _, op, pl = fr
                    if op == 0xA:
                        stats["pongs"].append(pl)
                    elif op == 0x8:
                        _ws_send_frame(conn, 0x8, (1000).to_bytes(2, "big"))
                        break
                    elif op in (0x1, 0x2):
                        if pl == b"bye":
                            _ws_send_frame(conn, 0x8, (1000).to_bytes(2, "big"))
                            break
                        _ws_send_frame(conn, op, pl)
            else:
                # Pure echo server
                while True:
                    fr = _ws_read_frame(conn)
                    if fr is None:
                        break
                    _, op, pl = fr
                    if op == 0x8:
                        _ws_send_frame(conn, 0x8, (1000).to_bytes(2, "big"))
                        break
                    elif op == 0x9:
                        _ws_send_frame(conn, 0xA, pl)
                    elif op in (0x1, 0x2):
                        _ws_send_frame(conn, op, pl)
        except OSError:
            pass
        finally:
            try:
                conn.close()
            except OSError:
                pass

    def accept_loop():
        lsock.settimeout(0.2)
        while not stop.is_set():
            try:
                c, _ = lsock.accept()
            except OSError:
                continue
            threading.Thread(target=handle_conn, args=(c,), daemon=True).start()

    t = threading.Thread(target=accept_loop, daemon=True)
    t.start()

    def shutdown():
        stop.set()
        try:
            lsock.close()
        except OSError:
            pass
        t.join(timeout=2.0)

    return port, stats, shutdown


def test_websocket_text_binary_fragment_ping_tls_and_close():
    """Lazy-dlopen libcurl WebSockets: ws:// & wss:// (--cacert), Authorization header,
    text + binary NUL-safe frames, fragment reassembly, auto-PONG, and RFC 6455 close code."""
    with tempfile.TemporaryDirectory(prefix="pshd-ws-") as td:
        cert = Path(td) / "cert.pem"
        key = Path(td) / "key.pem"
        subprocess.run(
            ["openssl", "req", "-x509", "-nodes", "-newkey", "rsa:2048",
             "-keyout", str(key), "-out", str(cert), "-days", "1",
             "-subj", "/CN=127.0.0.1", "-addext", "subjectAltName=IP:127.0.0.1"],
            check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.load_cert_chain(str(cert), str(key))

        ws_port, ws_stats, ws_stop = _start_ws_server(None)
        wss_port, wss_stats, wss_stop = _start_ws_server(ctx)
        try:
            r = run_psh(f'''
                pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
                pshd_stats; print -r -- "BEFORE: $REPLY"

                # 1. ws:// with Authorization, fragmented message, auto-PONG, text & binary NUL echo, close code 1000
                pshd_ws_open -H "Authorization: Bearer ws-secret-xyz" -t 5000 "ws://127.0.0.1:{ws_port}/frag-ping-close" || exit 2
                w1=$REPLY
                pshd_poll -t 5000 || exit 3
                print -r -- "OPEN1: ev=$PSHD_EVENT id=$PSHD_WS_ID"

                # Receive 3-part fragmented message reassembled into one ws_msg
                pshd_poll -t 5000 || exit 4
                print -r -- "FRAG: ev=$PSHD_EVENT type=$PSHD_WS_TYPE out=[$PSHD_OUTPUT]"

                # Text echo
                pshd_ws_send "$w1" "hello-ws" || exit 5
                pshd_poll -t 5000 || exit 6
                print -r -- "TEXT: ev=$PSHD_EVENT type=$PSHD_WS_TYPE out=[$PSHD_OUTPUT]"

                # Binary with embedded NUL bytes
                pshd_ws_send "$w1" -b $'bin\\0mid\\0end' || exit 7
                pshd_poll -t 5000 || exit 8
                local bin_hex
                bin_hex=$(printf '%s' "$PSHD_OUTPUT" | od -An -tx1 | tr -d ' \\n')
                print -r -- "BIN: ev=$PSHD_EVENT type=$PSHD_WS_TYPE bytes=$PSHD_BYTES hex=$bin_hex"

                # Trigger server close(1000)
                pshd_ws_send "$w1" "bye" || exit 9
                pshd_wait "$w1" -t 5000 || exit 10
                print -r -- "CLOSE1: ev=$PSHD_EVENT code=$PSHD_WS_CODE err=[$PSHD_ERROR]"

                # 2. wss:// with --cacert
                pshd_ws_open --cacert "{cert}" -t 5000 "wss://127.0.0.1:{wss_port}/echo" || exit 11
                w2=$REPLY
                pshd_poll -t 5000 || exit 12
                pshd_ws_send "$w2" "tls-ws-ok" || exit 13
                pshd_poll -t 5000 || exit 14
                print -r -- "WSS: ev=$PSHD_EVENT type=$PSHD_WS_TYPE out=[$PSHD_OUTPUT]"
                pshd_ws_close "$w2" 1000

                pshd_stats; print -r -- "AFTER: $REPLY"
                pshd_close
            ''')
            assert r.returncode == 0, f"rc={r.returncode} err={r.stderr} out={r.stdout}"
            mb = re.search(r"BEFORE: .*caps=(\d+)", r.stdout)
            ma = re.search(r"AFTER: .*caps=(\d+)", r.stdout)
            assert mb and ma, r.stdout
            assert (int(mb.group(1)) & 32) == 0, "PSHD_CAP_WS should be 0 before lazy dlopen"
            assert (int(ma.group(1)) & 32) == 32, "PSHD_CAP_WS should be set after WebSocket"
            assert "OPEN1: ev=ws_open" in r.stdout, r.stdout
            assert "FRAG: ev=ws_msg type=text out=[part1-part2-part3]" in r.stdout, r.stdout
            assert "TEXT: ev=ws_msg type=text out=[hello-ws]" in r.stdout, r.stdout
            assert "BIN: ev=ws_msg type=binary bytes=11 hex=62696e006d696400656e64" in r.stdout, r.stdout
            assert "CLOSE1: ev=ws_closed code=1000 err=[]" in r.stdout, r.stdout
            assert "WSS: ev=ws_msg type=text out=[tls-ws-ok]" in r.stdout, r.stdout
            assert "Bearer ws-secret-xyz" in ws_stats["auths"], ws_stats
            assert b"hb-ping" in ws_stats["pongs"], f"Auto-PONG not received by server: {ws_stats}"
        finally:
            ws_stop()
            wss_stop()


def test_high_scale_dynamic_tables_beyond_legacy_limits():
    """Verify dynamic tables scale past old 64-entry limits under Linux epoll:
    80 simultaneous AF_UNIX pairs (161 active sockets), 100 timers, and 80 concurrent jobs."""
    with tempfile.TemporaryDirectory(prefix="pshd-scale-") as td:
        sp = Path(td) / "scale.sock"
        r = run_psh(f'''
            pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
            pshd_stats; print -r -- "S0: $REPLY"

            # 1. 100 simultaneous timers (> old 64 limit)
            local i
            for (( i=1; i<=100; i++ )); do
                pshd_timer 10 "t$i" || exit 2
            done
            local tfires=0
            while (( tfires < 100 )); do
                pshd_poll -t 5000 || exit 3
                [[ $PSHD_EVENT == timer ]] && (( tfires++ ))
            done

            # 2. 80 simultaneous AF_UNIX connections = 161 active sockets (> old 64 limit)
            pshd_listen -l -r -m 0600 "{sp}" || exit 4
            lid=$REPLY
            local -a cids=() sids=()
            for (( i=1; i<=80; i++ )); do
                pshd_connect -l "{sp}" || exit 5
                cids+=("$REPLY")
            done
            while (( ${{#sids}} < 80 )); do
                pshd_poll -t 5000 || exit 6
                [[ $PSHD_EVENT == sock_accept ]] && sids+=("$PSHD_CONN_ID")
            done
            pshd_stats; print -r -- "S_PEAK_SOCKS: $REPLY"
            for id in "${{cids[@]}}" "${{sids[@]}}"; do
                pshd_sock_close "$id"
            done
            pshd_sock_close "$lid"

            # 3. 80 concurrent jobs (> old 64 limit)
            for (( i=1; i<=80; i++ )); do
                pshd_submit -t 10000 -- /bin/sh -c 'sleep 0.05; echo ok' || exit 7
            done
            local jdone=0
            while (( jdone < 80 )); do
                pshd_poll -t 10000 || exit 8
                [[ $PSHD_EVENT == done ]] && (( jdone++ ))
            done

            pshd_stats; print -r -- "S1: $REPLY"
            print -r -- "SCALE_OK timers=$tfires socks=${{#sids}} jobs=$jdone"
            pshd_close
        ''')
        assert r.returncode == 0, f"rc={r.returncode} err={r.stderr} out={r.stdout}"
        assert "SCALE_OK timers=100 socks=80 jobs=80" in r.stdout, r.stdout
        m0 = re.search(r"S0: .*open_fds=(\d+) caps=(\d+)", r.stdout)
        mp = re.search(r"S_PEAK_SOCKS: .*socks=(\d+)", r.stdout)
        m1 = re.search(r"S1: .*active=(\d+).*socks=(\d+).*timers=(\d+).*open_fds=(\d+)", r.stdout)
        assert m0 and mp and m1, r.stdout
        if sys.platform == "linux":
            assert (int(m0.group(2)) & 16) == 16, f"PSHD_CAP_EPOLL not set on Linux: {r.stdout}"
        assert int(mp.group(1)) == 161, f"Expected 161 peak sockets, got {mp.group(1)}"
        assert int(m1.group(1)) == 0 and int(m1.group(2)) == 0 and int(m1.group(3)) == 0, r.stdout
        assert int(m0.group(1)) == int(m1.group(4)), f"FD leak after high-scale burst: {m0.group(1)} -> {m1.group(4)}"


def test_all_subsystems_concurrent_stress_soak():
    """Concurrent all-subsystem soak inside ONE single pshd:
    jobs + bidir streams + AF_UNIX sockets + HTTP/SSE + WebSockets + timers + inotify watches."""
    class H(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"
        disable_nagle_algorithm = True
        def log_message(self, *a): pass
        def do_GET(self):
            if self.path == "/sse":
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.send_header("Connection", "close")
                self.end_headers()
                for k in range(4):
                    self.wfile.write(f"data: sse-{k}\n".encode())
                    self.wfile.flush()
            else:
                self.send_response(200)
                self.send_header("Content-Length", "2")
                self.send_header("Connection", "keep-alive")
                self.end_headers()
                self.wfile.write(b"ok")

    class S(socketserver.ThreadingMixIn, http.server.HTTPServer):
        daemon_threads = True

    hsrv = S(("127.0.0.1", 0), H)
    hport = hsrv.server_address[1]
    threading.Thread(target=hsrv.serve_forever, daemon=True).start()
    wport, _, wstop = _start_ws_server(None)

    try:
        with tempfile.TemporaryDirectory(prefix="pshd-soak-") as td:
            sp = Path(td) / "soak.sock"
            wdir = Path(td) / "wdir"
            wdir.mkdir()
            r = run_psh(f'''
                pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1

                # 1. Watch directory (Linux)
                local want_watch=0 wid=0
                if [[ $(uname -s) == Linux ]]; then
                    pshd_watch -d 15 "{wdir}" || exit 2
                    wid=$REPLY
                    want_watch=1
                fi

                # 2. AF_UNIX listener + 6 client connections
                pshd_listen -l -r -m 0600 "{sp}" || exit 3
                lid=$REPLY
                local -a sock_cids=()
                local i
                for (( i=1; i<=6; i++ )); do
                    pshd_connect -l "{sp}" || exit 4
                    sock_cids+=("$REPLY")
                    pshd_sock_send "$REPLY" -e $'hello\\n' || exit 5
                done

                # 3. 2 bidirectional streams (100 lines each = 200 lines)
                local -a str_ids=()
                for (( i=1; i<=2; i++ )); do
                    pshd_stream -l -m 32768 -t 15000 -- python3 -u -c '
for k in range(100): print(f"s-{{k}}")
' || exit 6
                    str_ids+=("$REPLY")
                done

                # 4. 20 concurrent subprocess jobs
                for (( i=1; i<=20; i++ )); do
                    pshd_submit -t 10000 -- /bin/echo "job-$i" || exit 7
                done

                # 5. 10 HTTP requests (8 GET + 2 SSE)
                for (( i=1; i<=8; i++ )); do
                    pshd_http -t 10000 "http://127.0.0.1:{hport}/ok" || exit 8
                done
                for (( i=1; i<=2; i++ )); do
                    pshd_http -l -t 10000 "http://127.0.0.1:{hport}/sse" || exit 9
                done

                # 6. 2 WebSocket echo connections (5 msgs each = 10 msgs)
                local -a ws_ids=()
                for (( i=1; i<=2; i++ )); do
                    pshd_ws_open -t 10000 "ws://127.0.0.1:{wport}/echo" || exit 10
                    ws_ids+=("$REPLY")
                done

                # 7. 6 timers
                for (( i=1; i<=6; i++ )); do
                    pshd_timer $(( 10 * i )) "tm-$i" || exit 11
                done

                # Trigger watch event
                print -r -- "soak" > "{wdir}/ev.txt"

                local jobs_done=0 str_lines=0 sock_closed=0 http_done=0 sse_lines=0
                local ws_msgs=0 ws_open=0 timers_done=0 watch_got=0
                typeset -A ws_sent=()
                while (( jobs_done < 22 || str_lines < 200 || sock_closed < 12 || http_done < 10 || sse_lines < 8 || ws_msgs < 10 || timers_done < 6 || watch_got < want_watch )); do
                    pshd_poll -t 10000 || exit 12
                    case "$PSHD_EVENT" in
                        done) (( jobs_done++ )) ;;
                        stream_data)
                            (( str_lines++ ))
                            (( str_lines % 32 == 0 )) && pshd_credit "$PSHD_JOB_ID" 32768 ;;
                        sock_eof)
                            pshd_sock_send "$PSHD_CONN_ID" -e $'ack\\n' ;;
                        sock_closed) (( sock_closed++ )) ;;
                        http_data)
                            (( sse_lines++ ))
                            pshd_credit "$PSHD_HTTP_ID" 16384 ;;
                        http_done) (( http_done++ )) ;;
                        ws_open)
                            (( ws_open++ ))
                            for k in 1 2 3 4 5; do
                                pshd_ws_send "$PSHD_WS_ID" "m-$k" || exit 13
                            done ;;
                        ws_msg) (( ws_msgs++ )) ;;
                        timer) (( timers_done++ )) ;;
                        watch) (( watch_got++ )) ;;
                    esac
                done

                for id in "${{ws_ids[@]}}"; do pshd_ws_close "$id" 1000; done
                pshd_sock_close "$lid"
                (( wid > 0 )) && pshd_unwatch "$wid"
                pshd_stats; print -r -- "SOAK_STATS: $REPLY"
                print -r -- "SOAK_OK jobs=$jobs_done slines=$str_lines sclosed=$sock_closed http=$http_done sse=$sse_lines ws=$ws_msgs timers=$timers_done watch=$watch_got"
                pshd_close
            ''')
            assert r.returncode == 0, f"rc={r.returncode} err={r.stderr} out={r.stdout}"
            assert "SOAK_OK jobs=22 slines=200 sclosed=12 http=10 sse=8 ws=10 timers=6" in r.stdout, r.stdout
            ms = re.search(
                r"SOAK_STATS: .*active=(\d+).*socks=(\d+).*http=(\d+).*ws=(\d+).*timers=(\d+).*watches=(\d+)",
                r.stdout,
            )
            assert ms and all(int(ms.group(g)) == 0 for g in range(1, 7)), r.stdout
    finally:
        hsrv.shutdown()
        wstop()


def test_http_oversized_lines_delayed_credits_and_no_lf():
    """Regression for silent HTTP line-mode drop on oversized lines with delayed/partial credit."""
    with tempfile.TemporaryDirectory(prefix="pshd-http-line-") as td:
        sock_path = os.path.join(td, "http.sock")
        # 1. Exact boundary sizes (1048556, 1048557, 1200000) in both -s and -l with 100ms delayed credit
        # 2. Final oversized line WITHOUT trailing LF
        # 3. Connection staying open across credit return (two-stage delivery with keep-open pause)
        cases = [
            ("boundary_1048556", b'{"n":1}\n{"text":"' + b'x' * 1048556 + b'"}\n{"done":true}\n', ("-s", "-l"), False),
            ("boundary_1048557", b'{"n":1}\n{"text":"' + b'x' * 1048557 + b'"}\n{"done":true}\n', ("-s", "-l"), False),
            ("oversized_1200000", b'{"n":1}\n{"text":"' + b'x' * 1200000 + b'"}\n{"done":true}\n', ("-s", "-l"), False),
            ("no_trailing_lf", b'{"n":1}\n{"tail":"' + b'y' * 150000 + b'"}', ("-l",), False),
            ("open_conn_streaming", b'{"n":1}\n{"part1":"' + b'a' * 100000 + b'"}\n{"part2":"' + b'b' * 100000 + b'"}\n{"done":true}\n', ("-l",), True),
        ]

        total_reqs = sum(len(modes) for _, _, modes, _ in cases)
        queue_bodies = []
        for name, body, modes, keep_open in cases:
            for mode in modes:
                queue_bodies.append((name, mode, body, keep_open))

        srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        srv.bind(sock_path)
        srv.listen(8)
        srv.settimeout(15.0)
        srv_err = []

        def server_loop():
            try:
                for _idx, (_name, _mode, body, keep_open) in enumerate(queue_bodies):
                    conn, _ = srv.accept()
                    conn.settimeout(15.0)
                    req = b""
                    while b"\r\n\r\n" not in req:
                        chunk = conn.recv(4096)
                        if not chunk:
                            break
                        req += chunk
                    hdr = (
                        f"HTTP/1.1 200 OK\r\n"
                        f"Connection: close\r\n"
                        f"Content-Type: application/x-ndjson\r\n"
                        f"Content-Length: {len(body)}\r\n\r\n"
                    ).encode("ascii")
                    conn.sendall(hdr)
                    if keep_open:
                        mid = len(body) // 2
                        conn.sendall(body[:mid])
                        time.sleep(0.15)
                        conn.sendall(body[mid:])
                    else:
                        conn.sendall(body)
                    conn.close()
            except Exception as exc:
                srv_err.append(exc)
            finally:
                srv.close()

        th = threading.Thread(target=server_loop, daemon=True)
        th.start()

        # Build zsh driver that runs every (mode, expected_len, sha256) check in one pshd session
        case_lines = []
        for idx, (name, mode, body, _keep_open) in enumerate(queue_bodies):
            expect_path = os.path.join(td, f"expect_{idx}.bin")
            with open(expect_path, "wb") as f:
                f.write(body)
            case_lines.append(f'run_case "{name}" "{mode}" "{expect_path}" {len(body)}')

        script = f'''
            setopt nomultibyte
            zmodload zsh/zselect zsh/datetime || exit 98
            export no_proxy='*' NO_PROXY='*'
            pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
            run_case() {{
                local name=$1 mode=$2 expect_path=$3 expect_len=$4
                pshd_http "$mode" -m 65536 -t 10000 --unix-socket "{sock_path}" http://localhost/ || return 10
                local id=$REPLY
                local data=''
                typeset -F resume=$(( EPOCHREALTIME + 0.1 ))
                while (( EPOCHREALTIME < resume )); do zselect -t 1; done
                while pshd_poll -t 10000; do
                    [[ $PSHD_ID == $id ]] || return 11
                    case $PSHD_EVENT in
                        http_head) ;;
                        http_data)
                            data+="$PSHD_OUTPUT"
                            pshd_credit "$id" "${{#PSHD_OUTPUT}}" || return 12 ;;
                        http_done) break ;;
                        *) return 13 ;;
                    esac
                done
                [[ $PSHD_EVENT == http_done ]] || return 14
                local got_path="{td}/got_${{name}}_${{mode}}.bin"
                print -rn -- "$data" > "$got_path"
                if [[ $PSHD_HTTP_STATUS != 200 || -n $PSHD_ERROR ]] ||
                   (( PSHD_BYTES != expect_len || ${{#data}} != expect_len || PSHD_TRUNCATED || PSHD_CANCELLED || PSHD_TIMED_OUT )); then
                    print -r -- "FAIL $name $mode status=$PSHD_HTTP_STATUS bytes=$PSHD_BYTES got=${{#data}} expect=$expect_len trunc=$PSHD_TRUNCATED err=$PSHD_ERROR"
                    return 15
                fi
                cmp -s "$expect_path" "$got_path" || {{ print -r -- "CONTENT_MISMATCH $name $mode"; return 16; }}
                print -r -- "OK $name $mode bytes=$PSHD_BYTES"
            }}
            {chr(10).join(case_lines)}
            pshd_close
        '''
        r = run_psh(script, timeout=60)
        th.join(timeout=15)
        assert not srv_err, f"server error: {srv_err}"
        assert r.returncode == 0, f"rc={r.returncode}\nout={r.stdout}\nerr={r.stderr}"
        assert len([l for l in r.stdout.splitlines() if l.startswith("OK ")]) == total_reqs, r.stdout


def test_pshd_exec_oneshot_and_interleaved_queue():
    """pshd_exec submits+waits in one call, ignores stale PSHD_SIGNAL, propagates exit/signal/timeout, and preserves queued events."""
    r = run_psh('''
        pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
        # Queue a background timer first to verify pshd_exec preserves unrelated events
        pshd_timer 60 bg-ping || exit 2
        # Pre-set stale PSHD_SIGNAL must NOT override normal exit status
        PSHD_SIGNAL=15
        pshd_exec -t 5000 -- /bin/echo one-shot-ok
        rc_ok=$?
        print -r -- "OK:rc=${rc_ok}:[$REPLY]:ev=${PSHD_EVENT}:ex=${PSHD_EXIT}"
        # One-shot non-zero exit code propagation with stale PSHD_SIGNAL still set
        pshd_exec -t 5000 -- /bin/sh -c 'echo fail-body; exit 42'
        rc=$?
        print -r -- "FAIL:rc=${rc}:[$REPLY]:ex=${PSHD_EXIT}"
        # Actual signal termination (SIGTERM -> 128 + 15 = 143)
        unset PSHD_SIGNAL
        pshd_exec -t 5000 -- /bin/sh -c 'kill -TERM $$'
        rc_sig=$?
        print -r -- "SIG:rc=${rc_sig}:ex=${PSHD_EXIT}"
        # Timeout (-t 80 on sleep 5) must return non-zero and set PSHD_TIMED_OUT=1
        pshd_exec -t 80 -- /bin/sleep 5
        rc_to=$?
        print -r -- "TO:rc=${rc_to}:to=${PSHD_TIMED_OUT}:ex=${PSHD_EXIT}"
        # Verify the timer event is still delivered cleanly
        pshd_poll -t 3000 || exit 4
        print -r -- "TIMER:ev=${PSHD_EVENT}:tag=${PSHD_TAG}"
        pshd_close
    ''')
    assert r.returncode == 0, f"rc={r.returncode} err={r.stderr} out={r.stdout}"
    assert "OK:rc=0:[one-shot-ok\n]:ev=done:ex=0" in r.stdout, r.stdout
    assert "FAIL:rc=42:[fail-body\n]:ex=42" in r.stdout, r.stdout
    assert "SIG:rc=143:ex=143" in r.stdout, r.stdout
    assert "TO:rc=0:" not in r.stdout and ":to=1:" in r.stdout, r.stdout
    assert "TIMER:ev=timer:tag=bg-ping" in r.stdout, r.stdout


def test_error_dirty_burst_lines_and_zle_detach_safety():
    """Verify PSHD_ERROR resets cleanly after sync errors, O(N) burst line
    streaming works at scale, and _pshd_zle_dispatch handles nval/closed FD
    without respawning pshd or spinning."""
    fn_dir = str((Path(__file__).resolve().parent.parent / "functions").resolve())
    r = run_psh(f'''
        pshd_open "$PSHD_BIN" "$PSHD_BUILD_ID" || exit 1
        # 1. Trigger sync errors on watch & listen, then verify next poll clears PSHD_ERROR
        pshd_watch /nonexistent/psh/path/xyzzy >/dev/null 2>&1
        [[ -n "$PSHD_ERROR" ]] || exit 2
        pshd_timer 1 ok-tag || exit 3
        pshd_poll -t 3000 || exit 4
        [[ "$PSHD_EVENT" == timer && -z "$PSHD_ERROR" ]] || exit 5

        pshd_listen /nonexistent/dir/sock.sock >/dev/null 2>&1
        [[ -n "$PSHD_ERROR" ]] || exit 6
        pshd_exec -t 3000 -- /bin/echo hi || exit 7
        [[ -z "$PSHD_ERROR" && "$REPLY" == $'hi\\n' ]] || exit 8

        # 2. Burst 10,000 tiny 2-byte lines exercising single-memmove line flusher
        pshd_stream -l -m 65536 -t 10000 -- python3 -c 'import sys; sys.stdout.write("x\\n"*10000); sys.stdout.flush()' || exit 9
        sid=$REPLY
        integer n=0
        while true; do
            pshd_poll -t 5000 || exit 10
            if [[ $PSHD_EVENT == stream_data ]]; then
                (( n++ ))
                (( n % 1024 == 0 )) && pshd_credit "$sid" 65536
            elif [[ $PSHD_EVENT == done && $PSHD_JOB_ID == $sid ]]; then
                break
            fi
        done
        (( n == 10000 )) || exit 11

        # 3. Verify _pshd_zle_dispatch does not respawn pshd on closed/nval FD
        fpath=("{fn_dir}" $fpath)
        autoload -Uz pshd_zle_attach pshd_zle_detach
        integer cb_calls=0
        _test_cb() {{ (( cb_calls++ )); }}
        # Stub zle builtin for non-interactive unit check
        zle() {{ return 0; }}
        pshd_zle_attach _test_cb || exit 12
        local old_fd="$PSHD_FD"
        pshd_close
        (( PSHD_FD < 0 && PSHD_PID == 0 )) || exit 13
        _pshd_zle_dispatch "$old_fd" nval
        (( PSHD_FD < 0 )) && [[ -z "${{_PSHD_ZLE_FD:-}}" && $cb_calls -eq 0 ]] || exit 14
        _pshd_zle_dispatch "$old_fd" ""
        (( PSHD_FD < 0 )) && [[ -z "${{_PSHD_ZLE_FD:-}}" && $cb_calls -eq 0 ]] || exit 15
        print "OK:n=${{n}}:cb=${{cb_calls}}"
    ''')
    assert r.returncode == 0, f"rc={r.returncode} err={r.stderr} out={r.stdout}"
    assert "OK:n=10000:cb=0" in r.stdout, r.stdout


def test_rusage_batch_poll_and_vfork_edge_cases():
    """Verify wait4 rusage telemetry, pshd_poll -b batch drain, and vfork/clone
    spawn edge cases (missing cmd, bad cwd, EACCES, custom PATH, ENOEXEC /bin/sh)."""
    with tempfile.TemporaryDirectory(prefix="pshd-r153-") as td:
        custom_bin = os.path.join(td, "bin")
        os.makedirs(custom_bin, exist_ok=True)
        # Executable script with shebang
        ok_cmd = os.path.join(custom_bin, "mytool")
        with open(ok_cmd, "w") as f:
            f.write("#!/bin/sh\necho custom-path-ok:$1\n")
        os.chmod(ok_cmd, 0o755)
        # Executable script WITHOUT shebang (exercises ENOEXEC -> /bin/sh fallback)
        noshebang = os.path.join(custom_bin, "noshebang")
        with open(noshebang, "w") as f:
            f.write("echo noshebang-ok:$1\n")
        os.chmod(noshebang, 0o755)
        # Non-executable file (exercises EACCES -> exit 126 + spawn_err=1)
        noexec = os.path.join(custom_bin, "noexec")
        with open(noexec, "w") as f:
            f.write("nope\n")
        os.chmod(noexec, 0o644)

        r = run_psh(f'''
            pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
            # 1. rusage telemetry on completed job
            pshd_exec -t 5000 -- /bin/echo rusage-ok || exit 2
            (( PSHD_MAXRSS_KB > 0 && PSHD_UTIME_US >= 0 && PSHD_STIME_US >= 0 && PSHD_DURATION_MS >= 0 )) || exit 3

            # 2. vfork edge cases: custom PATH, ENOEXEC /bin/sh fallback, ENOENT=127, EACCES=126, bad cwd=125
            pshd_exec -e "PATH={custom_bin}:/usr/bin:/bin" -- mytool hi || exit 4
            [[ "$REPLY" == $'custom-path-ok:hi\\n' ]] || exit 5

            pshd_exec -- "{noshebang}" arg1 || exit 6
            [[ "$REPLY" == $'noshebang-ok:arg1\\n' ]] || exit 7

            pshd_exec -- definitely_nonexistent_cmd_xyzzy
            (( $? == 127 && PSHD_EXIT == 127 && PSHD_SPAWN_ERR == 1 )) || exit 8

            pshd_exec -e "PATH={custom_bin}" -- noexec
            (( $? == 126 && PSHD_EXIT == 126 && PSHD_SPAWN_ERR == 1 )) || exit 9

            pshd_exec -c "/nonexistent/dir/xyzzy" -- /bin/true
            (( $? == 125 && PSHD_EXIT == 125 && PSHD_SPAWN_ERR == 1 )) || exit 10

            # 3. pshd_poll -b <array> -n 128 batch drain over 1000 burst lines + trailing done
            pshd_stream -l -m 65536 -t 10000 -- python3 -c 'import sys; sys.stdout.write("".join(f"L{{i}}\\n" for i in range(1000))); sys.stdout.flush()' || exit 11
            sid=$REPLY
            integer total=0 calls=0 saw_multi=0
            typeset -a batch=()
            while true; do
                pshd_poll -b batch -n 128 -t 5000 || exit 12
                if [[ $PSHD_EVENT == stream_data ]]; then
                    (( calls++ ))
                    (( PSHD_BATCH_COUNT == $#batch )) || exit 13
                    (( PSHD_BATCH_COUNT > 1 )) && saw_multi=1
                    for line in "${{batch[@]}}"; do
                        [[ "$line" == "L${{total}}"$'\n' ]] || {{ print -r -- "MISMATCH got=[$line] exp=L$total"; exit 14; }}
                        (( total++ ))
                    done
                    pshd_credit "$sid" "$PSHD_BYTES"
                elif [[ $PSHD_EVENT == done && $PSHD_JOB_ID == $sid ]]; then
                    (( PSHD_BATCH_COUNT == 0 && $#batch == 0 )) || exit 15
                    break
                fi
            done
            (( total == 1000 && calls < 500 && saw_multi == 1 )) || {{ print -r -- "BAD_BATCH total=$total calls=$calls multi=$saw_multi"; exit 16; }}
            print -r -- "R153_OK total=$total calls=$calls maxrss=$PSHD_MAXRSS_KB caps=$PSHD_CAPS"
            pshd_close
        ''')
        assert r.returncode == 0, f"rc={r.returncode} err={r.stderr} out={r.stdout}"
        assert "R153_OK total=1000" in r.stdout, r.stdout


def test_v5_demux_cancel_drain_clean_env_stdin_nul_content_length():
    """Protocol v5 core: -I demux, cancel auto-drain, -E clean env >64 & non-ident keys,
    --stdin/--stdin-file, -0 NUL records, and --content-length LSP/MCP framing."""
    with tempfile.TemporaryDirectory() as td:
        infile = os.path.join(td, "in.txt")
        with open(infile, "wb") as f:
            f.write(b"line1\nline2\n" * 1000)
        sock_path = os.path.join(td, "cl.sock")
        env = os.environ.copy()
        env["SECRET_SHOULD_NOT_LEAK"] = "topsecret"

        r = run_psh(f'''
            pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1

            # 1. Clean env (-E), non-identifier keys, and >64 env vars (80 vars)
            typeset -a eargs=(-E -e "FOO-BAR=baz=qux" -e "a.b=42" -e "PATH=/usr/bin:/bin")
            for i in {{1..80}}; do eargs+=(-e "V${{i}}=${{i}}"); done
            pshd_exec "${{eargs[@]}}" -- python3 -c 'import os; assert "SECRET_SHOULD_NOT_LEAK" not in os.environ; assert os.environ["FOO-BAR"] == "baz=qux"; assert os.environ["a.b"] == "42"; assert os.environ["V80"] == "80"; ks = set(os.environ.keys()) - {{"LC_CTYPE"}}; assert len(ks) == 83, len(ks); print("CLEAN_ENV_OK")' || exit 2
            [[ "$REPLY" == $'CLEAN_ENV_OK\\n' ]] || exit 3

            # 2. One-shot --stdin (binary-safe with NUL + newlines) and --stdin-file
            pshd_exec --stdin $'alpha\\0beta\\ngamma' -- python3 -c 'import sys; d = sys.stdin.buffer.read(); assert d == b"alpha\\x00beta\\ngamma", repr(d); print("STDIN_OK")' || exit 4
            [[ "$REPLY" == $'STDIN_OK\\n' ]] || exit 5

            pshd_exec --stdin-file "{infile}" -- python3 -c 'import sys; d = sys.stdin.buffer.read(); assert len(d) == 12000; print("SFILE_OK")' || exit 6
            [[ "$REPLY" == $'SFILE_OK\\n' ]] || exit 7

            # 3. Client-side demux: pshd_poll -I <id> preserves other IDs in FIFO order
            pshd_submit -- /bin/echo jobA || exit 8
            ja=$REPLY
            pshd_submit -- /bin/echo jobB || exit 9
            jb=$REPLY
            # Specifically wait/poll only for jb first
            pshd_poll -I "$jb" -t 5000 || exit 10
            [[ $PSHD_EVENT == done && $PSHD_ID == $jb && $PSHD_OUTPUT == $'jobB\\n' ]] || exit 11
            # ja must still be queued and immediately retrievable!
            pshd_poll -I "$ja" -t 5000 || exit 12
            [[ $PSHD_EVENT == done && $PSHD_ID == $ja && $PSHD_OUTPUT == $'jobA\\n' ]] || exit 13

            # 4. Cancel auto-drain: purge buffered & in-flight stream_data on pshd_cancel
            pshd_stream -l -t 10000 -- python3 -c 'import sys, time
for i in range(500):
    sys.stdout.write(f"burst-{{i}}\\n")
sys.stdout.flush()
time.sleep(5)
' || exit 14
            sc=$REPLY
            # Read just 1 line so hundreds more are buffered in socket/evq
            pshd_poll -I "$sc" -t 5000 || exit 15
            [[ $PSHD_EVENT == stream_data ]] || exit 16
            pshd_cancel "$sc" || exit 17
            # Next event for sc MUST be terminal done with PSHD_CANCELLED=1 (zero stale stream_data!)
            pshd_poll -I "$sc" -t 5000 || exit 18
            [[ $PSHD_EVENT == done && $PSHD_ID == $sc && $PSHD_CANCELLED == 1 ]] || {{ print -r -- "BAD_CANCEL ev=$PSHD_EVENT id=$PSHD_ID c=$PSHD_CANCELLED"; exit 19; }}

            # 5. NUL-delimited framing (-0) on pshd_stream + batch -b
            pshd_stream -0 -t 5000 -- python3 -c 'import sys; sys.stdout.buffer.write(b"a b\\0line1\\nline2\\0\\0last\\0"); sys.stdout.buffer.flush()' || exit 20
            sn=$REPLY
            typeset -a got_nul=() batch=()
            while true; do
                pshd_poll -I "$sn" -b batch -t 5000 || exit 21
                if [[ $PSHD_EVENT == stream_data ]]; then
                    got_nul+=("${{batch[@]}}")
                    pshd_credit "$sn" "$(( PSHD_BYTES + PSHD_BATCH_COUNT ))"
                elif [[ $PSHD_EVENT == done ]]; then
                    break
                fi
            done
            (( $#got_nul == 4 )) || {{ print -r -- "BAD_NUL_CNT=$#got_nul"; exit 22; }}
            [[ "${{got_nul[1]}}" == "a b" && "${{got_nul[2]}}" == $'line1\\nline2' && "${{got_nul[3]}}" == "" && "${{got_nul[4]}}" == "last" ]] || exit 23

            # 6. Content-Length framing (--content-length + pshd_send -L) on pshd_stream (UTF-8 multi-byte + split writes)
            pshd_stream --content-length -t 5000 -- python3 -c 'import sys
def read_msg():
    hdr = b""
    while b"\\r\\n\\r\\n" not in hdr:
        ch = sys.stdin.buffer.read(1)
        if not ch: return None
        hdr += ch
    cl = int([l for l in hdr.decode().splitlines() if l.lower().startswith("content-length:")][0].split(":")[1].strip())
    return sys.stdin.buffer.read(cl)
m = read_msg()
assert m == "hello \u00e5\u00e4\u00f6!".encode("utf-8"), repr(m)
resp1 = b"{{\\"ok\\":1,\\"txt\\":\\"caf\\xc3\\xa9\\"}}"
hdr1 = f"Content-Type: application/json\\r\\nContent-Length: {{len(resp1)}}\\r\\n\\r\\n".encode()
# Write in tiny fragmented chunks to stress reassembly
for part in (hdr1[:12], hdr1[12:], resp1[:5], resp1[5:]):
    sys.stdout.buffer.write(part); sys.stdout.buffer.flush()
resp2 = b"{{\\"ok\\":2}}"
sys.stdout.buffer.write(f"content-length: {{len(resp2)}}\\n\\n".encode() + resp2)
sys.stdout.buffer.flush()
' || exit 24
            slsp=$REPLY
            pshd_send "$slsp" -L -e $'hello \u00e5\u00e4\u00f6!' || exit 25
            typeset -a lsp_msgs=()
            while true; do
                pshd_poll -I "$slsp" -t 5000 || exit 26
                if [[ $PSHD_EVENT == stream_data ]]; then
                    lsp_msgs+=("$PSHD_OUTPUT")
                    pshd_credit "$slsp" "${{#PSHD_OUTPUT}}"
                elif [[ $PSHD_EVENT == done ]]; then
                    break
                fi
            done
            (( $#lsp_msgs == 2 )) || {{ print -r -- "BAD_LSP_CNT=$#lsp_msgs"; exit 27; }}
            [[ "${{lsp_msgs[1]}}" == $'{{"ok":1,"txt":"caf\u00e9"}}' && "${{lsp_msgs[2]}}" == '{{"ok":2}}' ]] || exit 28

            # 7. Content-Length framing on AF_UNIX sockets (pshd_listen --content-length + pshd_sock_send -L)
            pshd_listen --content-length -r "{sock_path}" || exit 29
            lid=$REPLY
            pshd_connect --content-length "{sock_path}" || exit 30
            cid=$REPLY
            pshd_poll -I "$lid" -t 5000 || exit 31
            [[ $PSHD_EVENT == sock_accept && $PSHD_LISTENER_ID == $lid ]] || exit 32
            scid=$PSHD_CONN_ID
            pshd_sock_send "$cid" -L '{{"rpc":"ping"}}' || exit 33
            pshd_poll -I "$scid" -t 5000 || exit 34
            [[ $PSHD_EVENT == sock_data && $PSHD_OUTPUT == '{{"rpc":"ping"}}' ]] || exit 35
            pshd_sock_close "$cid"
            pshd_sock_close "$scid"
            pshd_sock_close "$lid"

            print -r -- "R158_V5_CORE_OK"
            pshd_close
        ''', env=env)
        assert r.returncode == 0, f"rc={r.returncode} err={r.stderr} out={r.stdout}"
        assert "R158_V5_CORE_OK" in r.stdout, r.stdout


def test_v5_http_sse_proxy_memfd_and_tcp_http_server():
    """Protocol v5 Round 159: native --sse coalescing, --proxy/--noproxy/--compressed,
    zero-copy >1 MiB bidirectional memfd (jobs & HTTP), TCP sockets, and HTTP/1.1 server mode."""
    import gzip
    import http.server
    import threading

    class TestHandler(http.server.BaseHTTPRequestHandler):
        def log_message(self, format, *args):
            pass

        def do_GET(self):
            if self.path.startswith("http://example.invalid/via-proxy"):
                body = b"PROXY_OK:" + self.path.encode()
                self.send_response(200)
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return
            if self.path == "/sse":
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.end_headers()
                # Event 1: BOM + comment + retry + id + event + multi-line data
                self.wfile.write(
                    b"\xef\xbb\xbf: keepalive comment\r\n"
                    b"retry: 2500\r\n"
                    b"id: evt-1\r\n"
                    b"event: delta\r\n"
                    b"data: hello\r\n"
                    b"data: world\r\n"
                    b"\r\n"
                )
                self.wfile.flush()
                # Event 2: default event ("message"), persistent id ("evt-1")
                self.wfile.write(b"data: second\n\n")
                self.wfile.flush()
                return
            if self.path == "/gzip":
                raw = b"compressed-payload-" * 200
                gz = gzip.compress(raw)
                self.send_response(200)
                self.send_header("Content-Encoding", "gzip")
                self.send_header("Content-Length", str(len(gz)))
                self.end_headers()
                self.wfile.write(gz)
                return
            if self.path == "/direct":
                body = b"DIRECT_OK"
                self.send_response(200)
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return
            self.send_response(404)
            self.end_headers()

        def do_POST(self):
            cl = int(self.headers.get("Content-Length", "0"))
            data = self.rfile.read(cl) if cl > 0 else b""
            if self.path == "/echo-big":
                self.send_response(200)
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)
                return
            self.send_response(404)
            self.end_headers()

    srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), TestHandler)
    port = srv.server_address[1]
    t = threading.Thread(target=srv.serve_forever, daemon=True)
    t.start()
    try:
        r = run_psh(f'''
            pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
            (( (PSHD_CAPS & 128) != 0 )) || exit 2

            # 1. Native --sse coalescing (BOM, comment, retry, id persistence, multi-line data)
            pshd_http --sse -t 5000 "http://127.0.0.1:{port}/sse" || exit 3
            hsse=$REPLY
            typeset -a sse_evs=() sse_ids=() sse_data=() sse_retries=()
            while true; do
                pshd_poll -I "$hsse" -t 5000 || exit 4
                if [[ $PSHD_EVENT == http_sse ]]; then
                    sse_evs+=("$PSHD_SSE_EVENT")
                    sse_ids+=("$PSHD_SSE_ID")
                    sse_data+=("$PSHD_OUTPUT")
                    sse_retries+=("$PSHD_SSE_RETRY")
                    pshd_credit "$hsse" "$(( PSHD_BYTES + 16 ))"
                elif [[ $PSHD_EVENT == http_done ]]; then
                    (( PSHD_HTTP_STATUS == 200 )) || exit 5
                    break
                fi
            done
            (( $#sse_evs == 2 )) || {{ print -r -- "BAD_SSE_CNT=$#sse_evs"; exit 6; }}
            [[ "${{sse_evs[1]}}" == "delta" && "${{sse_ids[1]}}" == "evt-1" && "${{sse_retries[1]}}" == "2500" && "${{sse_data[1]}}" == $'hello\\nworld' ]] || exit 7
            [[ "${{sse_evs[2]}}" == "message" && "${{sse_ids[2]}}" == "evt-1" && "${{sse_data[2]}}" == "second" ]] || exit 8

            # 2. --compressed + --proxy + --noproxy
            pshd_http --compressed -t 5000 "http://127.0.0.1:{port}/gzip" || exit 9
            pshd_wait "$REPLY" -t 5000 || exit 10
            (( PSHD_HTTP_STATUS == 200 && $#PSHD_OUTPUT == 3800 )) || exit 11

            pshd_http --proxy "http://127.0.0.1:{port}" -t 5000 "http://example.invalid/via-proxy" || exit 12
            pshd_wait "$REPLY" -t 5000 || exit 13
            [[ "$PSHD_OUTPUT" == "PROXY_OK:http://example.invalid/via-proxy" ]] || {{ print -r -- "BAD_PROXY=$PSHD_OUTPUT err=$PSHD_ERROR"; exit 14; }}

            pshd_http --proxy "http://127.0.0.1:1" --noproxy "127.0.0.1" -t 5000 "http://127.0.0.1:{port}/direct" || exit 15
            pshd_wait "$REPLY" -t 5000 || exit 16
            [[ "$PSHD_OUTPUT" == "DIRECT_OK" ]] || exit 17

            # 3. Zero-copy bidirectional >1 MiB memfd on job (--stdin 1.5 MiB -> cat -> -m 4 MiB stdout)
            typeset bigchunk="${{(l:1024::A:)}}"
            typeset big=""
            for i in {{1..1536}}; do big+="$bigchunk"; done
            big+="TAILMARK"
            integer expect_len=$#big
            (( expect_len == 1572872 )) || exit 18
            pshd_exec -m 4194304 -t 10000 --stdin "$big" -- /bin/cat || exit 19
            (( $#REPLY == expect_len )) || {{ print -r -- "BAD_JOB_MEMFD got=$#REPLY exp=$expect_len"; exit 20; }}
            [[ "${{REPLY[-8,-1]}}" == "TAILMARK" ]] || exit 21

            # 4. Zero-copy bidirectional >1 MiB memfd on HTTP POST & response (-d 1.5 MiB -> -m 4 MiB)
            pshd_http -X POST -d "$big" -m 4194304 -t 10000 "http://127.0.0.1:{port}/echo-big" || exit 22
            pshd_wait "$REPLY" -t 10000 || exit 23
            (( PSHD_HTTP_STATUS == 200 && $#PSHD_OUTPUT == expect_len )) || {{ print -r -- "BAD_HTTP_MEMFD st=$PSHD_HTTP_STATUS len=$#PSHD_OUTPUT err=$PSHD_ERROR"; exit 24; }}
            [[ "${{PSHD_OUTPUT[-8,-1]}}" == "TAILMARK" ]] || exit 25

            # 5. TCP socket listener & client (ephemeral port + PSHD_LISTEN_PORT + PSHD_PEER_ADDR)
            pshd_listen -l "tcp://127.0.0.1:0" || exit 26
            tlid=$REPLY
            tport=$PSHD_LISTEN_PORT
            (( tport > 0 )) || exit 27
            pshd_connect -l "tcp://127.0.0.1:${{tport}}" || exit 28
            tcid=$REPLY
            pshd_poll -I "$tlid" -t 5000 || exit 29
            [[ $PSHD_EVENT == sock_accept && "$PSHD_PEER_ADDR" == 127.0.0.1:* ]] || exit 30
            tscid=$PSHD_CONN_ID
            pshd_sock_send "$tcid" $'ping-tcp\\n' || exit 31
            pshd_poll -I "$tscid" -t 5000 || exit 32
            [[ $PSHD_EVENT == sock_data && "$PSHD_OUTPUT" == $'ping-tcp\\n' ]] || exit 33
            pshd_sock_close "$tcid"; pshd_sock_close "$tscid"; pshd_sock_close "$tlid"

            # 6. Lightweight HTTP/1.1 Server mode (pshd_listen --http + pshd_http_reply, zero forks!)
            pshd_listen --http "tcp://127.0.0.1:0" || exit 34
            hlid=$REPLY
            hport=$PSHD_LISTEN_PORT
            (( hport > 0 )) || exit 35
            pshd_http -X POST -H "X-Token: abc" -d '{{"msg":"hi"}}' -t 5000 "http://127.0.0.1:${{hport}}/api/echo" || exit 36
            hcli=$REPLY
            # Wait for the incoming HTTP request on our in-shell server listener
            pshd_poll -I "$hlid" -t 5000 || exit 37
            [[ $PSHD_EVENT == http_req && "$PSHD_HTTP_METHOD" == "POST" && "$PSHD_HTTP_PATH" == "/api/echo" && "$PSHD_OUTPUT" == '{{"msg":"hi"}}' ]] || {{ print -r -- "BAD_HTTP_REQ ev=$PSHD_EVENT m=$PSHD_HTTP_METHOD p=$PSHD_HTTP_PATH b=$PSHD_OUTPUT"; exit 38; }}
            pshd_http_reply "$PSHD_CONN_ID" -s 201 -H "Content-Type: application/json" -H "X-Served: pshd" -c '{{"echo":"hi"}}' || exit 39
            # Wait for our HTTP client to receive our server's reply
            pshd_wait "$hcli" -t 5000 || exit 40
            (( PSHD_HTTP_STATUS == 201 )) || exit 41
            [[ "$PSHD_OUTPUT" == '{{"echo":"hi"}}' && "$PSHD_HTTP_HEADERS" == *"X-Served: pshd"* ]] || exit 42
            pshd_sock_close "$hlid"

            print -r -- "R159_ALL_OK"
            pshd_close
        ''')
        assert r.returncode == 0, f"rc={r.returncode} err={r.stderr} out={r.stdout}"
        assert "R159_ALL_OK" in r.stdout, r.stdout
    finally:
        srv.shutdown()
        srv.server_close()


def test_kv_pubsub_and_lease_locks():
    """Round 162: Cross-client reactive KV (get/set/del/cas/keys/ttl + kv:* sub),
    Pub/Sub exact + prefix wildcard across leased clients, and lease-scoped locks
    with automatic crash-proof handoff on SIGKILL."""
    r = run_psh('''
        zmodload zsh/zselect || exit 98
        pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1

        # 1. KV set/get/del/cas/keys/ttl + reactive kv:* subscription
        pshd_sub "kv:app:*" || exit 2
        kv_sub=$REPLY
        pshd_kv set "app:mode" "dev" || exit 3
        (( PSHD_KV_VER >= 1 )) || exit 4
        pshd_poll -I "$kv_sub" -t 3000 || exit 5
        [[ "$PSHD_EVENT" == "pub" && "$PSHD_TOPIC" == "kv:app:mode" && "$PSHD_OUTPUT" == "dev" ]] || exit 6

        pshd_kv get "app:mode" || exit 7
        [[ "$REPLY" == "dev" ]] || exit 8

        # CAS mismatch returns 1 and sets REPLY to current value
        if pshd_kv cas "app:mode" "wrong" "prod"; then exit 9; fi
        [[ "$REPLY" == "dev" ]] || exit 10

        # CAS match succeeds and fires kv:app:mode pub event
        pshd_kv cas "app:mode" "dev" "prod" || exit 11
        pshd_poll -I "$kv_sub" -t 3000 || exit 12
        [[ "$PSHD_EVENT" == "pub" && "$PSHD_OUTPUT" == "prod" ]] || exit 13

        pshd_kv set "app:host" "localhost" || exit 14
        pshd_poll -I "$kv_sub" -t 3000 || exit 15
        pshd_kv set "other:key" "x" || exit 16
        pshd_kv keys "app:" || exit 17
        (( ${#reply} == 2 && PSHD_KV_COUNT == 2 )) || { print -r -- "BAD_KEYS=${reply[*]} cnt=$PSHD_KV_COUNT"; exit 18; }

        # TTL expiry
        pshd_kv set -t 80 "temp:k" "ephemeral" || exit 19
        pshd_kv get "temp:k" || exit 20
        [[ "$REPLY" == "ephemeral" ]] || exit 21
        zselect -t 15
        if pshd_kv get "temp:k"; then exit 22; fi

        pshd_kv del "app:host" || exit 23
        pshd_poll -I "$kv_sub" -t 3000 || exit 24
        [[ "$PSHD_TOPIC" == "kv:app:host" && -z "$PSHD_OUTPUT" ]] || exit 25
        pshd_unsub "$kv_sub" || exit 26

        # 2. Cross-client Pub/Sub across leased child client
        pshd_sub "build.*" || exit 27
        bsub=$REPLY
        pshd_sub "exact.topic" || exit 28
        esub=$REPLY
        pshd_lease || exit 29
        lfd=$PSHD_LEASE_FD
        (
            pshd_attach "$lfd" || exit 50
            pshd_pub "build.done" "artifact-42" || exit 51
            [[ "$REPLY" == "1" ]] || exit 52
            pshd_pub "exact.topic" "bulls-eye" || exit 53
            pshd_kv set "shared:from_child" "hello-parent" || exit 54
            pshd_close
        ) &
        cpid=$!
        exec {lfd}>&-
        pshd_poll -I "$bsub" -t 3000 || exit 30
        [[ "$PSHD_EVENT" == "pub" && "$PSHD_TOPIC" == "build.done" && "$PSHD_OUTPUT" == "artifact-42" ]] || exit 31
        pshd_poll -I "$esub" -t 3000 || exit 32
        [[ "$PSHD_EVENT" == "pub" && "$PSHD_TOPIC" == "exact.topic" && "$PSHD_OUTPUT" == "bulls-eye" ]] || exit 33
        wait "$cpid" || exit 34
        pshd_kv get "shared:from_child" || exit 35
        [[ "$REPLY" == "hello-parent" ]] || exit 36
        pshd_unsub "$bsub"
        pshd_unsub "$esub"

        # 3. Lease-scoped locks: try, timeout, release, and SIGKILL automatic handoff!
        pshd_lock try "mutex-a" || exit 37
        if pshd_lock try "mutex-a"; then exit 38; fi
        pshd_lock release "mutex-a" || exit 39
        if pshd_lock release "mutex-a"; then exit 40; fi

        # Spawn leased child that holds "deploy-lock" forever, then SIGKILL it while parent awaits!
        pshd_sub "lock.ready" || exit 41
        rsub=$REPLY
        pshd_lease || exit 42
        lfd2=$PSHD_LEASE_FD
        (
            pshd_attach "$lfd2" || exit 60
            pshd_lock acquire "deploy-lock" || exit 61
            pshd_pub "lock.ready" "held" || exit 62
            zselect -t 3000
        ) &
        holder_pid=$!
        exec {lfd2}>&-
        pshd_poll -I "$rsub" -t 3000 || exit 43
        [[ "$PSHD_OUTPUT" == "held" ]] || exit 44
        pshd_unsub "$rsub"

        # Verify try fails and timed acquire times out while holder is alive
        if pshd_lock try "deploy-lock"; then exit 45; fi
        if pshd_lock acquire -t 100 "deploy-lock"; then exit 46; fi
        (( PSHD_TIMED_OUT == 1 )) || exit 47

        # Kill the holder after 120ms from a killer subshell while parent blocks on acquire!
        ( zselect -t 12; kill -9 "$holder_pid" 2>/dev/null ) &
        kpid=$!
        pshd_lock acquire -t 3000 "deploy-lock" || exit 48
        (( PSHD_LOCK_ID > 0 && PSHD_TIMED_OUT == 0 )) || exit 49
        wait "$kpid" 2>/dev/null
        wait "$holder_pid" 2>/dev/null
        pshd_lock release "deploy-lock" || exit 50

        print -r -- "R162_BUS_OK"
        pshd_close
    ''')
    assert r.returncode == 0, f"rc={r.returncode} err={r.stderr} out={r.stdout}"
    assert "R162_BUS_OK" in r.stdout, r.stdout


def test_job_dags_pools_and_linux_sandbox():
    """Round 163: Concurrency pools (-q pool:N), DAG dependencies (--after / --after-ok
    with cascade cancel), Landlock RO/RW/EXEC sandbox, seccomp --no-net, and extra rlimits."""
    import shlex
    with tempfile.TemporaryDirectory(prefix="pshd-r163-") as td:
        ro_dir = os.path.join(td, "ro")
        rw_dir = os.path.join(td, "rw")
        sec_dir = os.path.join(td, "secret")
        pool_log = os.path.join(td, "pool.log")
        dag_log = os.path.join(td, "dag.log")
        os.makedirs(ro_dir)
        os.makedirs(rw_dir)
        os.makedirs(sec_dir)
        with open(os.path.join(ro_dir, "ok.txt"), "w") as f:
            f.write("RO_DATA")
        with open(os.path.join(sec_dir, "secret.txt"), "w") as f:
            f.write("TOP_SECRET")

        ll_py = (
            f"import os, errno\n"
            f"assert open({os.path.join(ro_dir, 'ok.txt')!r}).read() == 'RO_DATA'\n"
            f"open({os.path.join(rw_dir, 'out.txt')!r}, 'w').write('WRITTEN')\n"
            f"try:\n"
            f"    open({os.path.join(ro_dir, 'nope.txt')!r}, 'w').write('x')\n"
            f"    raise SystemExit(11)\n"
            f"except PermissionError:\n"
            f"    pass\n"
            f"try:\n"
            f"    open({os.path.join(sec_dir, 'secret.txt')!r}).read()\n"
            f"    raise SystemExit(12)\n"
            f"except PermissionError:\n"
            f"    pass\n"
            f"print('LL_OK')\n"
        )
        nonet_py = (
            "import socket, errno\n"
            "for fam in (socket.AF_INET, socket.AF_INET6):\n"
            "    try:\n"
            "        s = socket.socket(fam, socket.SOCK_STREAM)\n"
            "        s.close()\n"
            "        raise SystemExit(21)\n"
            "    except PermissionError:\n"
            "        pass\n"
            "u = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)\n"
            "u.close()\n"
            "print('NONET_OK')\n"
        )
        rlim_py = (
            "import resource\n"
            "nf = resource.getrlimit(resource.RLIMIT_NOFILE)\n"
            "ma = resource.getrlimit(resource.RLIMIT_AS)\n"
            "assert nf == (24, 24), nf\n"
            "assert ma == (256*1024*1024, 256*1024*1024), ma\n"
            "print('RLIM_OK')\n"
        )
        pool_py = (
            f"import fcntl, os, time\n"
            f"log = {pool_log!r}\n"
            f"with open(log, 'a') as f:\n"
            f"    fcntl.flock(f, fcntl.LOCK_EX); f.write('+\\n'); f.flush()\n"
            f"time.sleep(0.08)\n"
            f"with open(log, 'a') as f:\n"
            f"    fcntl.flock(f, fcntl.LOCK_EX); f.write('-\\n'); f.flush()\n"
        )

        r = run_psh(f'''
            pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1

            # 1. Concurrency pool cap (-q build:2 across 5 jobs)
            typeset -a pids=()
            for i in {{1..5}}; do
                if (( i == 1 )); then
                    pshd_submit -q "build:2" -t 5000 -- python3 -c {shlex.quote(pool_py)} || exit 2
                else
                    pshd_submit -q "build" -t 5000 -- python3 -c {shlex.quote(pool_py)} || exit 2
                fi
                pids+=("$REPLY")
            done
            for j in "${{pids[@]}}"; do
                pshd_wait "$j" -t 5000 || exit 3
                (( PSHD_EXIT == 0 )) || {{ print -r -- "POOL_ERR exit=$PSHD_EXIT out=$PSHD_OUTPUT"; exit 4; }}
            done

            # 1b. Serial pool cap (-q serial:1 must not self-block!)
            pshd_submit -q "serial:1" -t 5000 -- /bin/echo s1 || exit 41
            js1=$REPLY
            pshd_submit -q "serial" --after-ok "$js1" -t 5000 -- /bin/echo s2 || exit 42
            pshd_wait "$REPLY" -t 5000 || exit 43
            [[ "$PSHD_OUTPUT" == $'s2\\n' ]] || exit 44
            pshd_wait "$js1" -t 5000 || exit 45

            # 2. Diamond DAG (--after-ok) + failure cascade + unconditional --after
            pshd_submit -t 5000 -- /bin/sh -c 'sleep 0.05; echo A >> "{dag_log}"; echo A' || exit 5
            ja=$REPLY
            pshd_submit -t 5000 -- /bin/sh -c 'sleep 0.03; echo B >> "{dag_log}"; echo B' || exit 6
            jb=$REPLY
            pshd_submit --after-ok "${{ja}},${{jb}}" -t 5000 -- /bin/sh -c 'echo C >> "{dag_log}"; echo C' || exit 7
            jc=$REPLY
            pshd_wait "$jc" -t 5000 || exit 8
            (( PSHD_EXIT == 0 && PSHD_DEP_FAILED == 0 )) || exit 9
            pshd_wait "$ja" -t 5000 || exit 10
            pshd_wait "$jb" -t 5000 || exit 11

            # Failure cascade: F1 (exit 7) -> F2 (--after-ok F1) -> F3 (--after-ok F2), plus U1 (--after F1)
            pshd_submit -t 5000 -- /bin/sh -c 'sleep 0.04; exit 7' || exit 12
            jf1=$REPLY
            pshd_submit --after-ok "$jf1" -t 5000 -- /bin/sh -c 'echo SHOULD_NOT_RUN >> "{dag_log}"' || exit 13
            jf2=$REPLY
            pshd_submit --after-ok "$jf2" -t 5000 -- /bin/sh -c 'echo SHOULD_NOT_RUN2 >> "{dag_log}"' || exit 14
            jf3=$REPLY
            pshd_submit --after "$jf1" -t 5000 -- /bin/sh -c 'echo AFTER_ANY >> "{dag_log}"; echo U1' || exit 15
            ju1=$REPLY

            pshd_wait "$jf3" -t 5000 || exit 16
            (( PSHD_CANCELLED == 1 && PSHD_DEP_FAILED == 1 )) || {{ print -r -- "BAD_F3 c=$PSHD_CANCELLED df=$PSHD_DEP_FAILED"; exit 17; }}
            pshd_wait "$jf2" -t 5000 || exit 18
            (( PSHD_CANCELLED == 1 && PSHD_DEP_FAILED == 1 )) || exit 19
            pshd_wait "$ju1" -t 5000 || exit 20
            (( PSHD_EXIT == 0 && PSHD_DEP_FAILED == 0 )) || exit 21
            [[ "$PSHD_OUTPUT" == $'U1\\n' ]] || exit 22
            pshd_wait "$jf1" -t 5000 || exit 23
            (( PSHD_EXIT == 7 )) || exit 24

            # 3. Landlock sandbox (if kernel supports it)
            if (( (PSHD_CAPS & 256) != 0 )); then
                pshd_exec --landlock-exec /usr --landlock-exec /lib64 --landlock-exec /bin \
                    --landlock-ro /etc --landlock-ro "{ro_dir}" --landlock-rw "{rw_dir}" \
                    -t 5000 -- python3 -c {shlex.quote(ll_py)} || {{ print -r -- "LL_FAIL rc=$? out=$REPLY err=$PSHD_STDERR"; exit 25; }}
                [[ "$REPLY" == *"LL_OK"* ]] || exit 26
            fi

            # 4. Seccomp --no-net (if kernel supports it)
            if (( (PSHD_CAPS & 512) != 0 )); then
                pshd_exec --no-net -t 5000 -- python3 -c {shlex.quote(nonet_py)} || {{ print -r -- "NONET_FAIL rc=$? out=$REPLY"; exit 27; }}
                [[ "$REPLY" == *"NONET_OK"* ]] || exit 28
            fi

            # 5. Extra rlimits (--nofile-max & --mem-max)
            pshd_exec --nofile-max 24 --mem-max 256M -t 5000 -- python3 -c {shlex.quote(rlim_py)} || {{ print -r -- "RLIM_FAIL rc=$? out=$REPLY"; exit 29; }}
            [[ "$REPLY" == *"RLIM_OK"* ]] || exit 30

            print -r -- "R163_ALL_OK caps=$PSHD_CAPS"
            pshd_close
        ''')
        assert r.returncode == 0, f"rc={r.returncode} err={r.stderr} out={r.stdout}"
        m_caps = re.search(r"R163_ALL_OK caps=(\d+)", r.stdout)
        assert m_caps is not None, r.stdout
        caps = int(m_caps.group(1))

        # Verify pool concurrency never exceeded 2!
        cur, peak = 0, 0
        for line in Path(pool_log).read_text().splitlines():
            if line == "+":
                cur += 1
                peak = max(peak, cur)
            elif line == "-":
                cur -= 1
        assert cur == 0 and peak == 2, f"Expected pool peak concurrency == 2, got peak={peak} cur={cur}"

        # Verify DAG execution order: C ran after both A and B, SHOULD_NOT_RUN absent, AFTER_ANY ran!
        dag_lines = Path(dag_log).read_text().splitlines()
        assert "SHOULD_NOT_RUN" not in dag_lines and "SHOULD_NOT_RUN2" not in dag_lines, dag_lines
        assert dag_lines.index("C") > dag_lines.index("A") and dag_lines.index("C") > dag_lines.index("B"), dag_lines
        assert "AFTER_ANY" in dag_lines, dag_lines
        if (caps & 256) != 0:
            assert Path(rw_dir, "out.txt").read_text() == "WRITTEN"


def test_vterm_headless_pty_screen_and_auto_reply():
    """Round 164: Headless VT100/ANSI PTY screen buffer (--vterm + pshd_pty_screen),
    UTF-8 wide chars, 24-bit SGR ANSI snapshot, alt screen (?1049h/l), OSC title,
    dirty tracking, dynamic resize, and automatic DSR/DA1 query replies."""
    import shlex
    tui_py = (
        "import os, sys, tty, termios, select\n"
        "fd = sys.stdin.fileno()\n"
        "old = termios.tcgetattr(fd)\n"
        "tty.setraw(fd)\n"
        "try:\n"
        "    def read_until(end_ch):\n"
        "        out = b''\n"
        "        while True:\n"
        "            r, _, _ = select.select([fd], [], [], 3.0)\n"
        "            if not r: return b'TIMEOUT'\n"
        "            ch = os.read(fd, 1)\n"
        "            if not ch: break\n"
        "            out += ch\n"
        "            if ch == end_ch: break\n"
        "        return out\n"
        "    os.write(1, b'\\x1b]2;Demo TUI\\x07')\n"
        "    os.write(1, b'\\x1b[3;5H\\x1b[1;38;2;255;128;0mHello \\xf0\\x9f\\x8c\\x8d\\x1b[0m')\n"
        "    os.write(1, b'\\x1b[6n')\n"
        "    dsr = read_until(b'R')\n"
        "    os.write(1, b'\\x1b[c')\n"
        "    da1 = read_until(b'c')\n"
        "    os.write(1, b'\\x1b[4;1HDSR=' + dsr.replace(b'\\x1b', b'ESC') + b' DA=' + da1.replace(b'\\x1b', b'ESC'))\n"
        "    os.write(1, b'\\x1b[?1049h\\x1b[?25l\\x1b[1;1HALT SCREEN')\n"
        "    while os.read(fd, 1) != b'q': pass\n"
        "    os.write(1, b'\\x1b[?1049l\\x1b[?25h')\n"
        "    while os.read(fd, 1) != b'x': pass\n"
        "finally:\n"
        "    termios.tcsetattr(fd, termios.TCSADRAIN, old)\n"
    )
    r = run_psh(f'''
        zmodload zsh/zselect || exit 98
        pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
        pshd_submit -p 6x40 --vterm -t 8000 -- python3 -c {shlex.quote(tui_py)} || exit 2
        jid=$REPLY

        # Wait up to 2s for ALT SCREEN to render (proves DSR & DA1 auto-replies did not hang!)
        integer ready=0
        for _ in {{1..40}}; do
            pshd_pty_screen "$jid" || exit 3
            if [[ $PSHD_VTERM_ALT == 1 && "${{reply[1]}}" == "ALT SCREEN" ]]; then
                ready=1
                break
            fi
            zselect -t 5
        done
        (( ready == 1 )) || {{ print -r -- "NOT_READY alt=$PSHD_VTERM_ALT r1=[${{reply[1]}}] full=[$REPLY]"; exit 4; }}
        (( PSHD_VTERM_ROWS == 6 && PSHD_VTERM_COLS == 40 && PSHD_VTERM_CURSOR_VISIBLE == 0 )) || exit 5
        [[ "$PSHD_VTERM_TITLE" == "Demo TUI" ]] || exit 6

        # Dirty tracking: first -d returns dirty rows and clears, second -d is empty
        pshd_pty_screen -d "$jid" || exit 7
        [[ -n "$PSHD_VTERM_DIRTY" ]] || exit 8
        pshd_pty_screen -d "$jid" || exit 9
        [[ -z "$PSHD_VTERM_DIRTY" ]] || exit 10

        # Dynamic resize marks all rows dirty and updates dimensions
        pshd_resize "$jid" 8 50 || exit 11
        pshd_pty_screen "$jid" || exit 12
        (( PSHD_VTERM_ROWS == 8 && PSHD_VTERM_COLS == 50 )) || exit 13

        # Leave alt screen and verify primary screen (UTF-8 wide char, 24-bit SGR, DSR/DA1)
        pshd_send "$jid" "q" || exit 14
        integer back=0
        for _ in {{1..40}}; do
            pshd_pty_screen "$jid" || exit 15
            if [[ $PSHD_VTERM_ALT == 0 && $PSHD_VTERM_CURSOR_VISIBLE == 1 ]]; then
                back=1
                break
            fi
            zselect -t 5
        done
        (( back == 1 )) || exit 16
        [[ "${{reply[3]}}" == "    Hello 🌍" ]] || {{ print -r -- "BAD_R3=[${{reply[3]}}]"; exit 17; }}
        [[ "${{reply[4]}}" == *"DSR=ESC[3;13R"* && "${{reply[4]}}" == *"DA=ESC[?1;2c"* ]] || {{ print -r -- "BAD_R4=[${{reply[4]}}]"; exit 18; }}

        # Verify ANSI color snapshot (-a) preserves 24-bit RGB & bold SGR
        pshd_pty_screen -a "$jid" || exit 19
        [[ "${{reply[3]}}" == *$'\\x1b[0;1;38;2;255;128;0mHello 🌍\\x1b[0m'* ]] || {{ print -r -- "BAD_ANSI=[${{reply[3]}}]"; exit 20; }}

        pshd_send "$jid" "x" || exit 21
        pshd_wait "$jid" -t 5000 || exit 22
        (( PSHD_EXIT == 0 )) || exit 23
        print -r -- "R164_VTERM_OK"
        pshd_close
    ''')
    assert r.returncode == 0, f"rc={r.returncode} err={r.stderr} out={r.stdout}"
    assert "R164_VTERM_OK" in r.stdout, r.stdout


def test_recursive_watch_and_native_search():
    """Round 165: Recursive inotify watcher (-R, --ignore, dynamic new subdir auto-watch)
    and native directory walker + fast literal / lazy-dlopen PCRE2 regex search (pshd_search)."""
    with tempfile.TemporaryDirectory(prefix="pshd-r165-") as td:
        os.makedirs(os.path.join(td, "a", "b"))
        os.makedirs(os.path.join(td, "ignored_dir"))
        os.makedirs(os.path.join(td, "build"))
        os.makedirs(os.path.join(td, ".git"))
        with open(os.path.join(td, ".gitignore"), "w") as f:
            f.write("*.log\n!keep.log\nbuild/\n")
        with open(os.path.join(td, "a", "b", "code.c"), "w") as f:
            f.write("int main() {\n    return NEEDLE_foo42_bar;\n}\n")
        with open(os.path.join(td, "a", "notes.txt"), "w") as f:
            f.write("hello needle_FOO99_BAR world\n")
        with open(os.path.join(td, "skip.log"), "w") as f:
            f.write("NEEDLE in ignored log\n")
        with open(os.path.join(td, "keep.log"), "w") as f:
            f.write("NEEDLE in negated keep.log\n")
        with open(os.path.join(td, "build", "gen.c"), "w") as f:
            f.write("NEEDLE in build dir\n")
        with open(os.path.join(td, ".git", "HEAD"), "w") as f:
            f.write("NEEDLE in .git\n")
        with open(os.path.join(td, "bin.dat"), "wb") as f:
            f.write(b"NEEDLE\x00binary_payload\n")

        r = run_psh(f'''
            zmodload zsh/zselect || exit 98
            pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1

            # 1. Recursive watch (-R --ignore ignored_dir)
            pshd_watch -R --ignore "ignored_dir" "{td}" || exit 2
            wid=$REPLY

            # Write into ignored_dir (must be ignored) and existing nested subdir a/b
            print "skip" > "{td}/ignored_dir/x.txt"
            print "v2" >> "{td}/a/b/code.c"
            integer saw_nested=0
            for _ in {{1..20}}; do
                pshd_poll -I "$wid" -t 500 || break
                [[ "$PSHD_WATCH_NAME" == *ignored_dir* ]] && exit 3
                if [[ "$PSHD_WATCH_NAME" == "a/b/code.c" ]]; then
                    saw_nested=1
                    break
                fi
            done
            (( saw_nested == 1 )) || exit 4

            # Dynamically create a brand-new subdir and write inside it!
            mkdir -p "{td}/fresh/deep"
            zselect -t 5
            print "hello" > "{td}/fresh/deep/newfile.txt"
            integer saw_fresh=0
            for _ in {{1..20}}; do
                pshd_poll -I "$wid" -t 500 || break
                if [[ "$PSHD_WATCH_NAME" == "fresh/deep/newfile.txt" ]]; then
                    saw_fresh=1
                    break
                fi
            done
            (( saw_fresh == 1 )) || exit 5
            pshd_unwatch "$wid" || exit 6

            # 2. Verify libpcre2 is NOT mapped before -r is used (lazy dlopen!)
            if grep -q "pcre2" "/proc/$PSHD_PID/maps" 2>/dev/null; then
                print -r -- "PCRE2_EAGERLY_LOADED"
                exit 7
            fi

            # 3. Native file-list mode (respects .gitignore + !keep.log + skips .git)
            pshd_search --ignore "ignored_dir,fresh" "{td}" || exit 8
            local joined="${{(j:|:)reply}}"
            [[ "$joined" == *"a/b/code.c"* && "$joined" == *"keep.log"* ]] || {{ print -r -- "BAD_LIST=$joined"; exit 9; }}
            [[ "$joined" != *"skip.log"* && "$joined" != *"build/gen.c"* && "$joined" != *".git"* ]] || {{ print -r -- "GITIGNORE_LEAK=$joined"; exit 10; }}

            # 4. Literal content search (skips binary bin.dat & ignored files)
            pshd_search --ignore "ignored_dir,fresh" "{td}" "NEEDLE" || exit 11
            (( PSHD_SEARCH_MATCHES == 2 )) || {{ print -r -- "BAD_LIT=$PSHD_SEARCH_MATCHES: ${{reply[*]}}"; exit 12; }}

            # 5. Case-insensitive + glob (-i -g "*.c")
            pshd_search -i -g "*.c" --ignore "ignored_dir,fresh" "{td}" "needle" || exit 13
            (( PSHD_SEARCH_MATCHES == 1 )) || exit 14
            [[ "${{reply[1]}}" == "a/b/code.c:2:"* ]] || {{ print -r -- "BAD_GLOB=${{reply[1]}}"; exit 15; }}

            # 6. Files-only (-l -i)
            pshd_search -l -i --ignore "ignored_dir,fresh" "{td}" "needle" || exit 16
            (( PSHD_SEARCH_MATCHES == 3 )) || {{ print -r -- "BAD_L=$PSHD_SEARCH_MATCHES: ${{reply[*]}}"; exit 17; }}

            # 7. PCRE2 regex (-r -i) — lazy-dlopens libpcre2-8.so.0 on demand
            pshd_search -r -i --ignore "ignored_dir,fresh" "{td}" "foo[0-9]+_bar" || exit 18
            (( PSHD_SEARCH_MATCHES == 2 )) || {{ print -r -- "BAD_RE=$PSHD_SEARCH_MATCHES: ${{reply[*]}}"; exit 19; }}

            # 8. Zero matches returns exit 1 cleanly with empty PSHD_ERROR
            if pshd_search "{td}" "ZZZ_NO_MATCH_999"; then exit 20; fi
            (( PSHD_SEARCH_MATCHES == 0 )) && [[ -z "$PSHD_ERROR" ]] || exit 21

            print -r -- "R165_ALL_OK"
            pshd_close
        ''')
        assert r.returncode == 0, f"rc={r.returncode} err={r.stderr} out={r.stdout}"
        assert "R165_ALL_OK" in r.stdout, r.stdout


def test_stdin_fd0_preserved_across_lifecycle():
    """Loading, opening, attaching, closing, or unloading psh/pshd must never close or reuse FD 0."""
    def run_case(script: str, stdin_text: str):
        full = (
            f'emulate -R zsh\n'
            f'module_path=("{MOD_DIR}" $module_path)\n'
            f'PSHD_BIN="{PSHD_BIN}"\n'
            f'BUILD_ID="{BUILD_ID}"\n'
            f'{script}\n'
        )
        return subprocess.run(
            [PSH_BIN, "-dfc", full],
            input=stdin_text,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            timeout=20,
        )

    # 1. pshd_open + pshd_close preserves FD 0 and assigns PSHD_FD >= 3
    r = run_case('''
        zmodload psh/pshd || exit 2
        before=$(readlink /proc/$$/fd/0)
        pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 3
        after_open=$(readlink /proc/$$/fd/0 2>/dev/null)
        fd=$PSHD_FD
        IFS= read -r line1 || exit 4
        pshd_close
        after_close=$(readlink /proc/$$/fd/0 2>/dev/null)
        IFS= read -r line2 || exit 5
        print -r -- "open_ok=$fd:$line1:$line2"
        [[ -n $before && $before == $after_open && $before == $after_close && $fd -ge 3 ]]
    ''', "alpha\nbeta\n")
    assert r.returncode == 0, f"open case failed: rc={r.returncode} out={r.stdout!r} err={r.stderr!r}"
    assert ":alpha:beta" in r.stdout, r.stdout

    # 2. pshd_close without prior pshd_open preserves FD 0
    r = run_case('''
        zmodload psh/pshd || exit 2
        before=$(readlink /proc/$$/fd/0)
        pshd_close
        after=$(readlink /proc/$$/fd/0 2>/dev/null)
        IFS= read -r line || exit 3
        print -r -- "close_only=$line"
        [[ -n $before && $before == $after ]]
    ''', "still-open\n")
    assert r.returncode == 0, f"close_only failed: rc={r.returncode} out={r.stdout!r} err={r.stderr!r}"
    assert "close_only=still-open" in r.stdout, r.stdout

    # 3. zmodload -u psh/pshd without prior pshd_open preserves FD 0
    r = run_case('''
        zmodload psh/pshd || exit 2
        before=$(readlink /proc/$$/fd/0)
        zmodload -u psh/pshd || exit 3
        after=$(readlink /proc/$$/fd/0 2>/dev/null)
        IFS= read -r line || exit 4
        print -r -- "unload_only=$line"
        [[ -n $before && $before == $after ]]
    ''', "after-unload\n")
    assert r.returncode == 0, f"unload_only failed: rc={r.returncode} out={r.stdout!r} err={r.stderr!r}"
    assert "unload_only=after-unload" in r.stdout, r.stdout

    # 4. pshd_attach in a fresh process preserves FD 0
    r = run_case(f'''
        zmodload psh/pshd || exit 2
        pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 3
        pshd_lease || exit 4
        lfd=$PSHD_LEASE_FD
        (( lfd >= 3 )) || exit 5
        "{PSH_BIN}" -dfc '
            emulate -R zsh
            module_path=("{MOD_DIR}" $module_path)
            zmodload psh/pshd || exit 10
            before=$(readlink /proc/$$/fd/0)
            pshd_attach "$1" || exit 11
            after_attach=$(readlink /proc/$$/fd/0 2>/dev/null)
            IFS= read -r line || exit 12
            pshd_close
            after_close=$(readlink /proc/$$/fd/0 2>/dev/null)
            print -r -- "attach_ok=$PSHD_FD:$line"
            [[ -n $before && $before == $after_attach && $before == $after_close ]]
        ' _ "$lfd" <<< "child-stdin" || exit 6
        pshd_close
    ''', "")
    assert r.returncode == 0, f"attach case failed: rc={r.returncode} out={r.stdout!r} err={r.stderr!r}"
    assert "attach_ok=-1:child-stdin" in r.stdout, r.stdout

    # 5. Pre-closed FD 0: pshd_open and pshd_lease still allocate FDs >= 3 (attachable)
    r = run_case(f'''
        exec <&-
        zmodload psh/pshd || exit 2
        pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 3
        ofd=$PSHD_FD
        pshd_lease || exit 4
        lfd=$PSHD_LEASE_FD
        (( ofd >= 3 && lfd >= 3 )) || {{ print -r -- "LOW_FD=$ofd:$lfd"; exit 5; }}
        "{PSH_BIN}" -dfc '
            emulate -R zsh
            module_path=("{MOD_DIR}" $module_path)
            zmodload psh/pshd || exit 10
            pshd_attach "$1" || exit 11
            pshd_submit -t 5000 -- /bin/echo lease-ok || exit 12
            pshd_poll -t 5000 || exit 13
            print -r -- "leased=$PSHD_OUTPUT"
            pshd_close
        ' _ "$lfd" </dev/null || exit 6
        pshd_close
        print -r -- "closed0_ok=$ofd:$lfd"
    ''', "")
    assert r.returncode == 0, f"closed0 case failed: rc={r.returncode} out={r.stdout!r} err={r.stderr!r}"
    assert "leased=lease-ok" in r.stdout and "closed0_ok=" in r.stdout, r.stdout

    # 6. `pshd run` (PSHD_INHERITED_FD auto-attach) + immediate pshd_close preserves FD 0
    script = (
        f'emulate -R zsh; module_path=("{MOD_DIR}" $module_path); zmodload psh/pshd || exit 99; '
        f'before=$(readlink /proc/$$/fd/0); '
        f'pshd_open || exit 1; '
        f'after_open=$(readlink /proc/$$/fd/0 2>/dev/null); '
        f'pshd_close; '
        f'after_close=$(readlink /proc/$$/fd/0 2>/dev/null); '
        f'IFS= read -r line || exit 2; '
        f'print -r -- "run_fd0=$line"; '
        f'[[ -n $before && $before == $after_open && $before == $after_close ]]'
    )
    p = subprocess.run(
        [PSHD_BIN, "run", "--psh", PSH_BIN, "--", "-dfc", script],
        input="inherited-stdin\n",
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=15,
    )
    assert p.returncode == 0, f"pshd run fd0 failed: rc={p.returncode} out={p.stdout!r} err={p.stderr!r}"
    assert "run_fd0=inherited-stdin" in p.stdout, p.stdout


def main():
    tests = [
        test_handshake_and_basic,
        test_stdin_fd0_preserved_across_lifecycle,
        test_auto_bootstrap_and_pshd_run,
        test_env_scrub_and_deltas_and_rlimit,
        test_stdin_pipe,
        test_large_stdin_and_bidirectional_no_deadlock,
        test_explicit_cancel_emits_done,
        test_multi_fd_poll,
        test_scoped_child_lease_isolation,
        test_bidirectional_child_streams,
        test_unix_socket_listener_and_connect,
        test_http_lazy_dlopen_buffered_sse_https_unix_and_cancel,
        test_timers_oneshot_repeat_slot_and_cancel,
        test_watch_inotify_file_dir_debounce_and_unwatch,
        test_http_head_upload_download_connect_timeout_and_reuse,
        test_http_oversized_lines_delayed_credits_and_no_lf,
        test_signal_wait_out_file_and_peercred,
        test_websocket_text_binary_fragment_ping_tls_and_close,
        test_high_scale_dynamic_tables_beyond_legacy_limits,
        test_all_subsystems_concurrent_stress_soak,
        test_pty_interactive_and_resize,
        test_slot_supersede_and_monotonic_debounce,
        test_utf8_and_ansi_safe_truncation,
        test_credit_flow_control_and_interleaved_async,
        test_detached_job_policy,
        test_chaos_sigkill_orphan_blocked_backpressure_dual,
        test_500_job_soak_and_flight_recorder,
        test_pshd_exec_oneshot_and_interleaved_queue,
        test_error_dirty_burst_lines_and_zle_detach_safety,
        test_rusage_batch_poll_and_vfork_edge_cases,
        test_v5_demux_cancel_drain_clean_env_stdin_nul_content_length,
        test_v5_http_sse_proxy_memfd_and_tcp_http_server,
        test_kv_pubsub_and_lease_locks,
        test_job_dags_pools_and_linux_sandbox,
        test_vterm_headless_pty_screen_and_auto_reply,
        test_recursive_watch_and_native_search,
    ]
    for fn in tests:
        t0 = time.monotonic()
        fn()
        dt = (time.monotonic() - t0) * 1000.0
        print(f"PASS {fn.__name__} ({dt:.1f} ms)", flush=True)
    print(f"ALL {len(tests)} PSHD SUITES PASSED")


if __name__ == "__main__":
    main()
