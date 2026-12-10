#!/bin/bash
# Print how many agents are waiting for the zeus phone lock (and who holds it).
ino=$(stat -c %i /tmp/opencode/zeus-phone.lock)
n=$(grep ":$ino " /proc/locks | grep -c -- '->')
h=$(grep ":$ino " /proc/locks | grep -v -- '->' | awk '{print $5}' | head -1)
echo "waiting=$n holder=${h:-none}"
