#!/usr/bin/env bash
set -euo pipefail

SERVICE_NAME="${SERVICE_NAME:-dcf77}"
LOG_FILE="${LOG_FILE:-/var/log/dcf77/dcf77.log}"
MAX_SILENCE_MIN="${MAX_SILENCE_MIN:-20}"

log() {
  logger -t dcf77-healthcheck "$*"
  echo "[dcf77-healthcheck] $*"
}

if ! systemctl is-active --quiet "${SERVICE_NAME}.service"; then
  log "service ${SERVICE_NAME} is not active, restarting"
  systemctl restart "${SERVICE_NAME}.service"
  exit 0
fi

if [[ ! -f "$LOG_FILE" ]]; then
  log "log file missing ($LOG_FILE), restarting ${SERVICE_NAME}"
  systemctl restart "${SERVICE_NAME}.service"
  exit 0
fi

last_ok_line="$(grep "OK DCF77 UTC" "$LOG_FILE" | tail -n 1 || true)"
if [[ -z "$last_ok_line" ]]; then
  log "no successful decode entries found, restarting ${SERVICE_NAME}"
  systemctl restart "${SERVICE_NAME}.service"
  exit 0
fi

last_ts="$(awk '{gsub(/[\[\]]/, ""); print $1" "$2}' <<<"$last_ok_line")"
if ! last_epoch="$(date -d "$last_ts" +%s 2>/dev/null)"; then
  log "cannot parse timestamp from line: $last_ok_line"
  systemctl restart "${SERVICE_NAME}.service"
  exit 0
fi

now_epoch="$(date +%s)"
silence_sec=$(( now_epoch - last_epoch ))
limit_sec=$(( MAX_SILENCE_MIN * 60 ))

if (( silence_sec > limit_sec )); then
  # Don't restart — signal loss is an antenna/RF issue, not a software bug.
  # Restarting would only reset the bootstrap counter and lose accumulated bits.
  log "WARNING: no valid frames for ${silence_sec}s (limit=${limit_sec}s) — check antenna/RF"
else
  log "healthy: last valid frame ${silence_sec}s ago"
fi
