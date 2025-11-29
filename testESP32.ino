#include <WiFi.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <time.h>

// ================= WIFI CONFIG =================
const char* WIFI_SSID = "Xiaomi_96AE";
const char* WIFI_PASS = "12341234";

// ================= MQTT CONFIG =================
// IP broker MQTT (máy chạy Mosquitto + backend)
const char* MQTT_SERVER   = "192.168.31.42";  // ĐỂ Y NGUYÊN nếu PC là IP này
const uint16_t MQTT_PORT  = 1884;

// Device ID phải trùng với backend (scripts/setup.js tạo ESP32_001)
const char* DEVICE_ID = "ESP32_001";

WiFiClient espClient;
PubSubClient mqttClient(espClient);

// ================= NTP CONFIG =================
const char* NTP_SERVER     = "pool.ntp.org";
const long  GMT_OFFSET_SEC = 7 * 3600;  // GMT+7
const int   DAYLIGHT_OFFSET_SEC = 0;

// ================= TOPICS (THEO BACKEND MỚI) =================
String TOPIC_TELEMETRY;  // agrosense/ESP32_001/telemetry
String TOPIC_PUMP_CMD;   // agrosense/ESP32_001/cmd

// ================= PIN CONFIG =================
// Analog
const int PIN_PH_SENSOR   = 35;   // pH trên D35
const int PIN_TURB_SENSOR = 34;   // Turbidity trên D34
const int PIN_ONEWIRE     = 4;    // DS18B20 trên D4

// I2C LCD 1602: SDA=21, SCL=22 (mặc định ESP32)
const int PIN_I2C_SDA     = 21;
const int PIN_I2C_SCL     = 22;

// Relay bơm
const int PIN_RELAY_PUMP  = 23;   // Relay điều khiển bơm trên D23
const bool RELAY_ON_LEVEL  = HIGH;  // HIGH = bật
const bool RELAY_OFF_LEVEL = LOW;   // LOW  = tắt

// ================= LCD 1602 I2C =================
LiquidCrystal_I2C lcd(0x27, 16, 2);

// ================= DS18B20 SETUP =================
OneWire oneWire(PIN_ONEWIRE);
DallasTemperature ds18b20(&oneWire);

// ================= THỜI GIAN GỬI SENSOR =================
unsigned long lastPublishMs = 0;
const unsigned long PUBLISH_INTERVAL_MS = 10000; // 10 giây

// ================= PUMP STATE =================
String currentPumpState = "OFF";
bool pumpOn = false;
unsigned long pumpOffDeadlineMs = 0;  // 0 = không hẹn giờ

// ================== ADC & CALIBRATION CONSTANTS ==================
const float ADC_MAX = 4095.0f;
const float V_REF   = 3.3f;

// ⚠️ 2 thông số dưới cần hiệu chỉnh lại sau khi bạn đo thực tế:
const float PH_VOLT_7 = 2.50f;   // điện áp đo khi pH7
const float PH_VOLT_4 = 3.00f;   // điện áp đo khi pH4

// Từ 2 điểm (V7,7) và (V4,4) suy ra đường thẳng pH = a*V + b
const float PH_SLOPE  = (7.0f - 4.0f) / (PH_VOLT_7 - PH_VOLT_4);  // a
const float PH_OFFSET = 7.0f - PH_SLOPE * PH_VOLT_7;             // b

// ================= NTP: GET UNIX TIME =================
unsigned long getUnixTime() {
  time_t now;
  time(&now);
  if (now < 100000) {
    // NTP chưa sync: dùng millis() thay thế tạm
    return millis() / 1000;
  }
  return (unsigned long)now;
}

// ================== WIFI ==================
void connectWiFi() {
  Serial.print("🔌 Connecting WiFi: ");
  Serial.println(WIFI_SSID);

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);

  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }
  Serial.println();
  Serial.print("✅ WiFi connected, IP: ");
  Serial.println(WiFi.localIP());

  // Cấu hình NTP
  configTime(GMT_OFFSET_SEC, DAYLIGHT_OFFSET_SEC, NTP_SERVER);
}

