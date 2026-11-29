#!/usr/bin/env bash
# =====================================================================
#  tools/async_build.sh -- run a NexOS build in the background (Linux VM)
# ---------------------------------------------------------------------
#  WHY:  `vm-run make` runs the full `all` target synchronously.  Only one
#  managed image ships now (Demo.mex), but the native kernel link plus the
#  Roslyn/dotnet startup still take minutes, and the caller has to sit in
#  front of a silent terminal until it finishes.
#
#  This script detaches the build into its own session, redirects every fd
#  away from the SSH channel (so `vm-run.bat` returns immediately), and
#  leaves a queryable status/log on disk.
#
#  USAGE (from the Windows host, Git Bash or PowerShell -- vm-run.bat is
#  C:\windows\vm-run.bat and is on PATH):
#
#     vm-run.bat "bash tools/async_build.sh start"       # returns at once
#     vm-run.bat "bash tools/async_build.sh status"      # progress + summary
#     vm-run.bat "bash tools/async_build.sh log"         # last 60 log lines
#     vm-run.bat "bash tools/async_build.sh wait 1800"   # block until done
#     vm-run.bat "bash tools/async_build.sh stop"        # cancel
#
#     # tune parallelism / target (env vars belong to the REMOTE shell):
#     vm-run.bat "NEX_JOBS=8 bash tools/async_build.sh start"
#     vm-run.bat "bash tools/async_build.sh start NEX_DEMO_ONLY=0 build/os_v2.img"
#     vm-run.bat "bash tools/async_build.sh start csharp-all"
#
#  Defaults: -j2, target build/os_v2.img (the incremental disk image only;
#  NOT `all`, which also rebuilds data.vdi).  The build VM is 1 vCPU / 2 GB,
#  so high -j values mostly add memory pressure rather than throughput --
#  the real speedup is the STANDALONE_MEX cut in the Makefile (20 dotnet
#  builds -> 1).  Raise with NEX_JOBS for a bigger VM.  With no arguments
#  after `start` the default target is used; any arguments are passed
#  straight to make verbatim instead.
#
#  The worker holds /tmp/nexos_vm.lock -- the SAME lock vm-run.bat uses for
#  `make` and `qemu` -- so an async build can never race a foreground build
#  or a QEMU boot.  While it runs, build/.building exists and
#  tools/vbox_sync.ps1 refuses to convert a half-written os_v2.img.
# =====================================================================
set -u

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)" || exit 1
cd "$ROOT" || exit 1
mkdir -p build

LOG=build/async_build.log
STATUS=build/async_build.status
PIDF=build/async_build.pid
FLAG=build/.building
SUMMARY=build/async_build.summary
HEARTBEAT=build/async_build.heartbeat
LOCK=/tmp/nexos_vm.lock
JOBS="${NEX_JOBS:-2}"
DEFAULT_TARGET=build/os_v2.img
HB_PID=

stamp() { date '+%Y-%m-%d %H:%M:%S'; }

usage() {
    sed -n '2,40p' "$0" | sed 's/^# \{0,1\}//'
}

show_status() {
    echo "---- async build status ----"
    if [ -f "$STATUS" ]; then cat "$STATUS"; else echo "IDLE (no build recorded yet)"; fi

    if [ -f "$FLAG" ]; then
        pid=$(cat "$PIDF" 2>/dev/null || echo '?')
        echo "state  : RUNNING   pid=$pid   build/.building present"
        if [ -f "$HEARTBEAT" ]; then
            hb=$(cat "$HEARTBEAT" 2>/dev/null || echo '')
            now=$(date +%s)
            case "$hb" in ''|*[!0-9]*) hb='' ;; esac
            if [ -n "$hb" ] && [ "$hb" -gt 1700000000 ] 2>/dev/null; then
                echo "heart  : $((now - hb))s since last tick"
            else
                echo "heart  : unreadable (torn write), ignored"
            fi
        fi
        if [ -f "$LOG" ]; then
            echo "log    : $(wc -l < "$LOG") lines, $(stat -c%s "$LOG") bytes"
        fi
    else
        echo "state  : settled (build/.building cleared)"
    fi

    if [ -f build/os_v2.img ]; then
        echo "image  : $(stat -c '%s bytes, modified %y' build/os_v2.img)"
    fi

    if [ -f "$SUMMARY" ]; then
        echo "---- summary ----"
        cat "$SUMMARY"
    elif [ -f "$LOG" ]; then
        echo "---- log tail ----"
        tail -n 12 "$LOG"
    fi
}

