/*****************************************************
 * PROJECT : MC608B → ESP32U → MQTT (EMQX) + GitHub OTA
 * VERSION : v4.0 STABLE
 * FEATURES: RS485 Modbus, WiFi, MQTT, JSON, GitHub OTA,
 *           Remote Restart & Update via MQTT
 * CHANGELOG v4.0:
 *   - [FIX] WiFi reconnect non-blocking
 *   - [FIX] MQTT reconnect non-blocking  
 *   - [NEW] GitHub OTA auto-update (cek setiap 1 jam)
 *   - [NEW] MQTT command: restart, update, versi
 *   - [NEW] NAN validation sebelum publish
 *****************************************************/

#include <ModbusMaster.h>
#include <WiFi.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <HTTPUpdate.h>

// ==================== KONFIGURASI DEVICE ====================
// Ganti angka ini per device jika punya lebih dari 1 MC608B
const int DEVICE_NUMBER = 1;

// Versi Firmware (Ubah setiap compile baru)
const int currentVersion = 1;

// ==================== KONFIGURASI GITHUB OTA ====================
// Ganti dengan repo GitHub Anda!
const String repoRaw     = "https://raw.githubusercontent.com/daeng3/LX-MC608B/refs/heads/main/";
const String firmwareURL = repoRaw + "lexion-mc608b.ino.bin";
const String versionURL  = repoRaw + "version.txt";

// ==================== HARDWARE CONFIG ====================
#define LED_POWER  12
#define LED_WIFI   13
#define LED_MQTT   14
#define LED_MODBUS 27
#define RX2_PIN    16
#define TX2_PIN    17
#define DE_RE_PIN  4
#define SLAVE_ID   1
#define BAUDRATE   9600

// ==================== NETWORK CONFIG ====================
const char* ssid        = "ZAFIRA";
const char* password    = "yashira24";
const char* mqtt_server = "103.197.190.235";
const int   mqtt_port   = 1883;

// Topik MQTT (otomatis berdasarkan DEVICE_NUMBER)
String mqtt_topic_data    = "sensor/mc608b-" + String(DEVICE_NUMBER);
String mqtt_topic_command = "levion/cmd/mc608b-" + String(DEVICE_NUMBER);

// ==================== OBJECTS ====================
HardwareSerial ModbusSerial(2);
ModbusMaster node;
WiFiClient espClient;
PubSubClient mqtt(espClient);

bool modbusFloatWordSwap = true;

// ==================== TIMER VARIABLES (Semua Non-Blocking) ====================
unsigned long lastPoll       = 0;
const unsigned long pollInterval = 60000UL;    // Poll Modbus setiap 60 detik

unsigned long lastWiFiRetry  = 0;
const unsigned long wifiRetryInterval = 10000;  // Retry WiFi setiap 10 detik

unsigned long lastMQTTRetry  = 0;
const unsigned long mqttRetryInterval = 5000;   // Retry MQTT setiap 5 detik

unsigned long lastOTACheck   = 0;
const unsigned long otaInterval = 3600000UL;    // Cek OTA setiap 1 jam

// ==================== FLAG COMMANDS ====================
bool flagRestart = false;
bool flagUpdate  = false;

// ==================== MODBUS FUNCTIONS ====================
void preTransmission()  { digitalWrite(DE_RE_PIN, HIGH); delayMicroseconds(2000); }
void postTransmission() { delayMicroseconds(2000); digitalWrite(DE_RE_PIN, LOW); }

bool readFloat(uint16_t reg, float &outVal) {
  uint8_t res = node.readInputRegisters(reg, 2);
  if (res != node.ku8MBSuccess) { outVal = NAN; return false; }
  uint16_t w0 = node.getResponseBuffer(0), w1 = node.getResponseBuffer(1);
  uint32_t raw = modbusFloatWordSwap ? ((uint32_t)w1 << 16) | w0 : ((uint32_t)w0 << 16) | w1;
  memcpy(&outVal, &raw, sizeof(outVal));
  return true;
}

bool readU16(uint16_t reg, uint16_t &val) {
  uint8_t res = node.readInputRegisters(reg, 1);
  if (res != node.ku8MBSuccess) return false;
  val = node.getResponseBuffer(0);
  return true;
}