// ================== PUMP CONTROL ==================
void applyPump(bool on) {
  pumpOn = on;
  currentPumpState = on ? "ON" : "OFF";

  if (on) {
    digitalWrite(PIN_RELAY_PUMP, RELAY_ON_LEVEL);
  } else {
    digitalWrite(PIN_RELAY_PUMP, RELAY_OFF_LEVEL);
  }

  Serial.print("🚰 PUMP -> ");
  Serial.println(on ? "ON" : "OFF");
}

// ================== MQTT CALLBACK ==================
void mqttCallback(char* topic, byte* payload, unsigned int length) {
  String msg;
  for (unsigned int i = 0; i < length; i++) {
    msg += (char)payload[i];
  }

  Serial.print("📩 MQTT [");
  Serial.print(topic);
  Serial.print("] = ");
  Serial.println(msg);

  if (String(topic) == TOPIC_PUMP_CMD) {
    // Backend mới gửi JSON:
    // { "cmd_id": "...", "action": "PUMP_ON"|"PUMP_OFF", "dur_s": 30 }
    StaticJsonDocument<256> doc;
    DeserializationError err = deserializeJson(doc, msg);
    if (err) {
      Serial.print("❌ JSON parse error: ");
      Serial.println(err.c_str());
      return;
    }

    const char* action = doc["action"] | "";
    int dur_s          = doc["dur_s"] | 0;
    const char* cmd_id = doc["cmd_id"] | "";

    Serial.print("[CMD] cmd_id=");
    Serial.print(cmd_id);
    Serial.print(" action=");
    Serial.print(action);
    Serial.print(" dur_s=");
    Serial.println(dur_s);

    String actionStr = String(action);

    if (actionStr == "PUMP_ON") {
      if (dur_s <= 0) dur_s = 30;
      applyPump(true);
      pumpOffDeadlineMs = millis() + (unsigned long)dur_s * 1000;
      Serial.printf("[CMD] Pump ON trong %d giây\n", dur_s);
    } else if (actionStr == "PUMP_OFF") {
      applyPump(false);
      pumpOffDeadlineMs = 0;
      Serial.println("[CMD] Pump OFF ngay");
    } else {
      Serial.println("[CMD] Unknown action, ignore.");
    }
  }
}

// ================== KẾT NỐI MQTT ==================
void connectMQTT() {
  while (!mqttClient.connected()) {
    Serial.print("🔄 Connecting MQTT: ");
    Serial.print(MQTT_SERVER);
    Serial.print(":");
    Serial.println(MQTT_PORT);

    String clientId = String("ESP32_") + DEVICE_ID + "_" + String(random(0xFFFF), HEX);

    if (mqttClient.connect(clientId.c_str())) {
      Serial.println("✅ MQTT connected");
      mqttClient.subscribe(TOPIC_PUMP_CMD.c_str());
      Serial.print("📡 Subscribed: ");
      Serial.println(TOPIC_PUMP_CMD);
    } else {
      Serial.print("❌ MQTT failed, rc=");
      Serial.print(mqttClient.state());
      Serial.println(" -> retry in 2 sec");
      delay(2000);
    }
  }
}

// ================== UTILS: ĐỌC ADC TRUNG BÌNH ==================
float readADC_Avg(int pin, int samples = 20) {
  uint32_t sum = 0;
  for (int i = 0; i < samples; i++) {
    sum += analogRead(pin);
    delay(5);
  }
  return (float)sum / samples;
}

// ================== ĐỌC SENSOR ==================

// pH: dùng đường thẳng hiệu chỉnh từ 2 điểm V7 & V4
float readPH() {
  float adc = readADC_Avg(PIN_PH_SENSOR, 30);
  float voltage = adc * (V_REF / ADC_MAX);

  float phValue = PH_SLOPE * voltage + PH_OFFSET;

  if (phValue < 0)  phValue = 0;
  if (phValue > 14) phValue = 14;

  return phValue;
}

// Turbidity: mapping ADC -> NTU (giữ nguyên logic cũ của bạn)
float readTurbidityNTU() {
  float adc = readADC_Avg(PIN_TURB_SENSOR, 30);

  Serial.print("[DEBUG] TURB adc=");
  Serial.println(adc);

  const float ADC_CLEAR = 3400.0f;  // nước trong
  const float ADC_DIRTY = 800.0f;   // rất đục

  float ntu = 0.0f;

  if (adc >= ADC_CLEAR) {
    ntu = 0.0f;
  } else if (adc <= ADC_DIRTY) {
    ntu = 3000.0f;
  } else {
    ntu = (ADC_CLEAR - adc) * (3000.0f / (ADC_CLEAR - ADC_DIRTY));
  }

  return ntu;
}

