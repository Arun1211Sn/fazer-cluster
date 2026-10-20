#!/bin/bash
# Wait for the IDF clone, install its toolchain, build the firmware and flash it.
# Chained so the whole thing runs unattended once the clone (which is sharing a
# single wifi link with the AOSP sync) finally lands.
set -o pipefail
cd /mnt/nvme3/gram-esp32

echo "[1/5] waiting for esp-idf clone..."
while pgrep -f "git clone -b v5.3.2" >/dev/null 2>&1; do sleep 20; done
if [ ! -f esp-idf/install.sh ]; then
    echo "FAIL: esp-idf/install.sh missing - clone did not complete"; exit 1
fi
echo "      clone done ($(du -sh esp-idf | cut -f1))"

echo "[2/5] installing xtensa toolchain for esp32..."
./esp-idf/install.sh esp32 2>&1 | tail -5 || { echo "FAIL: install.sh"; exit 1; }

echo "[3/5] sourcing export.sh"
# shellcheck disable=SC1091
. ./esp-idf/export.sh >/dev/null 2>&1 || { echo "FAIL: export.sh"; exit 1; }
idf.py --version

echo "[4/5] building firmware"
cd firmware
idf.py set-target esp32 2>&1 | tail -3
idf.py build 2>&1 | tail -25 || { echo "FAIL: build"; exit 1; }

echo "[5/5] flashing /dev/ttyUSB0"
idf.py -p /dev/ttyUSB0 -b 460800 flash 2>&1 | tail -15 || { echo "FAIL: flash"; exit 1; }
echo "DONE: flashed"
