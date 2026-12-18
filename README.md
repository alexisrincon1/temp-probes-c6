# temp-probes-c6

Firmware for a Seeed XIAO ESP32-C6 with up to three DS18B20 temperature probes, one per pin (2026-10-31):
D1 = `temp_probe_5`, D3 = `temp_probe_6`, D5 = `temp_probe_7`. Built like the soil board (soil_probes_c6).

**Bluetooth first:** it reads every 5 minutes and advertises the latest reading all the time (manufacturer data,
company 0xFFFF: `'T' 'P' 01 first count seq` + int16 °C×100 per probe, 0x8000 = no probe). The garden's ESPHome
proxies decode it (`esphome/ble-proxy/temp_ble.h`) and publish `soil_probes/temp_probe_N/state`.

**Wi-Fi fallback:** a heartbeat every minute on `soil_probes/temp_c6/heartbeat`. If the Pi (garden-data) hasn't had a
Bluetooth reading of a probe for 7 minutes it sets retained `soil_probes/temp_c6/fallback` = `ON` and the board also
publishes over Wi-Fi (`"via": "temp-c6-wifi"`) until Bluetooth is steady again (`OFF`).
**HTTPS fallback (2026-11-03):** if the MQTT broker (192.168.1.10: garden Pi, or the camera Pi) hasn't answered for
3 minutes, e.g. both Pis down, each reading also goes straight to the website (`POST https://garden.example.com/api/edge`,
`Bearer EDGE_AUTH`, `{"kind":"probe","probe":"temp_probe_N","temp_c":...}`) until MQTT is back. Nothing is buffered.
Built but **not flashed** yet (the board can't join Wi-Fi: needs `./ota.sh usb`).
`mosquitto_pub -t soil_probes/temp_c6/read -m 1` takes a reading now; logs go to `soil_probes/temp_c6/log`.

## Build and update

`secrets.h` is not in this repo: copy `secrets.h.example` and fill it in.

    ./ota.sh usb                    # flash over USB
    OTA_HOST=<ip> ./ota.sh          # ArduinoOTA over Wi-Fi (host temp-probes-c6)
