#!/bin/bash
# wait for the old orchestrator (queue.txt) to finish its current item, then run orch2
OLD=87134
while kill -0 $OLD 2>/dev/null; do sleep 20; done
echo "$(date '+%m/%d %H:%M:%S') old orch $OLD gone, starting orch2" >> $HOME/lpa-v3/logs/orch.log
exec bash $HOME/lpa-v3/orch2.sh
