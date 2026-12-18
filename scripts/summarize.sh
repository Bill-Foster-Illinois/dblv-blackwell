#!/usr/bin/env bash
# One line from a dblv_live --out CSV: the Sentry's round trip (column 2) and
# the host's part (column 3), in microseconds: fastest, 5%, median; the
# network and both cards (round trip less the host's part, round by round);
# and the busiest 1 us bin.
#
# Usage:   scripts/summarize.sh FILE.csv
f=$1
pick() {
    tail -n +2 "$f" | awk -F, "{ printf \"%.2f\\n\", ($1) / 1000 }" | sort -n |
        awk '{ v[NR] = $1 } END { printf "%6.2f %6.2f %6.2f", v[1], v[int(NR * 0.05) + 1], v[int(NR / 2) + 1] }'
}
mode=$(tail -n +2 "$f" | awk -F, '{ b[int($2 / 1000)]++; n++ } END { best = -1; for (i in b) if (best < 0 || b[i] > b[best]) best = i; printf "%d-%d us (%.0f%%) n=%d", best, best + 1, 100 * b[best] / n, n }')
echo "round trip $(pick '$2') | host $(pick '$3') | network+cards $(pick '$2 - $3') | most $mode"