// ==================== [FIX #1] WiFi Non-Blocking ====================
void wifiConnect() {
  // Sudah connected? Skip.
  if (WiFi.status() == WL_CONNECTED) return;

  // Belum waktunya retry? Skip.
  if (millis() - lastWiFiRetry < wifiRetryInterval) return;
  lastWiFiRetry = millis();

  Serial.print("Connecting WiFi...");
  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid, password);

  // Tunggu maksimal 5 detik saja (bukan 15 detik)
  unsigned long t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 5000) {
    delay(250);
    Serial.print(".");
    digitalWrite(LED_WIFI, !digitalRead(LED_WIFI));
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("\nWiFi Connected! IP: %s\n", WiFi.localIP().toString().c_str());
    digitalWrite(LED_WIFI, HIGH);
  } else {
    Serial.println("\nWiFi Failed, retry later.");
    digitalWrite(LED_WIFI, LOW);
  }
}

// ==================== [FIX #2] MQTT Non-Blocking ====================
void mqttConnect() {
  // Sudah connected? Skip.
  if (mqtt.connected()) return;

  // WiFi belum ready? Skip.
  if (WiFi.status() != WL_CONNECTED) return;

  // Belum waktunya retry? Skip.
  if (millis() - lastMQTTRetry < mqttRetryInterval) return;
  lastMQTTRetry = millis();

  Serial.print("Connecting MQTT...");
  String clientId = "MC608B_" + String(DEVICE_NUMBER);

  if (mqtt.connect(clientId.c_str())) {
    Serial.println(" Connected!");
    digitalWrite(LED_MQTT, HIGH);

    // Subscribe ke topik perintah
    mqtt.subscribe(mqtt_topic_command.c_str());
    Serial.printf("Subscribed to: %s\n", mqtt_topic_command.c_str());

    // Kirim status online
    char statusMsg[100];
    snprintf(statusMsg, sizeof(statusMsg), 
      "{\"status\":\"online\",\"ver\":%d,\"ip\":\"%s\"}", 
      currentVersion, WiFi.localIP().toString().c_str());
    mqtt.publish(mqtt_topic_data.c_str(), statusMsg);
  } else {
    Serial.printf(" Failed rc=%d, retry in %ds\n", mqtt.state(), (int)(mqttRetryInterval / 1000));
    digitalWrite(LED_MQTT, LOW);
  }
}

// ==================== [NEW] MQTT CALLBACK (Remote Commands) ====================
void mqttCallback(char* topic, byte* payload, unsigned int length) {
  String message;
  for (unsigned int i = 0; i < length; i++) message += (char)payload[i];

  Serial.printf("MQTT CMD [%s]: %s\n", topic, message.c_str());
  message.trim();
  message.toLowerCase();

  // 1. Perintah Restart
  if (message == "restart" || message == "reboot") {
    Serial.println("Command: Restart diterima.");
    flagRestart = true;
  }
  // 2. Perintah Force Update
  else if (message == "update") {
    Serial.println("Command: Force Update diterima.");
    flagUpdate = true;
  }
  // 3. Perintah Update via Angka Versi
  else if (message.length() > 0 && isDigit(message[0])) {
    int cmdVer = message.toInt();
    if (cmdVer > currentVersion) {
      Serial.printf("Command: Update ke versi %d diterima.\n", cmdVer);
      flagUpdate = true;
    }
  }
}

// ==================== [NEW] GitHub OTA Functions ====================
void performGitHubUpdate() {
  Serial.println(">>> STARTING GITHUB OTA UPDATE... <<<");
  
  // LED indikator: semua kedip
  digitalWrite(LED_MODBUS, HIGH);
  digitalWrite(LED_MQTT, LOW);

  WiFiClientSecure clientSecure;
  clientSecure.setInsecure();
  clientSecure.setTimeout(12000);

  httpUpdate.onProgress([](int cur, int total) {
    if (total <= 0) return;
    int step = total / 10;
    if (step == 0) step = 1;
    if (cur % step == 0) {
      Serial.printf("OTA Download: %d%%\n", (cur * 100) / total);
    }
    digitalWrite(LED_WIFI, !digitalRead(LED_WIFI));
  });

  httpUpdate.rebootOnUpdate(true);

  t_httpUpdate_return ret = httpUpdate.update(clientSecure, firmwareURL);

  if (ret == HTTP_UPDATE_FAILED) {
    Serial.printf("OTA Failed (%d): %s\n", httpUpdate.getLastError(), httpUpdate.getLastErrorString().c_str());
    flagUpdate = false;
    digitalWrite(LED_MODBUS, LOW);
  }
}

