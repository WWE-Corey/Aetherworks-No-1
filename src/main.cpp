// Aetherworks No. 1: ESP32-S3 + GC9A01A + AHTx0 + BMP280
// Smartwatch-style UI for GC9A01 1.28" + ESP32-S3
// Central clock/date, an outer minute-progress ring, and three color-coded
// gauges (temperature, humidity, calibrated barometric pressure), plus a
// 4-LED ring that ticks off 15s quarters of the minute. Wi-Fi, time zone,
// and pressure-calibration ZIP code are all configured over a self-hosted
// captive portal (see startProvisioningAP()/handleSave()) rather than
// hardcoded, so the device ships with no network/location baked in.

#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include "time.h"
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_GC9A01A.h>
#include <Adafruit_AHTX0.h>
#include <Adafruit_BMP280.h>

// ===== Pins (match your wiring) =====
#define TFT_CS   12
#define TFT_DC   11
#define TFT_RST  10
#define TFT_MOSI 9
#define TFT_SCLK 8
#define TFT_BL   13

#define I2C_SDA 7
#define I2C_SCL 6

// ===== LED Pins =====
#define LED1 5
#define LED2 4
#define LED3 3
#define LED4 2

// ===== Colors =====
#define COLOR_BG        0x0000
#define COLOR_TEXT      0xFFFF
#define COLOR_ACCENT    0xFEA0
#define COLOR_RING_TEMP 0x07E0
#define COLOR_RING_HUM  0x5D9B
#define COLOR_RING_ALT  0xC618

// ===== Objects =====
Adafruit_GC9A01A tft(TFT_CS, TFT_DC, TFT_MOSI, TFT_SCLK, TFT_RST);
Adafruit_AHTX0 aht;
Adafruit_BMP280 bmp;

// ===== WiFi / NTP =====
const char* ntpServer = "pool.ntp.org";
// POSIX TZ string; encodes both UTC offset and DST transition rules so time
// auto-adjusts for DST without any manual intervention. Overridable via the
// setup portal for other timezones. Defaults to Central: the previous
// hardcoded "UTC-5, no DST" scheme matched the wall clock during DST season,
// which lines up with CDT (UTC-5), not EDT (UTC-4).
const char* DEFAULT_TZ = "CST6CDT,M3.2.0,M11.1.0/2";

// ===== WiFi Provisioning (setup AP) =====
const char* AP_PASSWORD = "password";
const unsigned long AP_DURATION_MS = 5UL * 60UL * 1000UL; // 5 minutes
const unsigned long SETUP_SCREEN_DURATION_MS = 60UL * 1000UL; // 1 minute
const byte DNS_PORT = 53;

Preferences prefs;
WebServer server(80);
DNSServer dnsServer;

String sta_ssid;
String sta_password;
String tzString;
String zipCode;
String apSsid;
unsigned long apStartTime = 0;
bool apActive = false;
unsigned long setupScreenStartTime = 0;
bool onSetupScreen = false;
bool timeConfigured = false;
float pressureOffset = 0;
bool pressureCalibrationAttempted = false;

// Sensor calibration offset for the AHTx0's humidity reading, based on a
// calibrated reference meter at the same location: device read 46.9%
// while the reference read 39.0%.
const float HUMIDITY_OFFSET = -7.9;

// ===== Layout =====
const int SCREEN_W = 240;
const int SCREEN_H = 240;
const int CX = SCREEN_W/2;
const int CY = SCREEN_H/2;
const int OUTER_R = 110;
const int SMALL_R = 22;

// ===== Fonts =====
#include <digital_740pt7b.h>
#include <digital_711pt7b.h>

int last_minute = -1;
float lastTemp=0, lastHum=0, lastPressure=0;

bool getEffectiveTime(struct tm& ti);
void updateLEDs();
void readSensors();
void drawFullFace(bool full);
void drawOuterRing(const struct tm& ti);
void drawMiniCircle(int cx, int cy, int r, float value, float vmin, float vmax, const char* unit, uint16_t color);
void drawCentralTime(const struct tm& ti);
void drawDateLine(const struct tm& ti);
void drawProvisioningScreen();
String htmlEscape(const String& s);
void loadWiFiCredentials();
void saveWiFiCredentials(const String& newSsid, const String& newPass, const String& newTz,
                          const String& newZip);
void calibratePressure();
void startProvisioningAP();
void stopProvisioningAP();
void handleRoot();
void handleSave();
String buildHostname();
String buildApSsid();

