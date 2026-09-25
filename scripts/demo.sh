#!/usr/bin/env bash
# End-to-end demonstration: bring up a three-cell cluster, load a segment,
# query it from the Java database tier, and kill a cell mid-flight to show the
# query still returns the right answer.
#
#   make all java && ./scripts/demo.sh
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DATA="${STRATA_DEMO_DIR:-/tmp/strata-demo}"
ROWS="${STRATA_DEMO_ROWS:-400000}"
BASE_PORT="${STRATA_DEMO_PORT:-7010}"
CELLS="cell-0=127.0.0.1:$BASE_PORT,cell-1=127.0.0.1:$((BASE_PORT+1)),cell-2=127.0.0.1:$((BASE_PORT+2))"
MAP="$DATA/cluster.map"
PIDS=()

cleanup() {
  for p in "${PIDS[@]:-}"; do kill "$p" 2>/dev/null || true; done
  wait 2>/dev/null || true
}
trap cleanup EXIT

say() { printf '\n\033[1m== %s\033[0m\n' "$*"; }

rm -rf "$DATA"; mkdir -p "$DATA"

say "starting three storage cells"
for i in 0 1 2; do
  "$ROOT/build/cellsrv" --data-dir "$DATA/c$i" --id "cell-$i" \
      --port $((BASE_PORT+i)) --flash-cache-mb 64 --log-level warn \
      >"$DATA/c$i.log" 2>&1 &
  PIDS+=($!)
done
sleep 1.5
"$ROOT/build/stratactl" --cells "$CELLS" ping

say "creating and loading the orders segment ($ROWS rows, 6 partitions, 2 replicas)"
"$ROOT/build/stratactl" --cells "$CELLS" create --segment orders
"$ROOT/build/stratactl" --cells "$CELLS" load --segment orders \
    --rows "$ROWS" --partitions 6 --replication 2 --map "$MAP"
"$ROOT/build/stratactl" --cells "$CELLS" status

JAVA_RUN=(java -cp "$ROOT/build/java" com.strata.client.Main --cells "$CELLS" --map "$MAP")

say "aggregate pushed down to the cells"
"${JAVA_RUN[@]}" "SELECT COUNT(*), SUM(amount), AVG(amount) FROM orders WHERE region = 'eu-frankfurt-1'"

say "selective filter: the cells return a handful of rows out of $ROWS"
"${JAVA_RUN[@]}" "SELECT order_id, amount FROM orders WHERE amount > 9990 AND status = 'SHIPPED' LIMIT 10"

say "the planner declines to offload a non-selective full projection"
"${JAVA_RUN[@]}" --explain "SELECT * FROM orders"

say "verifying offload and block mode agree on the same query"
"${JAVA_RUN[@]}" --verify "SELECT COUNT(*), MIN(amount), MAX(amount) FROM orders WHERE region LIKE 'us-%'"

say "arming a failpoint so cell-1 refuses every scan"
"$ROOT/build/stratactl" --cells "$CELLS" failpoint --cell cell-1 --name reject_all --prob 1.0

say "the same query, with one cell down: identical answer, served from mirrors"
"${JAVA_RUN[@]}" "SELECT COUNT(*), SUM(amount), AVG(amount) FROM orders WHERE region = 'eu-frankfurt-1'"

say "full backup of cell-0, establishing a watermark"
"$ROOT/build/stratactl" --cells "$CELLS" backup --segment orders --cell cell-0 --since 0 \
    | grep -E 'at version|extent\(s\) changed|need shipping'
WATERMARK=$("$ROOT/build/stratactl" --cells "$CELLS" backup --segment orders --cell cell-0 \
    --since 0 | sed -n 's/.*--since \([0-9]*\).*/\1/p')
echo "watermark is $WATERMARK"

say "smart file creation: capacity formatted at the cell, not shipped to it"
"$ROOT/build/stratactl" --cells "$CELLS" createfile --segment orders --cell cell-0 \
    --extents 4 --rows-hint 8192

say "incremental backup since the watermark: only the new extents need shipping"
"$ROOT/build/stratactl" --cells "$CELLS" backup --segment orders --cell cell-0 \
    --since "$WATERMARK" | grep -E 'extent\(s\) changed|need shipping|next incremental'

say "cell metrics"
"$ROOT/build/stratactl" --cells "$CELLS" metrics --cell cell-0 | grep -E 'bytes_(eligible|returned)|units_pruned|scans_total' | grep -v '^#'

say "demo complete"
