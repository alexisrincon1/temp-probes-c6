// temp_probes_c6.ino - Seeed XIAO ESP32-C6 with up to three DS18B20 temperature probes, one per pin (2026-10-31):
//   D1/GPIO1 = temp probe 5   D3/GPIO21 = temp probe 6   D5/GPIO23 = temp probe 7   (ids temp_probe_5..7)
// Built like the soil board (firmware/soil_probes_c6): Bluetooth first, Wi-Fi only as a fallback, Wi-Fi updates.
//   Every PERIOD_S (5 min) it reads every probe; if any answered, the reading gets a new sequence number. The board
//   advertises the latest reading all the time (mains powered), so a proxy has many chances to hear it.
//   Advert = manufacturer data, company 0xFFFF (test id): FF FF 'T' 'P' 01 first count seq, then `count` little-endian
//     int16 temp*100, 0x8000 = that probe didn't answer. Probe i's id is temp_probe_<first + i>. The garden's ESPHome
//     Bluetooth proxies decode it (esphome/temp_ble.h + nrf_probes.yaml) and publish MQTT soil_probes/<id>/state.
//   Wi-Fi fallback (same design as the soil board): each minute an MQTT heartbeat soil_probes/temp_c6/heartbeat
//   {uptime_s, rssi, ok:[probes read], fallback}. The Pi (garden-data) checks that each probe read here also reached it
//   through a Bluetooth proxy; when one hasn't for a while it sets the retained soil_probes/temp_c6/fallback = ON and
//   this board then ALSO publishes every reading straight to soil_probes/<id>/state (via "temp-c6-wifi") until
//   Bluetooth readings arrive again and the Pi sets it back to OFF. Bluetooth never stops.
//   HTTPS fallback (2026-11-03, same as the soil board): when the MQTT broker 192.168.1.10 hasn't answered for
//   MQTT_DOWN_S, every reading also goes straight to the website (POST /api/edge, Bearer EDGE_AUTH) so it survives both
//   Pis being down; nothing is kept for later. Stops as soon as MQTT is back.
//   soil_probes/temp_c6/read (any payload) = read now, for testing. Logs go to soil_probes/temp_c6/log (Pi mcu-logs).
//   Updates: ./ota.sh (ArduinoOTA, host temp-probes-c6, password-protected) or ./ota.sh usb.
//   Secrets (Wi-Fi, MQTT, OTA_PASSWORD, EDGE_AUTH) come from secrets.h (not in this repo; see secrets.h.example) (same as the soil board).
#include <WiFi.h>
#include <ArduinoOTA.h>
#include <BLEDevice.h>
#include <PubSubClient.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include "secrets.h"
#define MQTT_HOST "192.168.1.10"   // shared address (failover/): garden Pi, or the camera Pi when it is down
#define MQTT_PORT 1883
#define MQTT_DOWN_S 180            // MQTT down this long -> readings also go to the website over HTTPS
#define SITE "https://garden.example.com"
#define BOARD     "temp_c6"               // MQTT soil_probes/<BOARD>/...

#define PERIOD_S  300
#define FIRST_NO  5                       // probe on PINS[0] is temp_probe_5
const uint8_t PINS[] = { D1, D3, D5 };
const int NPROBES = sizeof PINS / sizeof PINS[0];
OneWire *wire[NPROBES];
DallasTemperature *ds[NPROBES];
struct Last { bool ok = false; float c = NAN; } last_[NPROBES];
uint8_t seq;                              // random start (setup), so after a restart proxies never take a new reading for a repeat

void probeId(int i, char *out, size_t n) { snprintf(out, n, "temp_probe_%d", FIRST_NO + i); }

bool readProbe(int i, float &c) {
  for (int attempt = 0; attempt < 2; attempt++) {
    ds[i]->begin();                       // finds a probe plugged in since boot
    if (ds[i]->getDeviceCount() == 0) { delay(50); continue; }
    ds[i]->requestTemperatures();         // 12-bit, ~750 ms
    float t = ds[i]->getTempCByIndex(0);
    if (t != DEVICE_DISCONNECTED_C && t > -55 && t < 125 && t != 85.0f) { c = t; return true; }   // 85.0 = power-on value
    delay(100);
  }
  return false;
}

void advertise() {
  uint8_t m[8 + 2 * NPROBES] = { 0xFF, 0xFF, 'T', 'P', 1, FIRST_NO, (uint8_t)NPROBES, seq };
  for (int i = 0; i < NPROBES; i++) {
    int16_t v = last_[i].ok ? (int16_t)lroundf(last_[i].c * 100) : (int16_t)0x8000;
    m[8 + 2 * i] = v & 0xFF; m[9 + 2 * i] = (uint16_t)v >> 8;
  }
  BLEAdvertisementData d;
  d.setFlags(0x06);
  d.setManufacturerData(String((const char *)m, sizeof m));
  BLEAdvertising *adv = BLEDevice::getAdvertising();
  adv->stop();
  adv->setAdvertisementData(d);
  adv->start();
}