void setup() {
  Serial.begin(115200);
  delay(200);

  Wire.begin(I2C_SDA, I2C_SCL);
  Serial.println("Init sensors...");
  aht.begin();
  bmp.begin(0x77);

  bmp.setSampling(Adafruit_BMP280::MODE_NORMAL,
                  Adafruit_BMP280::SAMPLING_X2,
                  Adafruit_BMP280::SAMPLING_X16,
                  Adafruit_BMP280::FILTER_X16,
                  Adafruit_BMP280::STANDBY_MS_250);

  // --- TFT ---
  pinMode(TFT_BL, OUTPUT);
  digitalWrite(TFT_BL, HIGH);
  tft.begin();
  tft.setRotation(3);     // <<< Change Screen Rotation Here (0-3)
  tft.fillScreen(COLOR_BG);

  // --- LEDs ---
  pinMode(LED1, OUTPUT);
  pinMode(LED2, OUTPUT);
  pinMode(LED3, OUTPUT);
  pinMode(LED4, OUTPUT);
  digitalWrite(LED1, HIGH);
  digitalWrite(LED2, HIGH);
  digitalWrite(LED3, HIGH);
  digitalWrite(LED4, HIGH);

  // --- WiFi provisioning AP (always on for the first 5 minutes) ---
  loadWiFiCredentials();
  startProvisioningAP();

  // --- Try connecting with previously saved credentials, if any ---
  if (sta_ssid.length() > 0) {
    WiFi.begin(sta_ssid.c_str(), sta_password.c_str());
    unsigned long t0 = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - t0 < 5000) {
      dnsServer.processNextRequest();
      server.handleClient();
      delay(50);
    }
    if (WiFi.status() != WL_CONNECTED) {
      // Explicitly cancel the connection attempt rather than just moving
      // on -- AP+STA share one radio, and if we don't stop it, the driver
      // keeps scanning/retrying for this network in the background
      // regardless of how long we personally waited here. That lingering
      // scan was found to disrupt the AP's ability to reliably serve
      // other clients trying to join for setup, especially for a
      // saved network that's out of range or on an unreachable channel.
      WiFi.disconnect();
    }
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("Connected at boot, skipping setup screen");
    readSensors();
    drawFullFace(true);
  } else {
    Serial.println("Not connected at boot, showing setup screen");
    drawProvisioningScreen();
    onSetupScreen = true;
    setupScreenStartTime = millis();
  }
}

void loop() {
  if (apActive) {
    dnsServer.processNextRequest();
    server.handleClient();
    if (millis() - apStartTime > AP_DURATION_MS) {
      stopProvisioningAP();
    }
  }

  if (onSetupScreen && millis() - setupScreenStartTime > SETUP_SCREEN_DURATION_MS) {
    onSetupScreen = false;
    readSensors();
    drawFullFace(true);
  }

  static unsigned long lastReconnectAttempt = 0;
  const unsigned long RECONNECT_INTERVAL_MS = 30UL * 1000UL;
  // Skip background STA reconnect attempts while the provisioning AP is
  // active. The AP itself is only up for 5 minutes at a time, so it's a
  // short window to defer reconnection for.
  if (!apActive && sta_ssid.length() > 0 && WiFi.status() != WL_CONNECTED &&
      millis() - lastReconnectAttempt > RECONNECT_INTERVAL_MS) {
    lastReconnectAttempt = millis();
    Serial.printf("Retrying Wi-Fi connection... (last status: %d)\n", WiFi.status());
    WiFi.begin(sta_ssid.c_str(), sta_password.c_str());
  }

  if (!timeConfigured && WiFi.status() == WL_CONNECTED) {
    configTzTime(tzString.c_str(), ntpServer);
    timeConfigured = true;
  }

  if (!pressureCalibrationAttempted && WiFi.status() == WL_CONNECTED) {
    pressureCalibrationAttempted = true;
    calibratePressure();
  }

  struct tm ti;
  getEffectiveTime(ti);

  if (ti.tm_min != last_minute) {
    bool needsFullClear = onSetupScreen;
    onSetupScreen = false;
    readSensors();
    drawFullFace(needsFullClear);
    last_minute = ti.tm_min;
  }

  updateLEDs();  // <<< Update the LED each loop.
  delay(200);
}

// ====== WIFI PROVISIONING ======
String buildHostname() {
  uint8_t mac[6];
  WiFi.macAddress(mac);
  char buf[32];
  snprintf(buf, sizeof(buf), "AetherworksNo1-%02X%02X%02X", mac[3], mac[4], mac[5]);
  return String(buf);
}

String buildApSsid() {
  uint8_t mac[6];
  WiFi.macAddress(mac);
  char buf[32];
  snprintf(buf, sizeof(buf), "AP-AetherworksNo1-%02X%02X%02X", mac[3], mac[4], mac[5]);
  return String(buf);
}

