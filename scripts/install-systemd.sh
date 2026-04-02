#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DECODER="$ROOT_DIR/build/dcf77_decoder"
WEB="$ROOT_DIR/build/dcf77_web"

if [[ ! -x "$DECODER" ]]; then
  echo "ERROR: $DECODER not found. Run build-cmake.sh first."
  exit 1
fi
if [[ ! -x "$WEB" ]]; then
  echo "ERROR: $WEB not found. Run build-cmake.sh first."
  exit 1
fi

echo "Stopping services (if running)..."
sudo systemctl stop dcf77.service 2>/dev/null || true
sudo systemctl stop dcf77-web.service 2>/dev/null || true

echo "Installing binaries..."
sudo install -m 0755 "$DECODER" /usr/local/bin/dcf77_decoder
sudo install -m 0755 "$WEB" /usr/local/bin/dcf77_web

echo "Installing healthcheck script..."
sudo install -m 0755 "$ROOT_DIR/scripts/dcf77-healthcheck.sh" /usr/local/sbin/dcf77-healthcheck.sh

echo "Installing systemd units..."
sudo install -m 0644 "$ROOT_DIR/systemd/dcf77.service" /etc/systemd/system/dcf77.service
sudo install -m 0644 "$ROOT_DIR/systemd/dcf77-healthcheck.service" /etc/systemd/system/dcf77-healthcheck.service
sudo install -m 0644 "$ROOT_DIR/systemd/dcf77-healthcheck.timer" /etc/systemd/system/dcf77-healthcheck.timer
sudo install -m 0644 "$ROOT_DIR/systemd/dcf77-web.service" /etc/systemd/system/dcf77-web.service

echo "Enabling services..."
sudo systemctl daemon-reload
sudo systemctl enable --now dcf77.service
sudo systemctl enable --now dcf77-healthcheck.timer
sudo systemctl enable --now dcf77-web.service

echo "Done."
echo "Status:"
sudo systemctl --no-pager --full status dcf77.service || true
sudo systemctl --no-pager --full status dcf77-web.service || true
sudo systemctl --no-pager --full status dcf77-healthcheck.timer || true
