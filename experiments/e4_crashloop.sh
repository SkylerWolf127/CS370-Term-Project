#!/bin/bash
# E4 crash loop: the real supervisor code (src/supervisor.c) with its
# production policy, but the camera worker replaced by a stub that exits at
# once. Counts restarts in RUN seconds and the CPU it all took.
#   RUN=60 NOTE="..." experiments/e4_crashloop.sh
. "$(dirname "$0")/common.sh"
RUN=${RUN:-60}
setup e4
echo "run=$RUN" >> "$OUT/meta.txt"
make -C "$REPO" >/dev/null
OBJS=$(find "$REPO/build" -maxdepth 1 -name '*.o' ! -name main.o | sort)
gcc -std=c2x -Wall -Wextra -Wpedantic -Wvla -Werror -I"$REPO/include" \
    "$REPO/experiments/crashloop.c" $OBJS -o "$REPO/build/crashloop"
say "running the supervisor with a crashing camera stub for $RUN s"
( cd "$OUT" && "$REPO/build/crashloop" "$RUN" crashloop.txt > stdout.txt )
cat "$OUT/crashloop.txt"
python3 -I "$REPO/experiments/analyze.py" e4 "$OUT" | tee "$OUT/summary.md"