String htmlEscape(const String& s) {
  String out;
  out.reserve(s.length());
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    switch (c) {
      case '&':  out += "&amp;";  break;
      case '<':  out += "&lt;";   break;
      case '>':  out += "&gt;";   break;
      case '"':  out += "&quot;"; break;
      default:   out += c;
    }
  }
  return out;
}

void loadWiFiCredentials() {
  prefs.begin("wifi", true);
  sta_ssid = prefs.getString("ssid", "");
  sta_password = prefs.getString("pass", "");
  tzString = prefs.getString("tz", DEFAULT_TZ);
  zipCode = prefs.getString("zip", "");
  prefs.end();
}

void saveWiFiCredentials(const String& newSsid, const String& newPass, const String& newTz,
                          const String& newZip) {
  prefs.begin("wifi", false);
  prefs.putString("ssid", newSsid);
  prefs.putString("pass", newPass);
  prefs.putString("tz", newTz);
  prefs.putString("zip", newZip);
  prefs.end();
}

const char* NWS_USER_AGENT = "AetherworksNo1/1.0 (weather station device)";

// Reads a single byte from client, retrying through transient
// zero-availability rather than giving up immediately. This matters because
// WiFiClientSecure's available() can transiently under-report during a
// large HTTPS download (decrypted data arrives in TLS-record-sized bursts,
// not continuously) -- confirmed to silently truncate both a naive manual
// read loop AND HTTPClient's own writeToStream() against this endpoint,
// since neither retries on a single zero-availability check.
int readByteWithRetry(WiFiClient* client, unsigned long deadlineMs) {
  while (millis() < deadlineMs) {
    if (client->available() > 0) {
      int c = client->read();
      if (c >= 0) return c;
    } else if (!client->connected()) {
      return -1;
    }
    delay(2);
  }
  return -1;
}

// Reads and discards one HTTP chunk-size line (hex digits + optional
// chunk-extension, terminated by CRLF), returning the chunk size in bytes,
// or -1 on error/EOF.
long readChunkSize(WiFiClient* client, unsigned long deadlineMs) {
  String line;
  int c;
  while ((c = readByteWithRetry(client, deadlineMs)) >= 0) {
    if (c == '\n') break;
    if (c != '\r') line += (char)c;
  }
  if (line.length() == 0) return -1;
  int semi = line.indexOf(';');
  if (semi >= 0) line = line.substring(0, semi);
  return strtol(line.c_str(), nullptr, 16);
}

// Scans a chunked-transfer-encoded HTTP response body for the first
// occurrence of fieldPattern (e.g. "\"stationIdentifier\":", no trailing
// quote) and returns the quoted string value that follows, tolerating
// either pretty-printed JSON (space after the colon) or minified JSON (no
// space) -- without ever buffering the whole (potentially 50-100+ KB)
// response. Assumes the response uses chunked transfer-encoding, which is
// what this specific endpoint was confirmed to send.
String scanChunkedStreamForField(WiFiClient* client, const char* fieldPattern, unsigned long timeoutMs) {
  unsigned long deadline = millis() + timeoutMs;
  size_t patternLen = strlen(fieldPattern);
  String window;
  window.reserve(patternLen + 4);
  enum { SEARCHING, SKIP_WS, CAPTURING } state = SEARCHING;
  String value;

  while (millis() < deadline) {
    long chunkSize = readChunkSize(client, deadline);
    if (chunkSize <= 0) break; // 0 = final chunk, -1 = error/EOF

    for (long i = 0; i < chunkSize; i++) {
      int c = readByteWithRetry(client, deadline);
      if (c < 0) return String();
      switch (state) {
        case SEARCHING:
          window += (char)c;
          if (window.length() > patternLen) window.remove(0, window.length() - patternLen);
          if (window.length() == patternLen && window == fieldPattern) {
            state = SKIP_WS;
          }
          break;
        case SKIP_WS:
          if (c == ' ') break;
          if (c == '"') { state = CAPTURING; break; }
          // Not the quote we expected -- abandon this match and keep
          // searching from scratch.
          state = SEARCHING;
          window = "";
          break;
        case CAPTURING:
          if (c == '"') return value;
          value += (char)c;
          break;
      }
    }
    // Consume the trailing CRLF that follows each chunk's data.
    readByteWithRetry(client, deadline);
    readByteWithRetry(client, deadline);
  }
  return String();
}

