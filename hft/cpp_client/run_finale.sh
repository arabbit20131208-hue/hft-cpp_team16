#!/usr/bin/env bash
# run_finale.sh — Phase 7: the tournament configuration (hft/scenarios/week10.json).
#
#   ./hft/cpp_client/run_finale.sh                       one venue  (EXCHANGE_URL)
#   EXCHANGE_URL_0=ws://... EXCHANGE_URL_1=ws://... ./hft/cpp_client/run_finale.sh
#                                                        two venues (multi_venue)
#
# The C++ client speaks to one venue per process, so multi_venue runs two bots
# (gateway + strategy each), VENUE=0 and VENUE=1, sharing one cross-venue
# touch cache in shared memory (XVENUE_SHM). Every setting below can be
# overridden from the environment; with none of them the bot is the Phase 6 one.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

# Finale limits: order_quota 6 per tick, position_limit 1200, SHORT_LOCATE_CAP 600.
# We quote size 1 and stay far inside the limits (inventory risk, not the cap, binds).
export STRATEGY_MODE="${STRATEGY_MODE:-mm}"
export POSITION_LIMIT="${POSITION_LIMIT:-20}"
export SHORT_LOCATE_CAP="${SHORT_LOCATE_CAP:-600}"
export QUOTE_SIZE="${QUOTE_SIZE:-1}"
export ORDER_QUOTA="${ORDER_QUOTA:-6}"
export MARKOUT_BOOKS="${MARKOUT_BOOKS:-10}"        # ~1 s at the arena's update rate per symbol
export PRICE_IMPROVE_EDGE="${PRICE_IMPROVE_EDGE:-0.2}"
export FEE_PER_SIDE="${FEE_PER_SIDE:-0.006}"
export AUCTION_GATE="${AUCTION_GATE:-1}"           # no continuous quoting in auctions / halts

if [[ -n "${EXCHANGE_URL_0:-}" && -n "${EXCHANGE_URL_1:-}" ]]; then
  export XVENUE_SHM="${XVENUE_SHM:-/hft16_xvenue_$$}"
  # Each venue gets its own gateway/strategy shared-memory region and log.
  VENUE=0 EXCHANGE_URL="$EXCHANGE_URL_0" HFT_SHM="/hft16_v0_$$" "$HERE/launch.sh" "$@" 2> venue0.log &
  p0=$!
  VENUE=1 EXCHANGE_URL="$EXCHANGE_URL_1" HFT_SHM="/hft16_v1_$$" "$HERE/launch.sh" "$@" 2> venue1.log &
  p1=$!
  trap 'kill -INT $p0 $p1 2>/dev/null; wait; rm -f /dev/shm${XVENUE_SHM} 2>/dev/null || true' INT TERM
  echo "[finale] venue 0 pid $p0 (venue0.log), venue 1 pid $p1 (venue1.log), cache $XVENUE_SHM" >&2
  wait
else
  exec "$HERE/launch.sh" "$@"
fi
