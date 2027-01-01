#!/bin/bash
# Serial install of v0.10-beta5 (full layout): first install, or recovery.
# Normal updates go over WiFi: see update.sh.
#
#   ./flash.sh /dev/cu.usbserial-XXXX            the image is chosen from the chip
#   ./flash.sh /dev/cu.usbserial-XXXX allchips   or say which: allchips | rev3
#
# There are two application images. "rev3" has every machine, Groove included, and
# boots only on an ESP32 of revision 3 or newer. "allchips" boots on any ESP32 and
# has every machine except Groove. This script asks the chip which it is.
# Needs esptool.py (pip install esptool).
set -e
PORT="${1:?usage: ./flash.sh <serial-port> [allchips|rev3]}"
WANT="${2:-}"
cd "$(dirname "$0")"
if [ -z "$WANT" ]; then
  INFO=$(esptool.py -p "$PORT" --before default_reset --after no_reset chip_id 2>&1) || { echo "$INFO"; echo "could not talk to the chip on $PORT"; exit 1; }
  LINE=$(echo "$INFO" | grep -i 'revision' | head -1)
  REV=$(echo "$LINE" | sed -n 's/.*[Rr]evision v\{0,1\}\([0-9][0-9]*\).*/\1/p')
  [ -n "$REV" ] || { echo "$INFO"; echo "could not read the chip revision: run again with allchips or rev3"; exit 1; }
  echo "chip: $LINE"
  if [ "$REV" -ge 3 ]; then WANT=rev3; else WANT=allchips; fi
fi
case "$WANT" in
  rev3)     APP=ctag-straempler-rev3.bin ;;
  allchips) APP=ctag-straempler-allchips.bin ;;
  *) echo "unknown image '$WANT' (allchips or rev3)"; exit 1 ;;
esac
echo "installing $APP"
esptool.py -p "$PORT" -b 460800 --before default_reset --after hard_reset --chip esp32 \
  write_flash --flash_mode dio --flash_size detect --flash_freq 80m \
  0x1000  bootloader.bin \
  0x8000  partition-table.bin \
  0xf000  ota_data_initial.bin \
  0x20000 "$APP"