// Fetches the current sea-level-adjusted pressure for zipCode from the
// National Weather Service (free, no API key) and computes a fixed additive
// offset against our own raw sensor reading at this moment, applied to all
// subsequent readings. This is a one-shot calibration (per the "once at
// boot" design), not a live feed -- it corrects for sensor bias and converts
// our station-level reading to the sea-level-referenced value people expect
// from a "barometric pressure" readout, but won't track weather changes
// after boot. Chains three free HTTPS APIs since NWS doesn't accept ZIP
// codes directly: zippopotam.us (ZIP -> lat/lon), then weather.gov twice
// (lat/lon -> nearest station -> that station's latest observation).
void calibratePressure() {
  if (zipCode.length() == 0) {
    Serial.println("Pressure calibration skipped: no ZIP configured");
    return;
  }
  if (WiFi.status() != WL_CONNECTED) return;

  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;

  // Step 1: ZIP -> lat/lon
  if (!http.begin(client, "https://api.zippopotam.us/us/" + zipCode)) {
    Serial.println("Pressure calibration: geocode HTTP begin failed");
    return;
  }
  int code = http.GET();
  if (code != 200) {
    Serial.printf("Pressure calibration: geocode failed, code=%d\n", code);
    http.end();
    return;
  }
  JsonDocument geoDoc;
  DeserializationError geoErr = deserializeJson(geoDoc, http.getString());
  http.end();
  if (geoErr || !geoDoc["places"][0]["latitude"].is<const char*>()) {
    Serial.printf("Pressure calibration: geocode parse failed: %s\n", geoErr.c_str());
    return;
  }
  String lat = geoDoc["places"][0]["latitude"].as<String>();
  String lon = geoDoc["places"][0]["longitude"].as<String>();

  // Step 2: lat/lon -> observation station list URL
  http.begin(client, "https://api.weather.gov/points/" + lat + "," + lon);
  http.addHeader("User-Agent", NWS_USER_AGENT);
  code = http.GET();
  if (code != 200) {
    Serial.printf("Pressure calibration: NWS points lookup failed, code=%d\n", code);
    http.end();
    return;
  }
  JsonDocument pointsDoc;
  DeserializationError pointsErr = deserializeJson(pointsDoc, http.getString());
  http.end();
  if (pointsErr || !pointsDoc["properties"]["observationStations"].is<const char*>()) {
    Serial.printf("Pressure calibration: NWS points parse failed: %s\n", pointsErr.c_str());
    return;
  }
  String stationsUrl = pointsDoc["properties"]["observationStations"].as<String>();

  // Step 3: station list -> nearest station ID. This response can be 50-100+
  // KB (many nearby stations, each with full GeoJSON geometry) -- too large
  // to safely buffer or parse into a tree on this device's RAM (confirmed:
  // a full buffered parse failed with IncompleteInput on a 65KB response).
  // NWS orders the list nearest-first, so scan for the first
  // "stationIdentifier" field instead, using our own chunk-aware reader
  // (confirmed the response is chunked-encoded, and confirmed both a naive
  // manual read loop AND HTTPClient's own writeToStream() silently truncate
  // on this endpoint due to transient zero-availability on the TLS stream).
  http.begin(client, stationsUrl);
  http.addHeader("User-Agent", NWS_USER_AGENT);
  code = http.GET();
  if (code != 200) {
    Serial.printf("Pressure calibration: NWS stations lookup failed, code=%d\n", code);
    http.end();
    return;
  }
  String stationId = scanChunkedStreamForField(http.getStreamPtr(), "\"stationIdentifier\":", 15000);
  // We typically return from scanChunkedStreamForField() as soon as it finds
  // a match, leaving most of this (50-100+ KB) response still unread on the
  // connection. Force it closed rather than letting http.end() try to
  // gracefully finish it -- otherwise the leftover buffered data corrupts
  // the next request if the connection/client gets reused.
  client.stop();
  http.end();
  if (stationId.length() == 0) {
    Serial.println("Pressure calibration: station identifier not found in stream");
    return;
  }
  Serial.print("Pressure calibration: nearest station: ");
  Serial.println(stationId);

  // Step 4: latest observation from that station. Uses a fresh client
  // rather than reusing the one above, to avoid any risk of leftover
  // connection/TLS-session state from the large step 3 response.
  WiFiClientSecure client2;
  client2.setInsecure();
  http.begin(client2, "https://api.weather.gov/stations/" + stationId + "/observations/latest");
  http.addHeader("User-Agent", NWS_USER_AGENT);
  code = http.GET();
  if (code != 200) {
    Serial.printf("Pressure calibration: NWS observation fetch failed, code=%d\n", code);
    http.end();
    return;
  }
  JsonDocument obsDoc;
  DeserializationError obsErr = deserializeJson(obsDoc, http.getString());
  http.end();
  if (obsErr) {
    Serial.printf("Pressure calibration: NWS observation parse failed: %s\n", obsErr.c_str());
    return;
  }

  float apiPressurePa = NAN;
  if (obsDoc["properties"]["seaLevelPressure"]["value"].is<float>()) {
    apiPressurePa = obsDoc["properties"]["seaLevelPressure"]["value"].as<float>();
  } else if (obsDoc["properties"]["barometricPressure"]["value"].is<float>()) {
    apiPressurePa = obsDoc["properties"]["barometricPressure"]["value"].as<float>();
  }
  if (isnan(apiPressurePa)) {
    Serial.println("Pressure calibration: no pressure value in observation");
    return;
  }

  float apiPressure = apiPressurePa / 100.0F; // Pa -> hPa/mb
  float rawPressure = bmp.readPressure() / 100.0F;
  pressureOffset = apiPressure - rawPressure;
  Serial.printf("Pressure calibrated: NWS=%.1f raw=%.1f offset=%.1f (station %s)\n",
                 apiPressure, rawPressure, pressureOffset, stationId.c_str());
}