WiFiClient net;
PubSubClient mqtt(net);
bool fallback = false;   // the Pi's soil_probes/temp_c6/fallback: also send readings over Wi-Fi
bool readNow = false;    // soil_probes/temp_c6/read

// Log lines go to USB serial and to MQTT soil_probes/temp_c6/log, where the Pi's mcu-logs keeps them (no Mac needed).
// Lines from before MQTT is up (boot, Wi-Fi) wait in a small ring and are sent once it connects.
#define LOG_KEEP 16
String logRing[LOG_KEEP]; int logHead = 0, logCount = 0;
void logLine(const char *fmt, ...) {
  char b[192];
  va_list a; va_start(a, fmt); vsnprintf(b, sizeof b, fmt, a); va_end(a);
  Serial.print(b);
  String line(b); line.trim();
  if (!line.length()) return;
  if (mqtt.connected() && mqtt.publish("soil_probes/" BOARD "/log", line.c_str(), false)) return;
  logRing[(logHead + logCount) % LOG_KEEP] = line;
  if (logCount < LOG_KEEP) logCount++; else logHead = (logHead + 1) % LOG_KEEP;
}
void flushLog() {
  while (logCount && mqtt.connected() && mqtt.publish("soil_probes/" BOARD "/log", ("(earlier) " + logRing[logHead]).c_str(), false)) {
    logHead = (logHead + 1) % LOG_KEEP; logCount--;
  }
}

void onMqtt(char *topic, byte *payload, unsigned int len) {
  if (!strcmp(topic, "soil_probes/" BOARD "/read")) { readNow = true; return; }
  bool on = len == 2 && !memcmp(payload, "ON", 2);
  if (on != fallback) logLine("Wi-Fi fallback %s\n", on ? "ON (Pi isn't getting Bluetooth readings)" : "OFF (Bluetooth only)");
  fallback = on;
}

void ensureMqtt() {
  static unsigned long tried = 0;
  if (mqtt.connected() || WiFi.status() != WL_CONNECTED || (tried && millis() - tried < 30000)) return;
  tried = millis();
  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setBufferSize(512);
  mqtt.setSocketTimeout(3);   // a dead broker mustn't hold things up for long
  mqtt.setCallback(onMqtt);
  if (mqtt.connect("temp-probes-c6", MQTT_USER, MQTT_PASSWORD)) {
    mqtt.subscribe("soil_probes/" BOARD "/fallback", 1); mqtt.subscribe("soil_probes/" BOARD "/read", 0); flushLog();
  } else logLine("MQTT connect failed (%d)\n", mqtt.state());
}

void publishWifi(int i) {   // same fields as the Bluetooth proxies publish
  char j[96], t[48], id[24];
  probeId(i, id, sizeof id);
  snprintf(j, sizeof j, "{\"temp_c\":%.2f,\"rssi\":%d,\"via\":\"temp-c6-wifi\"}", last_[i].c, WiFi.RSSI());
  snprintf(t, sizeof t, "soil_probes/%s/state", id);
  mqtt.publish(t, j, false);
}

// HTTPS fallback: one probe's reading to the website (/api/edge; one D1 already has within 30 s is dropped)
bool postEdge(int i) {
  char j[128], id[24];
  probeId(i, id, sizeof id);
  snprintf(j, sizeof j, "{\"kind\":\"probe\",\"probe\":\"%s\",\"temp_c\":%.2f,\"rssi\":%d}", id, last_[i].c, WiFi.RSSI());
  WiFiClientSecure tls; tls.setInsecure();   // like the soil board and the ESPHome proxies: the Bearer key authenticates
  HTTPClient h;
  h.setTimeout(8000);
  if (!h.begin(tls, SITE "/api/edge")) return false;
  h.addHeader("Authorization", EDGE_AUTH); h.addHeader("Content-Type", "application/json"); h.setUserAgent("temp-probes-c6");
  int code = h.POST(j);
  h.end();
  return code == 200;
}

void heartbeat() {
  char j[256], id[24];
  int n = snprintf(j, sizeof j, "{\"uptime_s\":%lu,\"rssi\":%d,\"fallback\":%s,\"seq\":%u,\"ok\":[", millis() / 1000, WiFi.RSSI(),
                   fallback ? "true" : "false", seq);
  bool first = true;
  for (int i = 0; i < NPROBES; i++) if (last_[i].ok) { probeId(i, id, sizeof id); n += snprintf(j + n, sizeof j - n, "%s\"%s\"", first ? "" : ",", id); first = false; }
  snprintf(j + n, sizeof j - n, "]}");
  mqtt.publish("soil_probes/" BOARD "/heartbeat", j, false);
}

