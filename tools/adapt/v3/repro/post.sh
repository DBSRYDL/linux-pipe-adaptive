#!/bin/bash
# after each queue item: refresh analysis, copy results into the v3 branch, commit, push
V3=$HOME/lpa-v3; W=/home/leeyungyo/lpa-new; D=$W/tools/adapt/v3/results
mkdir -p "$D/syn" "$D/real" "$D/bench" "$D/logs"
[ -x "$V3/analyze.sh" ] && timeout 300 bash "$V3/analyze.sh" >> "$V3/logs/analyze.log" 2>&1
cp -u "$V3"/results/*.rows "$V3"/results/*.tl "$V3"/results/*.meta "$V3"/results/*.status "$D/syn/" 2>/dev/null
for f in "$V3"/results/*.console.log; do [ -e "$f" ] && { [ -e "$D/logs/$(basename "$f").gz" ] && [ "$D/logs/$(basename "$f").gz" -nt "$f" ] || gzip -c "$f" > "$D/logs/$(basename "$f").gz"; }; done
cp -u "$V3"/real/results/*.csv "$V3"/real/results/*.txt "$D/real/" 2>/dev/null
cp -u "$V3"/real/logs/run-*.log "$D/real/" 2>/dev/null
mkdir -p "$D/real2"; cp -u "$V3"/real2/results/*.csv "$V3"/real2/results/*.txt "$V3"/real2/logs/run-*.log "$V3"/real2/guest-init-m2 "$V3"/mk-real2.sh "$D/real2/" 2>/dev/null
cp -u "$V3"/bench/*.csv "$D/bench/" 2>/dev/null
cp -u "$HOME"/linux-pipe-adaptive/tools/adapt/bench/results/*-v3leg.csv "$D/bench/" 2>/dev/null
cp "$V3/progress.tsv" "$V3/STATUS.md" "$V3/queue.txt" "$V3/queue2.txt" "$D/" 2>/dev/null
cp "$V3"/logs/orch.log "$D/logs/" 2>/dev/null
[ -d "$V3/analysis" ] && { mkdir -p "$D/analysis"; cp -r "$V3"/analysis/* "$D/analysis/"; }
cd "$W" || exit 1
git add tools/adapt/v3 tools/adapt/bench/results >/dev/null 2>&1
git -c user.name=DBSRYDL -c user.email=104621933+DBSRYDL@users.noreply.github.com commit -q -m "tools/adapt/v3: results after ${1:-update}

Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>" >/dev/null 2>&1
for i in 1 2 3 4; do timeout 90 git push -q -u origin feat/adaptive-v3-reclaim >/dev/null 2>&1 && { echo "$(date +%T) pushed after $1"; exit 0; }; sleep $((i*5)); done
echo "$(date +%T) push failed after $1 (kept local)"