void handleRoot() {
  String html =
    "<!DOCTYPE html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>Aetherworks No.1 Setup</title>"
    "<style>body{font-family:sans-serif;max-width:360px;margin:40px auto;padding:0 16px;}"
    "input,select{width:100%;padding:8px;margin:6px 0 16px;box-sizing:border-box;}"
    "button{width:100%;padding:10px;background:#0af;color:#fff;border:0;border-radius:4px;font-size:16px;}"
    "</style></head><body>"
    "<h2>Wi-Fi Setup</h2>"
    "<form method='POST' action='/save'>"
    "<label>Network Name (SSID)</label>"
    "<input name='ssid' maxlength='32' required>"
    "<label>Password</label>"
    "<input name='password' type='password' maxlength='64'>"
    "<label>Time Zone</label>"
    "<select name='tz' required>"
    "<option value='' disabled selected>Please select your time zone</option>"
    "<option value='EST5EDT,M3.2.0,M11.1.0/2'>Eastern (US &amp; Canada)</option>"
    "<option value='CST6CDT,M3.2.0,M11.1.0/2'>Central (US &amp; Canada)</option>"
    "<option value='MST7MDT,M3.2.0,M11.1.0/2'>Mountain (US &amp; Canada)</option>"
    "<option value='MST7'>Arizona (no DST)</option>"
    "<option value='PST8PDT,M3.2.0,M11.1.0/2'>Pacific (US &amp; Canada)</option>"
    "<option value='AKST9AKDT,M3.2.0,M11.1.0/2'>Alaska</option>"
    "<option value='HST10'>Hawaii (no DST)</option>"
    "<option value='UTC0'>UTC</option>"
    "</select>"
    "<label>Or enter a custom POSIX TZ string (optional, overrides selection above)</label>"
    "<input name='customtz' maxlength='48' placeholder='e.g. CET-1CEST,M3.5.0,M10.5.0/3'>"
    "<label>ZIP Code (optional, improves barometric pressure accuracy)</label>"
    "<input name='zip' maxlength='10' placeholder='e.g. 90210'>"
    "<button type='submit'>Save &amp; Connect</button>"
    "</form></body></html>";
  server.send(200, "text/html", html);
}

void handleSave() {
  if (!server.hasArg("ssid") || server.arg("ssid").length() == 0) {
    server.send(400, "text/plain", "SSID is required");
    return;
  }
  sta_ssid = server.arg("ssid");
  sta_password = server.arg("password");

  String customTz = server.hasArg("customtz") ? server.arg("customtz") : "";
  if (customTz.length() > 0) {
    tzString = customTz;
  } else if (server.hasArg("tz") && server.arg("tz").length() > 0) {
    tzString = server.arg("tz");
  }

  zipCode = server.hasArg("zip") ? server.arg("zip") : "";

  saveWiFiCredentials(sta_ssid, sta_password, tzString, zipCode);
  configTzTime(tzString.c_str(), ntpServer);
  timeConfigured = true;
  pressureCalibrationAttempted = false;

  String html =
    "<!DOCTYPE html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'></head>"
    "<body style='font-family:sans-serif;max-width:360px;margin:40px auto;padding:0 16px;'>"
    "<h3>Saved</h3><p>Attempting to connect to \"" + htmlEscape(sta_ssid) + "\". You can close this page.</p>"
    "</body></html>";
  server.send(200, "text/html", html);

  WiFi.begin(sta_ssid.c_str(), sta_password.c_str());
}

