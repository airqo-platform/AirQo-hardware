/*
  ESP32 over-the-air firmware update from Beacon (beacon-api).

  Every CHECK_EVERY_MS the board asks beacon-api for the latest TRACK_TYPE
  firmware. If that version is meant for this board (its name starts with
  VERSION_PREFIX) and differs from the one running, it downloads the .bin into
  the spare app slot, checks its size and CRC32 against Beacon's record,
  switches slots and restarts. The new version keeps itself only once it
  reaches the network; if it doesn't within VERIFY_WITHIN_MS it restarts, the
  bootloader goes back to the previous version, and that version is not
  installed again (build with -DOTA_SIMULATE_BROKEN to see this happen).

  beacon-api routes used:
    GET /firmware/latest?firmware_type=<type>
    GET /firmware/download?org_token=..&firmware_version=..&file_type=bin

  Wi-Fi is set over USB serial, not compiled in, so firmware uploaded to Beacon
  holds no password. Serial commands (115200 baud, end lines with Enter):
    ssid <network name>   pass <password>   server <url>   token <org token>
    check                 status            forget

  Tested on an ESP32-C3 with the Arduino ESP32 core 3.3. See README.md.
*/
#include <WiFi.h>
#include <HTTPClient.h>
#include <Update.h>
#include <Preferences.h>
#include <esp_ota_ops.h>
#include <esp_rom_crc.h>

#if __has_include("config.h")
#include "config.h"  // your own settings, not committed
#else
#include "config.example.h"
#endif

// The version is a build setting: -DOTA_N=2 builds esp32-ota-sample-2.
#ifndef OTA_N
#define OTA_N 1
#endif
#define OTA_STR2(x) #x
#define OTA_STR(x) OTA_STR2(x)
#define FW_VERSION VERSION_PREFIX OTA_STR(OTA_N)

static const uint32_t CHECK_EVERY_MS = 30UL * 1000UL;
// A new version that hasn't reached the network this long after starting restarts,
// and the bootloader goes back to the previous version.
static const uint32_t VERIFY_WITHIN_MS = 2UL * 60UL * 1000UL;
#ifndef PREFS_NAMESPACE
#define PREFS_NAMESPACE "beacon-ota"
#endif

Preferences prefs;
String ssid, pass, apiBase, orgToken;
String skipVersion;         // installed once and rolled back: not installed again
bool pendingVerify = false;  // this version is new and hasn't reached the network yet
bool checkNow = false;

// The ESP32 core marks new firmware good as soon as it starts unless this returns
// true; then the sketch decides (connectWifi() below). The core calls it from C, so
// it needs C linkage: a plain C++ definition is never called.
extern "C" bool verifyRollbackLater() { return true; }

// Minimal JSON field readers: enough for the flat object /firmware/latest returns.
static String jsonString(const String& body, const char* key) {
  String k = String("\"") + key + "\":";
  int i = body.indexOf(k);
  if (i < 0) return "";
  i += k.length();
  while (i < (int)body.length() && body[i] == ' ') i++;
  if (i >= (int)body.length() || body[i] != '"') return "";
  int end = body.indexOf('"', i + 1);
  return end < 0 ? "" : body.substring(i + 1, end);
}
static long jsonNumber(const String& body, const char* key) {
  String k = String("\"") + key + "\":";
  int i = body.indexOf(k);
  return i < 0 ? -1 : body.substring(i + k.length()).toInt();
}

static String urlEncode(const String& s) {
  static const char* hex = "0123456789ABCDEF";
  String out;
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (isalnum((unsigned char)c) || c == '-' || c == '_' || c == '.' || c == '~') {
      out += c;
    } else {
      out += '%';
      out += hex[(c >> 4) & 0xF];
      out += hex[c & 0xF];
    }
  }
  return out;
}

static void loadSettings() {
  prefs.begin(PREFS_NAMESPACE, true);
  ssid = prefs.getString("ssid", "");
  pass = prefs.getString("pass", "");
  apiBase = prefs.getString("server", DEFAULT_API_BASE);
  orgToken = prefs.getString("token", DEFAULT_ORG_TOKEN);
  skipVersion = prefs.getString("skip", "");
  prefs.end();
}
static void saveSetting(const char* key, const String& value) {
  prefs.begin(PREFS_NAMESPACE, false);
  prefs.putString(key, value);
  prefs.end();
}
static String readSetting(const char* key) {
  prefs.begin(PREFS_NAMESPACE, true);
  String value = prefs.getString(key, "");
  prefs.end();
  return value;
}
static void removeSetting(const char* key) {
  prefs.begin(PREFS_NAMESPACE, false);
  prefs.remove(key);
  prefs.end();
}