void ensureWifi() {
  static unsigned long tried = 0;
  if (WiFi.status() == WL_CONNECTED || (tried && millis() - tried < 60000)) return;
  if (tried) {
    logLine("Wi-Fi not connected (status %d), trying again\n", (int)WiFi.status());
    int n = WiFi.scanNetworks();
    for (int i = 0; i < n; i++) if (WiFi.SSID(i) == WIFI_SSID)
      logLine("  heard %s ch %d %d dBm auth %d\n", WiFi.BSSIDstr(i).c_str(), WiFi.channel(i), WiFi.RSSI(i), (int)WiFi.encryptionType(i));
    WiFi.scanDelete();
  }
  tried = millis();
  static bool hooked = false;
  if (!hooked) {
    hooked = true;
    WiFi.onEvent([](WiFiEvent_t, WiFiEventInfo_t info) { logLine("Wi-Fi dropped: reason %d\n", info.wifi_sta_disconnected.reason); },
                 ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
  }
  WiFi.mode(WIFI_STA);
  WiFi.setHostname("temp-probes-c6");
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);   // no waiting: Bluetooth keeps going while Wi-Fi connects (or doesn't)
}

void setup() {
  Serial.begin(115200); delay(1500);
  seq = esp_random();
  logLine("boot: reset reason %d (1 power-on, 3 software, 4 panic, 5-7 watchdog, 9 brownout)\n", (int)esp_reset_reason());
  for (int i = 0; i < NPROBES; i++) {
    pinMode(PINS[i], INPUT_PULLUP);       // weak internal pull-up; a 4.7k to 3V3 on each data line is still best
    wire[i] = new OneWire(PINS[i]);
    ds[i] = new DallasTemperature(wire[i]);
  }
  BLEDevice::init("temp-probes-c6");
  BLEAdvertising *adv = BLEDevice::getAdvertising();
  adv->setMinInterval(0xA0); adv->setMaxInterval(0xB0);   // ~100 ms
  logLine("\n# temp probes C6: D1/D3/D5 = temp_probe_%d..%d -> Bluetooth adverts from %s\n", FIRST_NO, FIRST_NO + NPROBES - 1,
          BLEDevice::getAddress().toString().c_str());
  ensureWifi();
}

void loop() {
  static unsigned long lastRead = 0, lastBeat = 0;
  static bool otaUp = false;
  ensureWifi();
  if (!otaUp && WiFi.status() == WL_CONNECTED) {
    logLine("Wi-Fi %s %d dBm (updates, heartbeat, logs)\n", WiFi.localIP().toString().c_str(), WiFi.RSSI());
    ArduinoOTA.setHostname("temp-probes-c6");
    ArduinoOTA.setPassword(OTA_PASSWORD);
    ArduinoOTA.onStart([] { BLEDevice::getAdvertising()->stop(); logLine("OTA update starting\n"); });
    ArduinoOTA.begin();
    otaUp = true;
  }
  ArduinoOTA.handle();
  ensureMqtt();
  mqtt.loop();
  bool fresh = false;
  if (readNow || !lastRead || millis() - lastRead >= PERIOD_S * 1000UL) {
    readNow = false;
    lastRead = millis();
    bool any = false;
    char id[24];
    for (int i = 0; i < NPROBES; i++) {
      probeId(i, id, sizeof id);
      float c;
      last_[i].ok = readProbe(i, c);
      if (!last_[i].ok) { logLine("%s (D%d): no probe\n", id, 2 * i + 1); continue; }
      last_[i].c = c; any = true;
      logLine("%s (D%d): %.2f C / %.1f F\n", id, 2 * i + 1, c, c * 1.8 + 32);
    }
    if (any) seq++;
    advertise();                          // a no-probe advert too, so proxies still see the board
    fresh = any;
  }
  static unsigned long mqttUp = 0;   // last time MQTT was seen connected (0 = never since boot)
  static bool viaHttps = false;
  if (mqtt.connected()) mqttUp = millis();
  bool down = !mqtt.connected() && millis() - mqttUp >= MQTT_DOWN_S * 1000UL;
  if (down != viaHttps) logLine("HTTPS fallback %s\n", down ? "ON (no MQTT for 3 min: readings go straight to the website)" : "OFF (MQTT is back)");
  viaHttps = down;
  if (fresh && down && WiFi.status() == WL_CONNECTED) {
    int sent = 0, tried = 0;
    for (int i = 0; i < NPROBES; i++) if (last_[i].ok) {
      tried++;
      if (!postEdge(i)) break;   // website (or the internet) not answering: don't hold things up with the rest
      sent++;
    }
    if (sent < tried) logLine("HTTPS fallback: sent %d of %d readings\n", sent, tried);
  }
  if (mqtt.connected() && (fresh || !lastBeat || millis() - lastBeat >= 60000UL)) {
    lastBeat = millis();
    heartbeat();
    if (fresh && fallback) for (int i = 0; i < NPROBES; i++) if (last_[i].ok) publishWifi(i);
  }
  delay(20);
}