void startProvisioningAP() {
  WiFi.mode(WIFI_AP_STA);
  delay(100);
  WiFi.setTxPower(WIFI_POWER_19_5dBm); // max transmit power; one radio shared by AP + STA
  WiFi.setAutoReconnect(true);
  WiFi.setHostname(buildHostname().c_str());
  apSsid = buildApSsid();

  // Channel 11 instead of the default 1 -- 1 is one of the most commonly
  // used 2.4GHz channels and tends to be congested in dense environments;
  // 11 is one of the other non-overlapping channels and may see less
  // interference. max_connection raised from the default of 4 to 8 to
  // give the DHCP pool more headroom for multiple devices trying to join.
  // Deliberately not calling softAPConfig() -- it would just set the same
  // 192.168.4.1 IP/gateway/subnet that's already the ESP32 default, and
  // doing so turned out to disrupt the DNS/HTTP servers' ability to bind
  // properly.
  bool apOk = WiFi.softAP(apSsid.c_str(), AP_PASSWORD, 11, 0, 8);
  dnsServer.start(DNS_PORT, "*", WiFi.softAPIP());

  server.on("/", HTTP_GET, handleRoot);
  server.on("/save", HTTP_POST, handleSave);
  server.onNotFound(handleRoot);
  server.begin();

  apActive = true;
  apStartTime = millis();
  Serial.print("softAP() returned: ");
  Serial.println(apOk ? "true" : "false");
  Serial.print("Provisioning AP started, IP: ");
  Serial.println(WiFi.softAPIP());
}

void stopProvisioningAP() {
  dnsServer.stop();
  server.stop();
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);
  apActive = false;
  Serial.println("Provisioning AP stopped");
}

// Returns the current time in ti, preferring real NTP-synced time. If that's
// not available (Wi-Fi/NTP never succeeded, or the network is currently
// unreachable), falls back to a free-running clock based on time since
// boot, so the watch face, ring, and LEDs all keep working and displaying
// something instead of going blank -- it just won't be the correct time
// until Wi-Fi/NTP recovers. Returns true if the time is real, false if it's
// the fallback.
bool getEffectiveTime(struct tm& ti) {
  if (getLocalTime(&ti)) return true;

  unsigned long elapsedSec = millis() / 1000;
  memset(&ti, 0, sizeof(ti));
  ti.tm_year = 124; // 2024-01-01, arbitrary fixed epoch for the fallback
  ti.tm_mon = 0;
  ti.tm_mday = 1;
  ti.tm_hour = (elapsedSec / 3600) % 24;
  ti.tm_min = (elapsedSec / 60) % 60;
  ti.tm_sec = elapsedSec % 60;
  ti.tm_wday = 1;
  return false;
}

// ====== LED CONTROL ======
// Progress-style display across the 4 LEDs, mirroring the outer ring's
// concept: whichever 15-second quarter of the minute is current blinks,
// already-elapsed quarters stay solid on, and quarters yet to come stay
// off. Resets to just-LED1-blinking at the top of each minute.
void updateLEDs() {
  struct tm ti;
  getEffectiveTime(ti);
  int sec = ti.tm_sec;

  int activeIndex;
  if (sec >= 0 && sec <= 14) activeIndex = 0;
  else if (sec >= 15 && sec <= 29) activeIndex = 1;
  else if (sec >= 30 && sec <= 44) activeIndex = 2;
  else activeIndex = 3;

  static unsigned long lastBlink = 0;
  static bool blinkState = false;
  if (millis() - lastBlink > 500) {
    lastBlink = millis();
    blinkState = !blinkState;
  }

  const int pins[4] = {LED1, LED2, LED3, LED4};
  for (int i = 0; i < 4; i++) {
    if (i < activeIndex) {
      digitalWrite(pins[i], HIGH);       // elapsed quarter: solid on
    } else if (i > activeIndex) {
      digitalWrite(pins[i], LOW);        // upcoming quarter: off
    } else {
      digitalWrite(pins[i], blinkState ? HIGH : LOW); // current quarter: blink
    }
  }
}

// ====== SENSOR READING ======
void readSensors() {
  sensors_event_t hum, temp;
  aht.getEvent(&hum, &temp);
  lastTemp = temp.temperature * 9.0 / 5.0 + 32.0;
  lastHum = constrain(hum.relative_humidity + HUMIDITY_OFFSET, 0.0f, 100.0f);
  lastPressure = bmp.readPressure() / 100.0F + pressureOffset;
  Serial.printf("T=%.1f H=%.1f P=%.1f\n", lastTemp, lastHum, lastPressure);
}