// Called once at start: is this a new version still on trial, and did the last one fail?
static void checkBoot() {
  const esp_partition_t* running = esp_ota_get_running_partition();
  esp_ota_img_states_t state;
  pendingVerify = running && esp_ota_get_state_partition(running, &state) == ESP_OK &&
                  state == ESP_OTA_IMG_PENDING_VERIFY;
  String tried = readSetting("trying");
  if (tried.length() && tried != FW_VERSION) {
    // We installed `tried`, but we are running something else: it was rolled back
    skipVersion = tried;
    saveSetting("skip", tried);
    removeSetting("trying");
    Serial.printf("[boot] %s did not reach the network and was rolled back; it won't be installed again\n", tried.c_str());
  }
  if (pendingVerify) Serial.println("[boot] new firmware: it is kept once it reaches the network");
}

static void printStatus() {
  const esp_partition_t* running = esp_ota_get_running_partition();
  Serial.printf("[status] firmware %s in %s | wifi %s (%s) | server %s | following latest %s\n",
                FW_VERSION, running ? running->label : "?",
                ssid.length() ? ssid.c_str() : "<not set>",
                WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString().c_str() : "not connected",
                apiBase.c_str(), TRACK_TYPE);
}

static bool connectWifi() {
#ifdef OTA_SIMULATE_BROKEN
  Serial.println("[wifi] this build simulates broken firmware: not connecting");
  return false;
#endif
  if (WiFi.status() == WL_CONNECTED) return true;
  if (!ssid.length()) {
    Serial.println("[wifi] no network set: type  ssid <name>  then  pass <password>");
    return false;
  }
  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid.c_str(), pass.c_str());
  Serial.printf("[wifi] connecting to %s", ssid.c_str());
  for (int i = 0; i < 40 && WiFi.status() != WL_CONNECTED; i++) { delay(500); Serial.print('.'); }
  Serial.println();
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("[wifi] could not connect (most ESP32 boards only join 2.4 GHz networks)");
    return false;
  }
  Serial.printf("[wifi] connected, ip %s\n", WiFi.localIP().toString().c_str());
  // Only new firmware that reaches the network is kept
  if (pendingVerify && esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
    pendingVerify = false;
    removeSetting("trying");
    Serial.println("[boot] new firmware reached the network: kept, no rollback");
  }
  return true;
}

static void checkForUpdate() {
  HTTPClient http;
  http.begin(apiBase + "/firmware/latest?firmware_type=" + urlEncode(TRACK_TYPE));
  int code = http.GET();
  if (code != 200) {
    Serial.printf("[ota] latest -> HTTP %d %s\n", code, http.getString().c_str());
    http.end();
    return;
  }
  String body = http.getString();
  http.end();

  String version = jsonString(body, "firmware_version");
  long size = jsonNumber(body, "firmware_bin_size");
  String crcText = jsonString(body, "crc32");
  if (!version.startsWith(VERSION_PREFIX)) {
    Serial.printf("[ota] latest %s is %s, not for this board; staying on %s\n", TRACK_TYPE, version.c_str(), FW_VERSION);
    return;
  }
  if (version == FW_VERSION) {
    Serial.printf("[ota] up to date (%s)\n", FW_VERSION);
    return;
  }
  if (version == skipVersion) {
    Serial.printf("[ota] latest %s was rolled back here; staying on %s until a newer version is published\n",
                  version.c_str(), FW_VERSION);
    return;
  }
  Serial.printf("[ota] %s -> %s available (%ld bytes, crc32 %s), downloading\n", FW_VERSION, version.c_str(), size, crcText.c_str());

  http.begin(apiBase + "/firmware/download?org_token=" + urlEncode(orgToken) +
             "&file_type=bin&firmware_version=" + urlEncode(version));
  code = http.GET();
  if (code != 200) {
    Serial.printf("[ota] download -> HTTP %d %s\n", code, http.getString().c_str());
    http.end();
    return;
  }
  int length = http.getSize();
  if (length <= 0 || (size > 0 && length != size)) {
    Serial.printf("[ota] size %d does not match the record (%ld)\n", length, size);
    http.end();
    return;
  }
  if (!Update.begin(length)) {
    Serial.printf("[ota] cannot start: %s\n", Update.errorString());
    http.end();
    return;
  }

  // Stream into the spare app slot, computing CRC32 on the way
  WiFiClient* stream = http.getStreamPtr();
  static uint8_t buf[4096];
  uint32_t crc = 0;
  int written = 0, lastPct = -1;
  unsigned long last = millis();
  while (written < length && millis() - last < 15000) {
    size_t n = stream->available();
    if (!n) { delay(2); continue; }
    n = stream->readBytes(buf, min(n, sizeof(buf)));
    crc = esp_rom_crc32_le(crc, buf, n);
    if (Update.write(buf, n) != n) { Serial.printf("[ota] write failed: %s\n", Update.errorString()); break; }
    written += n;
    last = millis();
    int pct = (int)(100LL * written / length);
    if (pct / 20 != lastPct / 20) { Serial.printf("[ota] %d%%\n", pct); lastPct = pct; }
  }
  http.end();

  // Beacon stores crc32 as 8 lowercase hex digits (zlib.crc32 of the .bin)
  char got[9];
  snprintf(got, sizeof(got), "%08lx", (unsigned long)crc);
  String want = crcText;
  want.toLowerCase();
  if (written != length || (want.length() && want != got)) {
    Serial.printf("[ota] got %d of %d bytes, crc32 %s (want %s): discarding\n", written, length, got, want.c_str());
    Update.abort();
    return;
  }
  if (!Update.end(true)) {
    Serial.printf("[ota] image rejected: %s\n", Update.errorString());
    return;
  }
  saveSetting("trying", version);  // if it never confirms itself, the next start learns it was rolled back
  Serial.printf("[ota] %d bytes, crc32 %s matches. Installed %s, restarting\n", written, got, version.c_str());
  delay(500);
  ESP.restart();
}