// DS18B20 (nhiệt độ °C)
float readWaterTemp() {
  ds18b20.requestTemperatures();
  float t = ds18b20.getTempCByIndex(0);
  return t;
}

// ================== GỬI SENSOR LÊN MQTT ==================
void publishSensorData() {
  float ph          = readPH();
  float turb        = readTurbidityNTU();
  float temp        = readWaterTemp();
  unsigned long ts  = getUnixTime();

  Serial.print("📊 Sensor -> pH=");
  Serial.print(ph, 2);
  Serial.print("  NTU=");
  Serial.print(turb, 1);
  Serial.print("  Temp=");
  Serial.print(temp, 2);
  Serial.println(" C");

  StaticJsonDocument<256> doc;
  doc["ph"]          = ph;
  doc["turbidity"]   = turb;
  doc["temperature"] = temp;           // 🔹 ĐỔI key thành "temperature"
  doc["pump_state"]  = pumpOn;         // 🔹 Backend cần pump_state boolean
  doc["timestamp"]   = ts;             // 🔹 Unix timestamp

  char buffer[256];
  size_t n = serializeJson(doc, buffer);

  bool ok = mqttClient.publish(TOPIC_TELEMETRY.c_str(), buffer, n);
  if (ok) {
    Serial.print("🚀 MQTT publish ");
    Serial.print(TOPIC_TELEMETRY);
    Serial.print(": ");
    Serial.println(buffer);
  } else {
    Serial.println("❌ MQTT publish failed");
  }

  // Cập nhật LCD
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("pH:");
  lcd.print(ph, 2);
  lcd.print(" T:");
  lcd.print(temp, 1);

  lcd.setCursor(0, 1);
  lcd.print("NTU:");
  lcd.print(turb, 0);
  lcd.print(" P:");
  lcd.print(currentPumpState);
}

// ================== SETUP ==================
void setup() {
  Serial.begin(9600);
  delay(1000);

  // Pin Relay
  pinMode(PIN_RELAY_PUMP, OUTPUT);
  applyPump(false); // mặc định tắt bơm

  // DS18B20
  ds18b20.begin();

  // ADC 12-bit
  analogReadResolution(12); // 0..4095

  // LCD I2C
  Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL);
  lcd.init();
  lcd.backlight();
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("Aqua IoT ESP32");
  lcd.setCursor(0, 1);
  lcd.print("Connecting WiFi");

  // WiFi
  connectWiFi();

  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("WiFi OK  IP:");
  lcd.setCursor(0, 1);
  lcd.print(WiFi.localIP().toString());
  delay(1500);

  // Topics theo backend mới
  TOPIC_TELEMETRY = String("agrosense/") + DEVICE_ID + "/telemetry";
  TOPIC_PUMP_CMD  = String("agrosense/") + DEVICE_ID + "/cmd";

  Serial.print("Telemetry topic: ");
  Serial.println(TOPIC_TELEMETRY);
  Serial.print("Command topic:   ");
  Serial.println(TOPIC_PUMP_CMD);

  // MQTT
  mqttClient.setServer(MQTT_SERVER, MQTT_PORT);
  mqttClient.setCallback(mqttCallback);
}

// ================== LOOP ==================
void loop() {
  if (!mqttClient.connected()) {
    connectMQTT();
  }
  mqttClient.loop();

  // Auto tắt bơm khi hết thời gian
  if (pumpOn && pumpOffDeadlineMs > 0 && millis() > pumpOffDeadlineMs) {
    Serial.println("[PUMP] Auto OFF by timer");
    applyPump(false);
    pumpOffDeadlineMs = 0;
  }

  // Debug raw ADC turbidity (có thể bỏ nếu không cần nữa)
  int raw = analogRead(PIN_TURB_SENSOR);
  Serial.print("[RAW TURB] ");
  Serial.println(raw);

  unsigned long now = millis();
  if (now - lastPublishMs > PUBLISH_INTERVAL_MS) {
    lastPublishMs = now;
    publishSensorData();
  }

  delay(500);
}
