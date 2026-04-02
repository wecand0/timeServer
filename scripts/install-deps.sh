#!/usr/bin/env bash
set -euo pipefail

echo "Installing build dependencies..."
sudo apt-get update
sudo apt-get install -y build-essential cmake pkg-config libgpiod-dev

if ! command -v pkg-config >/dev/null 2>&1; then
  echo "ERROR: pkg-config not found after install."
  exit 1
fi

if ! pkg-config --exists libgpiod; then
  echo "ERROR: libgpiod is not visible to pkg-config."
  exit 1
fi

gpiod_ver="$(pkg-config --modversion libgpiod)"
echo "Detected libgpiod version: ${gpiod_ver}"

if command -v dpkg >/dev/null 2>&1; then
  if ! dpkg --compare-versions "$gpiod_ver" ge "2.0"; then
    echo "ERROR: libgpiod >= 2.0 is required, found ${gpiod_ver}."
    echo "Install v2 packages or build libgpiod v2 from source."
    exit 1
  fi
fi

echo "Dependencies are installed and compatible."