// ====== DISPLAY FUNCTIONS ======
void drawProvisioningScreen() {
  tft.fillScreen(COLOR_BG);
  tft.setFont(&digital_711pt7b);
  tft.setTextColor(COLOR_TEXT, COLOR_BG);

  const char* lines[] = { "WiFi Setup", "Connect to:", apSsid.c_str(), "then open a", "browser page" };
  int16_t x1, y1; uint16_t w, h;
  int y = CY - 60;
  for (int i = 0; i < 5; i++) {
    tft.getTextBounds(lines[i], 0, 0, &x1, &y1, &w, &h);
    tft.setCursor(CX - (int)w / 2, y);
    tft.print(lines[i]);
    y += 28;
  }
}

void drawFullFace(bool full) {
  if (full) {
    tft.fillScreen(COLOR_BG);
  }

  struct tm ti;
  getEffectiveTime(ti);

  drawOuterRing(ti);

  drawMiniCircle(CX - 60, CY - 40, SMALL_R, lastTemp, 14, 122, "°F", COLOR_RING_TEMP);
  drawMiniCircle(CX,      CY - 70, SMALL_R, lastHum, 0, 100, "%", COLOR_RING_HUM);
  drawMiniCircle(CX + 60, CY - 40, SMALL_R, lastPressure, 950, 1050, "mb", COLOR_RING_ALT);

  drawCentralTime(ti);
  drawDateLine(ti);
}

void drawOuterRing(const struct tm& ti) {
  const int OUTER_R = 110;
  const int CX = 120, CY = 120;
  const int THICKNESS = 6;
  const int HALF = THICKNESS / 2;

  // Draws a minute-mark tick: a thick radial line with rounded end/mid
  // caps. Used for both the gold "elapsed minute" overlay and its gray
  // reset -- they must share this exact footprint, since resetting with a
  // thinner shape than the gold tick's filled-circle caps leaves visible
  // gold residue that never gets fully covered, which built up over each
  // hour and looked like the ring wasn't resetting at all.
  auto drawTick = [&](float a, uint16_t color) {
    int x1 = CX + (OUTER_R - HALF) * cos(a);
    int y1 = CY + (OUTER_R - HALF) * sin(a);
    int x2 = CX + (OUTER_R + HALF) * cos(a);
    int y2 = CY + (OUTER_R + HALF) * sin(a);
    int xm = (x1 + x2) / 2;
    int ym = (y1 + y2) / 2;

    tft.drawLine(x1, y1, x2, y2, color);
    for (int t = -HALF; t <= HALF; t++) {
      tft.drawLine(
        CX + (OUTER_R - HALF + t) * cos(a),
        CY + (OUTER_R - HALF + t) * sin(a),
        CX + (OUTER_R + HALF + t) * cos(a),
        CY + (OUTER_R + HALF + t) * sin(a),
        color
      );
    }
    tft.fillCircle(x1, y1, HALF + 1, color);
    tft.fillCircle(x2, y2, HALF + 1, color);
    tft.fillCircle(xm, ym, HALF + 1, color);
  };

  uint16_t bgColor = tft.color565(40, 40, 40);

  for (int i = 0; i < 360; i += 3) {
    float a = (i - 90) * PI / 180.0;
    if (i % 6 == 0) {
      // This position aligns with a minute mark -- reset with the same
      // thick footprint the gold overlay uses, below.
      drawTick(a, bgColor);
    } else {
      // Between minute marks: just a thin decorative line, never touched
      // by gold, so no footprint-matching needed here.
      int x1 = CX + (OUTER_R - HALF) * cos(a);
      int y1 = CY + (OUTER_R - HALF) * sin(a);
      int x2 = CX + (OUTER_R + HALF) * cos(a);
      int y2 = CY + (OUTER_R + HALF) * sin(a);
      tft.drawLine(x1, y1, x2, y2, bgColor);
    }
  }

  for (int m = 0; m < ti.tm_min; m++) {
    float a = (m * 6 - 90) * PI / 180.0;
    drawTick(a, COLOR_ACCENT);
  }
}

