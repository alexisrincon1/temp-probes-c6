#!/bin/bash
# Build temp_probes_c6 on a RAM disk (custom partitions.csv: a partition change needs one USB flash) and push it to the XIAO C6 over Wi-Fi (ArduinoOTA). Needs secrets.h (see secrets.h.example).
#   ./ota.sh            Wi-Fi update to <board ip> (or OTA_HOST=...)
#   ./ota.sh usb        USB flash instead (first board plugged into the Mac)
set -e
cd "$(dirname "$0")"
SECRETS=${SECRETS:-./secrets.h}
[ -f "$SECRETS" ] || { echo "secrets.h not found: copy secrets.h.example to secrets.h and fill it in"; exit 1; }
FQBN=esp32:esp32:XIAO_ESP32C6
BIG="--build-property upload.maximum_size=1966080"   # partitions.csv: 1.875 MB app slots
DEV=$(hdiutil attach -nomount ram://1048576 | awk '{print $1}')
trap 'hdiutil detach "$DEV" -force >/dev/null 2>&1 || true' EXIT
diskutil erasevolume APFS TC6Build "$DEV" >/dev/null
if [ "$1" = "usb" ]; then
  arduino-cli compile $BIG --upload -p "$(ls /dev/cu.usbmodem* | head -1)" --fqbn $FQBN --build-path /Volumes/TC6Build/build .
else
  arduino-cli compile $BIG --fqbn $FQBN --build-path /Volumes/TC6Build/build .
  PASS=$(sed -n 's/^#define OTA_PASSWORD "\([^"]*\)".*/\1/p' "$SECRETS")
  python3 -I "$(ls -d ~/Library/Arduino15/packages/esp32/hardware/esp32/*/tools | tail -1)/espota.py" \
    -i "${OTA_HOST:?set OTA_HOST=<board ip>}" -a "$PASS" -f /Volumes/TC6Build/build/temp_probes_c6.ino.bin -r
fi