void checkOTAUpdate() {
  if (WiFi.status() != WL_CONNECTED) return;

  Serial.print("[OTA] Checking version... ");
  WiFiClientSecure clientSecure;
  clientSecure.setInsecure();
  HTTPClient http;

  http.begin(clientSecure, versionURL);
  http.addHeader("Cache-Control", "no-cache");

  int httpCode = http.GET();
  if (httpCode == HTTP_CODE_OK) {
    String ver = http.getString();
    ver.trim();
    int serverVer = ver.toInt();
    Serial.printf("Server: %d | Device: %d\n", serverVer, currentVersion);

    if (serverVer > currentVersion) {
      Serial.println("New version found! Triggering update...");
      flagUpdate = true;
    }
  } else {
    Serial.printf("HTTP Error: %d\n", httpCode);
  }
  http.end();
}

// ==================== SETUP ====================
void setup() {
  Serial.begin(115200);

  // Init LED Pins
  pinMode(LED_POWER, OUTPUT);
  pinMode(LED_WIFI, OUTPUT);
  pinMode(LED_MQTT, OUTPUT);
  pinMode(LED_MODBUS, OUTPUT);
  pinMode(DE_RE_PIN, OUTPUT);
  digitalWrite(LED_POWER, HIGH);
  digitalWrite(DE_RE_PIN, LOW);

  // Init Modbus
  ModbusSerial.begin(BAUDRATE, SERIAL_8N1, RX2_PIN, TX2_PIN);
  node.begin(SLAVE_ID, ModbusSerial);
  node.preTransmission(preTransmission);
  node.postTransmission(postTransmission);

  // Init WiFi (blocking saat pertama boot saja)
  Serial.print("Connecting WiFi");
  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid, password);
  unsigned long t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 10000) {
    delay(500); Serial.print(".");
    digitalWrite(LED_WIFI, !digitalRead(LED_WIFI));
  }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("\nWiFi Connected! IP: %s\n", WiFi.localIP().toString().c_str());
    digitalWrite(LED_WIFI, HIGH);
  } else {
    Serial.println("\nWiFi Failed (will retry in loop).");
    digitalWrite(LED_WIFI, LOW);
  }

  // Init MQTT
  mqtt.setServer(mqtt_server, mqtt_port);
  mqtt.setKeepAlive(30);
  mqtt.setBufferSize(1024);
  mqtt.setCallback(mqttCallback);

  Serial.printf("MC608B v4.0 Ready | Device #%d | FW v%d\n", DEVICE_NUMBER, currentVersion);
  Serial.printf("MQTT Data:    %s\n", mqtt_topic_data.c_str());
  Serial.printf("MQTT Command: %s\n", mqtt_topic_command.c_str());
}

