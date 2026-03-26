/*
 * WiFi Bridge for Zigbee Hub
 *
 * Receives JSON events from ESP32-C6 hub via UART (Serial1)
 * and calls Home Assistant REST API over WiFi.
 *
 * Wiring:
 *   ESP32 WiFi        ESP32-C6 Hub
 *   RX (GPIO 16) <--- TX (GPIO 21)
 *   GND          ---- GND
 *
 * LED: Built-in or NeoPixel
 *   White  = booting
 *   Blue   = connecting to WiFi
 *   Green  = WiFi connected, ready
 *   Red    = WiFi failed
 *   Flash  = HA API call
 */

#include <WiFi.h>
#include <HTTPClient.h>

/* ─── Config ─── */
#define WIFI_SSID    "Onwords"
#define WIFI_PASS    "nikhil8182"

#define HA_HOST      "http://192.168.0.197:8123"
#define HA_ENTITY    "light.1hrb_mb_relay_light"
#define HA_TOKEN     "eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9.eyJpc3MiOiJmYzczZWY4NzE1MjE0YTllODA3N2ZkZWQwNzllYWMzMiIsImlhdCI6MTc3MzIyMjc4NiwiZXhwIjoyMDg4NTgyNzg2fQ.foseJ3FHPRHfaWTDENuQIYk_XVPOk_lMLD6_IaEDQFE"

/* UART pins to receive from C6 hub */
#define HUB_RX_PIN   16  /* This ESP32's RX ← C6 hub's TX */
#define HUB_TX_PIN   17  /* This ESP32's TX → C6 hub's RX (unused for now) */

/* ─── State ─── */
bool wifi_ok = false;
int toggle_count = 0;
unsigned long last_ha_call = 0;
int ha_latency = 0;

void setup() {
  Serial.begin(115200);   /* USB debug output */
  Serial1.begin(115200, SERIAL_8N1, HUB_RX_PIN, HUB_TX_PIN); /* UART from C6 hub */

  Serial.println("\n=== WiFi Bridge for Zigbee Hub ===");
  Serial.printf("WiFi: %s\n", WIFI_SSID);
  Serial.printf("HA:   %s\n", HA_HOST);
  Serial.printf("UART: RX=%d TX=%d\n", HUB_RX_PIN, HUB_TX_PIN);

  /* Connect to WiFi */
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.print("Connecting to WiFi");

  int attempts = 0;
  while (WiFi.status() != WL_CONNECTED && attempts < 40) {
    delay(500);
    Serial.print(".");
    attempts++;
  }

  if (WiFi.status() == WL_CONNECTED) {
    wifi_ok = true;
    Serial.printf("\nWiFi connected! IP: %s RSSI: %d dBm\n",
                  WiFi.localIP().toString().c_str(), WiFi.RSSI());
  } else {
    Serial.printf("\nWiFi FAILED after %d attempts\n", attempts);
  }
}

/* ─── Call HA REST API ─── */
void ha_call(const char* service) {
  if (!wifi_ok || WiFi.status() != WL_CONNECTED) {
    Serial.println("HA: WiFi not connected, skipping");
    /* Try reconnecting */
    WiFi.reconnect();
    return;
  }

  HTTPClient http;
  String url = String(HA_HOST) + "/api/services/light/" + service;
  String body = "{\"entity_id\":\"" + String(HA_ENTITY) + "\"}";

  http.begin(url);
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Authorization", "Bearer " + String(HA_TOKEN));
  http.setTimeout(5000);

  unsigned long start = millis();
  int code = http.POST(body);
  ha_latency = millis() - start;
  last_ha_call = millis();

  Serial.printf("HA %s -> %d (%d ms)\n", service, code, ha_latency);
  http.end();
}

/* ─── Get HA light state ─── */
String ha_get_state() {
  if (!wifi_ok || WiFi.status() != WL_CONNECTED) return "unknown";

  HTTPClient http;
  String url = String(HA_HOST) + "/api/states/" + String(HA_ENTITY);

  http.begin(url);
  http.addHeader("Authorization", "Bearer " + String(HA_TOKEN));
  http.setTimeout(5000);

  int code = http.GET();
  String state = "unknown";
  if (code == 200) {
    String payload = http.getString();
    /* Simple parse: find "state":"on" or "state":"off" */
    int idx = payload.indexOf("\"state\":\"");
    if (idx >= 0) {
      int start = idx + 9;
      int end = payload.indexOf("\"", start);
      state = payload.substring(start, end);
    }
  }
  http.end();
  return state;
}

/* ─── Process line from C6 hub ─── */
void process_hub_line(String line) {
  if (!line.startsWith("EVT:")) return;

  /* Extract event type */
  int evtStart = line.indexOf("\"event\":\"");
  if (evtStart < 0) return;
  evtStart += 9;
  int evtEnd = line.indexOf("\"", evtStart);
  String event = line.substring(evtStart, evtEnd);

  Serial.printf("[HUB] %s\n", event.c_str());

  if (event == "TOGGLE") {
    toggle_count++;
    Serial.printf("Toggle #%d — calling HA...\n", toggle_count);
    ha_call("toggle");
    String state = ha_get_state();
    Serial.printf("Light is now: %s\n", state.c_str());
  }
  else if (event == "JOINED") {
    Serial.println("Device joined hub network");
  }
  else if (event == "SWITCH_LOST") {
    Serial.println("Switch disconnected from hub");
  }
  else if (event == "SWITCH_RECONNECTED") {
    Serial.println("Switch reconnected to hub");
  }
}

/* ─── WiFi watchdog ─── */
void check_wifi() {
  static unsigned long last_check = 0;
  if (millis() - last_check < 10000) return;
  last_check = millis();

  if (WiFi.status() != WL_CONNECTED) {
    wifi_ok = false;
    Serial.println("WiFi lost, reconnecting...");
    WiFi.reconnect();
    delay(3000);
    if (WiFi.status() == WL_CONNECTED) {
      wifi_ok = true;
      Serial.printf("WiFi reconnected! IP: %s\n", WiFi.localIP().toString().c_str());
    }
  } else {
    wifi_ok = true;
  }
}

/* ─── Status print every 30s ─── */
void print_status() {
  static unsigned long last_status = 0;
  if (millis() - last_status < 30000) return;
  last_status = millis();

  Serial.printf("[STATUS] WiFi:%s IP:%s RSSI:%d Toggles:%d Uptime:%lus Heap:%u\n",
    wifi_ok ? "OK" : "FAIL",
    WiFi.localIP().toString().c_str(),
    WiFi.RSSI(),
    toggle_count,
    millis() / 1000,
    ESP.getFreeHeap());
}

void loop() {
  /* Read lines from C6 hub via UART */
  static String line = "";
  while (Serial1.available()) {
    char c = Serial1.read();
    if (c == '\n') {
      line.trim();
      if (line.length() > 0) {
        process_hub_line(line);
      }
      line = "";
    } else {
      line += c;
      /* Prevent buffer overflow */
      if (line.length() > 2048) {
        line = "";
      }
    }
  }

  check_wifi();
  print_status();
}
