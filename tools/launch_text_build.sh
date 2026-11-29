#!/bin/bash
# Launch the typography build in the background, detached from the ssh session.
pkill -f build_text_typography.sh 2>/dev/null || true
nohup bash /media/sf_NexOS/NexOS/tools/build_text_typography.sh > /tmp/text_build_console.log 2>&1 &
echo "LAUNCHED pid=$!"