void drawMiniCircle(int cx, int cy, int r, float value, float vmin, float vmax, const char* unit, uint16_t color) {
  int newR = r + 6;
  tft.fillCircle(cx, cy, newR, 0x1082);
  tft.drawCircle(cx, cy, newR, color);

  float ratio = (value - vmin) / (vmax - vmin);
  // A NaN reading (e.g. sensor unreadable/not present) propagates through
  // the ratio calculation, and constrain() lets NaN through unchanged since
  // every NaN comparison is false. Casting that NaN to int below is
  // undefined behavior -- confirmed to produce a huge value on this
  // hardware, turning the draw loop into a de facto infinite loop that
  // hangs the whole device. Guard it here instead of relying on constrain().
  if (isnan(ratio)) ratio = 0;
  ratio = constrain(ratio, 0, 1);
  int steps = 50;
  int filled = (int)(ratio * steps);

  for (int i = 0; i <= filled; i++) {
    float a = -90 + (float)i * (360.0 / steps);
    float rad = a * PI / 180.0;
    int x1 = cx + (newR - 7) * cos(rad);
    int y1 = cy + (newR - 7) * sin(rad);
    int x2 = cx + (newR - 2) * cos(rad);
    int y2 = cy + (newR - 2) * sin(rad);
    tft.drawLine(x1, y1, x2, y2, color);
  }

  // "%" fits fine in the single custom font. "F" and "mb" don't -- drawn
  // in the same font as the number, either overhangs this small gauge
  // circle, so those are drawn separately in the smaller built-in font as
  // a suffix instead (also confirmed the custom font has no "°" glyph, so
  // that's dropped rather than silently rendering nothing).
  char numBuf[16];
  const char* suffix = nullptr;
  if (strcmp(unit, "°F") == 0) {
    snprintf(numBuf, sizeof(numBuf), "%.0f", value);
    suffix = "F";
  } else if (strcmp(unit, "%") == 0) {
    snprintf(numBuf, sizeof(numBuf), "%.0f%%", value);
  } else {
    snprintf(numBuf, sizeof(numBuf), "%.0f", value);
    suffix = "mb";
  }

  tft.setFont(&digital_711pt7b);
  int16_t x1, y1; uint16_t w, h;
  tft.getTextBounds(numBuf, 0, 0, &x1, &y1, &w, &h);

  if (suffix) {
    tft.setFont(NULL);
    tft.setTextSize(1);
    int16_t ux1, uy1; uint16_t uw, uh;
    tft.getTextBounds(suffix, 0, 0, &ux1, &uy1, &uw, &uh);

    int totalW = w + 2 + uw;
    int startX = cx - totalW / 2;

    tft.setFont(&digital_711pt7b);
    tft.setTextColor(COLOR_TEXT, 0x1082);
    tft.setCursor(startX, cy + h / 3);
    tft.print(numBuf);

    tft.setFont(NULL);
    tft.setTextSize(1);
    tft.setTextColor(COLOR_TEXT, 0x1082);
    tft.setCursor(startX + w + 2, cy + h / 3);
    tft.print(suffix);
  } else {
    tft.setTextColor(COLOR_TEXT, 0x1082);
    tft.setCursor(cx - w / 2, cy + h / 3);
    tft.print(numBuf);
  }
}

void drawCentralTime(const struct tm& ti) {
  tft.setFont(&digital_740pt7b);

  // Clear a fixed box sized to the widest possible "HH:MM" render before
  // drawing, since the actual string's width can vary slightly between
  // digits (the font isn't perfectly monospaced), and letting each draw
  // clear only its own bounding box left ghost pixels from the previous
  // frame peeking out around the edges.
  int16_t rx, ry; uint16_t rw, rh;
  tft.getTextBounds("88:88", 0, 0, &rx, &ry, &rw, &rh);
  tft.fillRect(CX - (int)rw / 2 + rx - 2, CY + 42 + ry - 2, rw + 4, rh + 4, COLOR_BG);

  char buf[8];
  snprintf(buf, sizeof(buf), "%02d:%02d", ti.tm_hour, ti.tm_min);

  int16_t x1, y1; uint16_t w, h;
  tft.getTextBounds(buf, 0, 0, &x1, &y1, &w, &h);
  tft.setTextColor(COLOR_TEXT, COLOR_BG);
  tft.setCursor(CX - w/2, CY + 42);
  tft.print(buf);
}

void drawDateLine(const struct tm& ti) {
  const char *wdays[] = {"SUN","MON","TUE","WED","THU","FRI","SAT"};

  tft.setFont(&digital_711pt7b);

  // Same fixed-box-clear approach as drawCentralTime(), sized to the widest
  // possible date string, to avoid ghosting between redraws.
  int16_t rx, ry; uint16_t rw, rh;
  tft.getTextBounds("WED  88/88/8888", 0, 0, &rx, &ry, &rw, &rh);
  tft.fillRect(CX - (int)rw / 2 + rx - 2, CY + 70 + ry - 2, rw + 4, rh + 4, COLOR_BG);

  char dstr[32];
  snprintf(dstr, sizeof(dstr), "%s  %02d/%02d/%04d", wdays[ti.tm_wday], ti.tm_mon+1, ti.tm_mday, ti.tm_year+1900);

  int16_t x1,y1; uint16_t w,h;
  tft.getTextBounds(dstr, 0,0,&x1,&y1,&w,&h);
  tft.setTextColor(COLOR_ACCENT, COLOR_BG);
  tft.setCursor(CX - w/2, CY + 70);
  tft.print(dstr);
}