static void handleSerial() {
  static String line;
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\r' || c == '\n') {
      line.trim();
      if (!line.length()) continue;
      int sp = line.indexOf(' ');
      String cmd = sp < 0 ? line : line.substring(0, sp);
      String arg = sp < 0 ? "" : line.substring(sp + 1);
      arg.trim();
      if (cmd == "ssid" && arg.length()) { ssid = arg; saveSetting("ssid", arg); WiFi.disconnect(); Serial.printf("[set] network %s\n", arg.c_str()); }
      else if (cmd == "pass") { pass = arg; saveSetting("pass", arg); WiFi.disconnect(); Serial.println("[set] password saved"); checkNow = true; }
      else if (cmd == "server" && arg.length()) { apiBase = arg; saveSetting("server", arg); Serial.printf("[set] server %s\n", arg.c_str()); }
      else if (cmd == "token" && arg.length()) { orgToken = arg; saveSetting("token", arg); Serial.println("[set] token saved"); }
      else if (cmd == "check") checkNow = true;
      else if (cmd == "status") printStatus();
      else if (cmd == "forget") { prefs.begin(PREFS_NAMESPACE, false); prefs.clear(); prefs.end(); loadSettings(); WiFi.disconnect(); Serial.println("[set] settings cleared"); }
      else Serial.println("[?] commands: ssid <name> | pass <password> | server <url> | token <t> | check | status | forget");
      line = "";
    } else if (line.length() < 200) {
      line += c;
    }
  }
}

void setup() {
  Serial.begin(115200);
  delay(1500);  // let the USB serial port come up
  loadSettings();
  Serial.println();
  Serial.println("==============================================");
  Serial.printf(" Beacon OTA sample, firmware %s\n", FW_VERSION);
#if OTA_N > 1
  Serial.println(" Version " OTA_STR(OTA_N) ": downloaded from Beacon and installed over Wi-Fi");
#endif
#ifdef OTA_SIMULATE_BROKEN
  Serial.println(" Built to fail: it never connects, so the board should roll back");
#endif
  Serial.println("==============================================");
  printStatus();
  checkBoot();
}

void loop() {
  static unsigned long lastCheck = 0;
  handleSerial();
  if (pendingVerify && millis() > VERIFY_WITHIN_MS) {
    Serial.println("[boot] new firmware did not reach the network in time: restarting into the previous version");
    delay(200);
    ESP.restart();
  }
  if (checkNow || lastCheck == 0 || millis() - lastCheck >= CHECK_EVERY_MS) {
    checkNow = false;
    lastCheck = millis();
    if (connectWifi()) checkForUpdate();
  }
  delay(20);
}
