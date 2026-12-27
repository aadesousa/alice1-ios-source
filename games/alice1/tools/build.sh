#!/bin/bash
# In the container: builds the Linux test program; prints only errors.
cd /a1 && cmake -S port/games/alice1 -B work/build -G Ninja -DALICE1_GEN_DIR=/a1/work/gen >/dev/null &&
nice -n 10 ninja -C work/build -j${J:-5} ${T:-alice1} 2>&1 | grep -E "error|undefined|referenced|warning: unused|Linking|FAILED" | cut -c1-300 | head -${N:-40}
