#!/bin/bash
# after the whole queue: put the reproducibility files into the v3 branch and push
set -u
V3=$HOME/lpa-v3; W=$HOME/lpa-new; D=$W/tools/adapt/v3/repro
mkdir -p "$D/plans" "$D/runner"
cp "$V3"/orch.sh "$V3"/orch2.sh "$V3"/orch2-start.sh "$V3"/post.sh "$V3"/analyze.py "$V3"/analyze.sh \
   "$V3"/mk-real2.sh "$V3"/build-v31.sh "$V3"/final-upload.sh "$V3"/queue1-orig.txt "$V3"/queue2.txt "$D/" 2>/dev/null
cp "$V3"/plans/* "$D/plans/"
cp "$HOME/다운로드/lpa-v2-c1.sh" "$D/runner/lpa-v2-c1.sh"
cp "$V3"/real2/guest-init-m2 "$D/runner/" 2>/dev/null
[ -e "$HOME/lpa-work/REPORT.md" ] && cp "$HOME/lpa-work/REPORT.md" "$HOME/lpa-work/REPORT_design.md" "$W/tools/adapt/v3/"
bash "$V3/post.sh" final-queue-end
cd "$W" || exit 1
git add tools/adapt/v3
git -c user.name=DBSRYDL -c user.email=104621933+DBSRYDL@users.noreply.github.com commit -q -m "tools/adapt/v3: reproducibility files (orchestrator, analysis, plans, V2 runner)

Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>" || echo "nothing new to commit"
for i in 1 2 3 4; do timeout 90 git push -u origin feat/adaptive-v3-reclaim && { git log --oneline -3; exit 0; }; sleep $((i*5)); done
echo "push failed"; exit 1