# Executed in a detached session.  $* = extra make arguments (may be empty).
worker() {
    local args=("$@")
    local t0 t1 rc state
    t0=$(date +%s)

    # setsid may fork, so publish OUR pid rather than trusting $! in start.
    echo $$ > "$PIDF"

    # Heartbeat proves the worker AND the VM are alive.  A guru-meditation
    # (this VM has crashed on shared-folder VERR_SHARING_VIOLATION before)
    # kills the VM without running the EXIT trap, which would otherwise
    # leave build/.building behind forever and block vbox_sync.ps1 / wait.
    # Global HB_PID: an EXIT trap runs after this function's locals are gone.
    # One shell write per tick (no external `date` process holding the
    # truncation open).  Readers still tolerate a torn read -- see the
    # host-side Get-HeartbeatAge and the checks below.
    ( while :; do printf '%s\n' "$(date +%s)" > "$HEARTBEAT"; sleep 5; done ) &
    HB_PID=$!
    trap 'kill "$HB_PID" 2>/dev/null; rm -f "$FLAG" "$PIDF"' EXIT

    # Append mode: never truncate the lock file another process may hold.
    if ! exec 9>>"$LOCK"; then
        echo "FAIL rc=74 start=$(stamp) reason=cannot_open_lock($LOCK)" > "$STATUS"
        exit 74
    fi
    if ! flock -n 9; then
        # A killed ssh session (or a VM that was hard-reset mid-build) can
        # leave the advisory lock held on the OLD inode even though no make
        # is running any more.  Detect that case, recreate the lock FILE (a
        # new inode = a different lock) and retry once.  NEVER do this while
        # a real build is alive -- two makes would corrupt the image.
        if ps -eo args 2>/dev/null | grep -q '[m]ake .*build/os_v2.img'; then
            echo "FAIL rc=75 start=$(stamp) end=$(stamp) reason=lock_busy" > "$STATUS"
            echo "another build or QEMU boot holds /tmp/nexos_vm.lock" >> "$LOG"
            exit 75
        fi
        echo "[async] stale lock detected -- recreating $LOCK" >> "$LOG"
        rm -f "$LOCK"
        if ! exec 9>>"$LOCK"; then
            echo "FAIL rc=74 start=$(stamp) reason=cannot_reopen_lock($LOCK)" > "$STATUS"
            exit 74
        fi
        if ! flock -n 9; then
            echo "FAIL rc=75 start=$(stamp) end=$(stamp) reason=lock_busy_after_recreate" > "$STATUS"
            exit 75
        fi
    fi

    printf 'RUNNING pid=%s start=%s jobs=%s target=%s\n' \
        "$$" "$(stamp)" "$JOBS" "${args[*]:-$DEFAULT_TARGET (default)}" > "$STATUS"

    : > "$LOG"
    if [ ${#args[@]} -eq 0 ]; then
        make -j"$JOBS" "$DEFAULT_TARGET" > "$LOG" 2>&1
    else
        make -j"$JOBS" "${args[@]}" > "$LOG" 2>&1
    fi
    rc=$?
    t1=$(date +%s)

    # A short digest so `status` answers "did it work?" without a full log.
    {
        echo "==== build digest (rc=$rc, $((t1 - t0))s, -j$JOBS) ===="
        grep -nE 'error:|Error [0-9]|BUILD FAILED|undefined symbol|k64 undefined|K64 fit|BIOS Image built|Kernel64:|==> standalone app:|No rule to make target|Killed|Segmentation fault' "$LOG" | tail -n 40
        echo "==== last 12 lines ===="
        tail -n 12 "$LOG"
    } > "$SUMMARY" 2>/dev/null || true

    state=DONE
    [ "$rc" -ne 0 ] && state=FAIL
    printf '%s rc=%s start=%s end=%s elapsed=%ss pid=%s log=%s\n' \
        "$state" "$rc" "$(date -d "@$t0" '+%Y-%m-%d %H:%M:%S')" \
        "$(stamp)" "$((t1 - t0))" "$$" "$LOG" > "$STATUS"
    exit "$rc"
}

case "${1:-status}" in
    start)
        shift
        if [ -f "$FLAG" ]; then
            pid=$(cat "$PIDF" 2>/dev/null || echo 0)
            if [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null; then
                echo "[async] a build is already running (pid=$pid); nothing started."
                show_status
                exit 0
            fi
            echo "[async] clearing stale build/.building (pid $pid is gone)"
        fi
        rm -f "$STATUS" "$SUMMARY" "$LOG" "$PIDF" "$HEARTBEAT"
        : > "$FLAG"

        # setsid + nohup + all three fds redirected: ssh returns immediately
        # instead of waiting on inherited pipes held by the build children.
        setsid nohup bash "$0" __worker "$@" </dev/null >/dev/null 2>&1 &
        launcher=$!

        # The worker rewrites PIDF with its own $$; wait briefly for it.
        i=0
        while [ ! -s "$STATUS" ] && [ "$i" -lt 20 ]; do
            sleep 0.2
            i=$((i + 1))
        done
        pid=$(cat "$PIDF" 2>/dev/null || echo "$launcher")
        echo "[async] detached build started: pid=$pid  -j$JOBS"
        echo "[async]   args  : ${*:-$DEFAULT_TARGET (default)}"
        echo "[async]   log   : $ROOT/$LOG"
        echo "[async]   check : vm-run.bat \"bash tools/async_build.sh status\""
        show_status
        ;;

    __worker)
        shift
        worker "$@"
        ;;

    status)
        show_status
        ;;

    log)
        if [ ! -f "$LOG" ]; then echo "[async] no log yet"; exit 0; fi
        tail -n 60 "$LOG"
        ;;

    follow)
        if [ ! -f "$LOG" ]; then echo "[async] no log yet"; exit 0; fi
        tail -f "$LOG"
        ;;

    wait)
        shift
        limit=${1:-1800}
        t0=$(date +%s)
        while [ -f "$FLAG" ]; do
            now=$(date +%s)
            # A stale heartbeat means the VM died (trap EXIT never ran).
            # Ignore torn/empty reads: parsing them as 0 once made us clear
            # .building while os_v2.img was still being written.  An
            # observer must NEVER clear that flag -- only `start` may, after
            # confirming the previous worker pid is gone.
            if [ -f "$HEARTBEAT" ]; then
                hb=$(cat "$HEARTBEAT" 2>/dev/null || echo '')
                case "$hb" in ''|*[!0-9]*) hb='' ;; esac
                if [ -n "$hb" ] && [ "$hb" -gt 1700000000 ] 2>/dev/null &&
                   [ $((now - hb)) -gt 90 ]; then
                    echo "[async] worker heartbeat stopped $((now - hb))s ago; VM likely crashed. build/.building kept for safety."
                    show_status
                    exit 70
                fi
            fi
            if [ $((now - t0)) -ge "$limit" ]; then
                echo "[async] timed out after ${limit}s; build is still running."
                show_status
                exit 124
            fi
            sleep 2
        done
        show_status
        rc=$(sed -n 's/.* rc=\([0-9][0-9]*\).*/\1/p' "$STATUS" 2>/dev/null | head -1)
        exit "${rc:-1}"
        ;;

    stop)
        pid=$(cat "$PIDF" 2>/dev/null || echo '')
        if [ -z "$pid" ]; then echo "[async] no running build"; exit 0; fi
        kill -TERM "-$pid" 2>/dev/null || kill -TERM "$pid" 2>/dev/null || true
        sleep 1
        kill -KILL "-$pid" 2>/dev/null || true
        rm -f "$FLAG" "$PIDF"
        echo "STOPPED rc=130 end=$(stamp) pid=$pid" > "$STATUS"
        echo "[async] stopped pid=$pid (process group)"
        ;;

    -h|--help|help)
        usage
        ;;

    *)
        echo "[async] unknown action: $1" >&2
        usage
        exit 2
        ;;
esac