// ==================== MAIN LOOP ====================
void loop() {
  // 1. Network Maintenance (Non-Blocking)
  wifiConnect();   // [FIX #1] Skip otomatis jika belum waktunya retry
  mqttConnect();   // [FIX #2] Skip otomatis jika belum waktunya retry
  mqtt.loop();     // Penting untuk terima pesan MQTT

  // 2. Eksekusi Perintah Flag (Prioritas Utama)
  if (flagRestart) {
    Serial.println("Rebooting system...");
    // Flash semua LED sebagai indikator
    for (int i = 0; i < 5; i++) {
      digitalWrite(LED_POWER, LOW); delay(100);
      digitalWrite(LED_POWER, HIGH); delay(100);
    }
    ESP.restart();
  }

  if (flagUpdate) {
    performGitHubUpdate();
    flagUpdate = false;
  }

  // 3. Auto-Check OTA Berkala
  if (millis() - lastOTACheck >= otaInterval) {
    lastOTACheck = millis();
    checkOTAUpdate();
  }

  // 4. Poll Modbus & Kirim MQTT
  if (millis() - lastPoll >= pollInterval) {
    lastPoll = millis();
    digitalWrite(LED_MODBUS, HIGH);

    float velocity, flow_m3s, flow_kgs, total_pos, total_neg;
    float part_pos, part_neg, density, temp_c, percent_fs, fullscale;
    uint16_t yy = 0, mm = 0, dd = 0, hh = 0, mi = 0;

    // Baca semua register dengan tracking error
    int errorCount = 0;
    if (!readFloat(0x0000, velocity))   errorCount++;
    if (!readFloat(0x0002, flow_m3s))   errorCount++;
    if (!readFloat(0x0004, flow_kgs))   errorCount++;
    if (!readFloat(0x0006, total_pos))  errorCount++;
    if (!readFloat(0x0008, total_neg))  errorCount++;
    if (!readFloat(0x0010, part_pos))   errorCount++;
    if (!readFloat(0x0012, part_neg))   errorCount++;
    if (!readFloat(0x0014, density))    errorCount++;
    if (!readFloat(0x0036, percent_fs)) errorCount++;
    if (!readFloat(0x0038, fullscale))  errorCount++;
    if (!readFloat(0x0042, temp_c))     errorCount++;
    readU16(0x0047, yy); readU16(0x0048, mm);
    readU16(0x0049, dd); readU16(0x004A, hh);
    readU16(0x004B, mi);

    // Hitung derived values (hanya jika data valid)
    float flow_m3h     = isnan(flow_m3s)  ? NAN : flow_m3s * 3600.0;
    float total_net_m3 = (isnan(total_pos) || isnan(total_neg)) ? NAN : total_pos - total_neg;
    float total_all_m3 = (isnan(total_pos) || isnan(total_neg)) ? NAN : total_pos + total_neg;

    char timebuf[22];
    snprintf(timebuf, sizeof(timebuf), "20%02u-%02u-%02u %02u:%02u", yy, mm, dd, hh, mi);

    // Build JSON
    StaticJsonDocument<1024> doc;
    doc["device"]     = DEVICE_NUMBER;
    doc["ver"]        = currentVersion;

    // Hanya masukkan value jika bukan NAN
    if (!isnan(velocity))     doc["velocity_ms"]   = velocity;
    if (!isnan(flow_m3s))     doc["flow_m3s"]      = flow_m3s;
    if (!isnan(flow_m3h))     doc["flow_m3h"]      = flow_m3h;
    if (!isnan(density))      doc["density_kgm3"]  = density;
    if (!isnan(temp_c))       doc["temp_c"]        = temp_c;
    if (!isnan(percent_fs))   doc["percent_fs"]    = percent_fs;
    if (!isnan(fullscale))    doc["fullscale_ms"]  = fullscale;
    if (!isnan(total_pos))    doc["total_pos_m3"]  = total_pos;
    if (!isnan(total_neg))    doc["total_neg_m3"]  = total_neg;
    if (!isnan(total_net_m3)) doc["total_net_m3"]  = total_net_m3;
    if (!isnan(total_all_m3)) doc["total_all_m3"]  = total_all_m3;
    if (!isnan(part_pos))     doc["part_pos_m3"]   = part_pos;
    if (!isnan(part_neg))     doc["part_neg_m3"]   = part_neg;
    doc["timestamp_device"]   = timebuf;
    doc["timestamp_ms"]       = millis();
    doc["modbus_errors"]      = errorCount;

    if (WiFi.status() == WL_CONNECTED) {
      doc["ip"] = WiFi.localIP().toString();
    }

    char payload[1024];
    size_t len = serializeJson(doc, payload);

    // Debug Print
    Serial.println("─────────────────────────────");
    Serial.printf("Device #%d | FW v%d\n", DEVICE_NUMBER, currentVersion);
    Serial.printf("Timestamp: %s\n", timebuf);
    Serial.printf("Flow %.3f m3/h | Vel %.3f m/s | Temp %.2f C\n",
                   isnan(flow_m3h) ? 0.0 : flow_m3h,
                   isnan(velocity) ? 0.0 : velocity,
                   isnan(temp_c) ? 0.0 : temp_c);
    Serial.printf("Total +: %.2f  -: %.2f  Net: %.2f  All: %.2f (m3)\n",
                   isnan(total_pos)    ? 0.0 : total_pos,
                   isnan(total_neg)    ? 0.0 : total_neg,
                   isnan(total_net_m3) ? 0.0 : total_net_m3,
                   isnan(total_all_m3) ? 0.0 : total_all_m3);
    if (errorCount > 0) Serial.printf("Modbus Errors: %d/11 registers\n", errorCount);

    // Publish MQTT
    bool ok = false;
    if (mqtt.connected()) {
      ok = mqtt.publish(mqtt_topic_data.c_str(), payload);
      Serial.printf("MQTT %s (%u bytes)\n", ok ? "OK" : "FAIL", len);
    } else {
      Serial.println("MQTT not connected, data not sent.");
    }
    Serial.println("─────────────────────────────");

    // LED feedback
    digitalWrite(LED_MODBUS, LOW);
    if (ok) {
      digitalWrite(LED_MQTT, LOW); delay(50); digitalWrite(LED_MQTT, HIGH);
    }
  }
}
