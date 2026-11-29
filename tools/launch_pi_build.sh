#!/bin/bash
# Launch the Pi compute build in the VM background so the host cmd wrapper
# cannot eat the redirection/pipe characters.
cd /tmp
nohup bash /tmp/build_pi_compute.sh > /tmp/pi_build_console.log 2>&1 &
echo "LAUNCHED pid=$!"
