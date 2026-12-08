#!/bin/bash
# v3 overnight orchestrator. Runs ~/lpa-v3/queue.txt items one by one.
#   queue line: ID|TIMEOUT_S|PERF|COMMAND      (# comments, "END" = no more)
# State: ~/lpa-v3/state/ID.{done,fail.N,skip}, progress in progress.tsv,
# human summary in STATUS.md. The queue file is re-read before every item,
# so items can be appended while it runs. Completed items are skipped on
# restart. A failed item is retried once, then the queue moves on.
set -u
V3=${V3:-$HOME/lpa-v3}
Q=${Q:-$V3/queue2.txt}; ST=$V3/state; LOG=$V3/logs; PROG=$V3/progress.tsv
GATE_UNTIL=${GATE_UNTIL:-"02:30"}     # wait for host governor until then
STALL_S=${STALL_S:-1500}             # kill an item only if no output for this long
CAP_S=${CAP_S:-21600}                # absolute cap per item (6 h)
POST=${POST:-$V3/post.sh}
mkdir -p "$ST" "$LOG"
[ -s "$PROG" ] || printf 'id\tattempt\tstart\tend\tsecs\trc\thost\n' > "$PROG"
echo $$ > "$V3/orch.pid"; echo "$$ $(date +%T) orch2" >> "$V3/orch.pids"

hm() { date +%H%M; }
before() { [ "$(hm)" -lt "$(echo "$1" | tr -d :)" ] || [ "$(date +%H)" -ge 12 ]; }
host_ok() {
    [ "$(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor)" = performance ] &&
    [ "$(cat /sys/devices/system/cpu/intel_pstate/no_turbo)" = 1 ]
}
host_str() { echo "gov=$(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor),no_turbo=$(cat /sys/devices/system/cpu/intel_pstate/no_turbo)"; }
say() { echo "$(date '+%m/%d %H:%M:%S') $*" >> "$LOG/orch.log"; }

status() {
    {
        echo "# v3 queue status ($(date '+%m/%d %H:%M:%S'))"
        echo; echo "orchestrator pid $(cat "$V3/orch.pid") | host $(host_str) | $(df -h "$HOME" | awk 'NR==2{print "disk free "$4}') | $(free -m | awk '/^Mem|^메모리/{print "mem avail "$7" MB"}')"
        echo; echo "| id | state | note |"; echo "|---|---|---|"
        grep -v '^#' "$Q" | grep '|' | while IFS='|' read -r id to perf cmd; do
            s=pending; n=
            [ -e "$ST/$id.running" ] && s=RUNNING
            [ -e "$ST/$id.done" ] && { s=done; n=$(cat "$ST/$id.done"); }
            ls "$ST/$id".fail.* > /dev/null 2>&1 && { s="failed x$(ls "$ST/$id".fail.* | wc -l)"; n=$(cat "$(ls "$ST/$id".fail.* | tail -1)"); }
            [ -e "$ST/$id.done" ] && s=done
            [ -e "$ST/$id.skip" ] && { s=skipped; n=$(cat "$ST/$id.skip"); }
            echo "| $id | $s | $n |"
        done
    } > "$V3/STATUS.md.tmp" && mv "$V3/STATUS.md.tmp" "$V3/STATUS.md"
}

kill_ours() {    # leftover QEMU of this queue only (paths under lpa-v3 or v3 builds)
    pgrep -f 'qemu-system.*(lpa-v3|v3-perf|bench-2bdbf48ff|bench-6a0d8f94f|lpa-final-v2/v2|lpa-lab/real)' | while read -r p; do
        say "killing leftover qemu $p"; kill "$p"; sleep 5; kill -9 "$p" 2>/dev/null
    done
}

say "orchestrator start pid $$ host $(host_str)"
while :; do
    status
    next=
    while IFS='|' read -r id to perf cmd; do
        case "$id" in ''|'#'*|END) continue ;; esac
        [ -e "$ST/$id.done" ] || [ -e "$ST/$id.skip" ] && continue
        [ -e "$ST/$id.running" ] && continue
        nf=$(ls "$ST/$id".fail.* 2>/dev/null | wc -l)
        [ "$nf" -ge 2 ] && continue
        next="$id|$to|$perf|$cmd"; break
    done < <(grep -v '^\s*$' "$Q")
    if [ -z "$next" ]; then
        if grep -qx END "$Q"; then say "queue finished"; status; break; fi
        sleep 60; continue
    fi
    IFS='|' read -r id to perf cmd <<< "$next"
    # never two QEMU at once
    w=0
    while pgrep qemu-system > /dev/null; do
        [ $w = 0 ] && say "waiting: another QEMU is running"; w=1; sleep 30
    done
    if [ "$perf" = 1 ] && ! host_ok; then
        if before "$GATE_UNTIL"; then
            say "waiting for host governor=performance/no_turbo=1 ($(host_str)) until $GATE_UNTIL"
            while ! host_ok && before "$GATE_UNTIL"; do status; sleep 60; done
        fi
        host_ok || say "host still not configured ($(host_str)); running $id anyway, marked"
    fi
    nf=$(ls "$ST/$id".fail.* 2>/dev/null | wc -l); att=$((nf + 1))
    hs=$(host_str); t0=$(date +%s); s0=$(date '+%H:%M:%S')
    touch "$ST/$id.running"
    say "start $id attempt $att ($hs): $cmd"
    FORCE=1 timeout --kill-after=60 "$CAP_S" setsid bash -c "$cmd" > "$LOG/$id.a$att.log" 2>&1 &
    cpid=$!; stalled=0
    while kill -0 "$cpid" 2>/dev/null; do
        sleep 30
        newest=$(find "$V3/results" "$V3/real/logs" "$V3/real/results" "$LOG/$id.a$att.log" \
                 /home/leeyungyo/lpa-new/tools/adapt/logs "$HOME/linux-pipe-adaptive/tools/adapt/logs" \
                 -type f -newermt "-${STALL_S} seconds" 2>/dev/null | head -n 1)
        if [ -z "$newest" ] && [ $(( $(date +%s) - t0 )) -gt "$STALL_S" ]; then
            say "STALL: no output for ${STALL_S}s in $id, stopping it"; stalled=1
            kill_ours; pkill -TERM -s "$(ps -o sid= -p "$cpid" | tr -d ' ')" 2>/dev/null; sleep 10; kill -9 "$cpid" 2>/dev/null
            break
        fi
    done
    wait "$cpid"; rc=$?
    [ "$stalled" = 1 ] && rc=125
    rm -f "$ST/$id.running"
    kill_ours
    secs=$(( $(date +%s) - t0 ))
    printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\n' "$id" "$att" "$s0" "$(date '+%H:%M:%S')" "$secs" "$rc" "$hs" >> "$PROG"
    if [ "$rc" = 0 ]; then
        echo "ok ${secs}s $hs" > "$ST/$id.done"; say "done $id rc=0 ${secs}s"
    else
        echo "rc=$rc ${secs}s $(tail -n 2 "$LOG/$id.a$att.log" | tr '\n' ' ' | cut -c1-200)" > "$ST/$id.fail.$att"
        say "FAIL $id rc=$rc ${secs}s"
    fi
    [ -x "$POST" ] && timeout 600 "$POST" "$id" >> "$LOG/post.log" 2>&1
    status
done
say "orchestrator exit"
