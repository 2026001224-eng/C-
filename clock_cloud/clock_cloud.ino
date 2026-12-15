// 필요한 라이브러리: PubSubClient (Nick O'Leary) — 라이브러리 매니저에서 설치
#include <ESP8266WiFi.h>
#include <PubSubClient.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <DHT.h>
#include <time.h>

const char* ssid = "403CLASS";
const char* password = "403CLASS";

// 웹페이지와 시계가 공유하는 비밀 ID. 이 값을 아는 사람은 누구나 시계를 제어할 수 있어요.
const char* CLOCK_ID = "clock-c6176282c42835e3";

const char* MQTT_HOST = "broker.hivemq.com";
const uint16_t MQTT_PORT = 1883;

LiquidCrystal_I2C lcd(0x27, 16, 2);
DHT dht(D5, DHT11);
WiFiClient net;
PubSubClient mqtt(net);

const int buzzer = D6;

int ah = -1, am = -1;          // 알람 시각 (-1이면 미설정)
bool alarmPlayed = false;
bool ringing = false;
unsigned long ringStart = 0;
const unsigned long RING_MAX = 60000;  // 최대 60초

float temp = NAN, hum = NAN;
unsigned long lastDht = 0;
int lastSec = -1;

char tCmd[64], tState[64], tOnline[64];
unsigned long lastMqttTry = 0, lastPub = 0;
bool statePending = true;      // 상태를 바로 발행해야 하면 true

void buzzOn()  { digitalWrite(buzzer, HIGH); }
void buzzOff() { digitalWrite(buzzer, LOW); }

// ───────── 알람 제어 (시리얼·MQTT 공용) ─────────
void setAlarm(int a, int b) {
  ah = a; am = b;
  time_t nowT = time(nullptr);
  struct tm* tn = localtime(&nowT);
  alarmPlayed = (tn->tm_hour == ah && tn->tm_min == am);
  statePending = true;
  Serial.printf("Alarm Set %02d:%02d\n", ah, am);
}

void stopRinging() {
  ringing = false;
  buzzOff();
  statePending = true;
  Serial.println("Alarm Stopped");
}

void alarmOff() {
  ah = -1; am = -1;
  ringing = false;
  buzzOff();
  statePending = true;
  Serial.println("Alarm Off");
}

void processCommand(String cmd) {
  cmd.trim();
  cmd.toUpperCase();

  int a, b;
  if (sscanf(cmd.c_str(), "ALARM %d:%d", &a, &b) == 2) {
    if (a >= 0 && a < 24 && b >= 0 && b < 60) setAlarm(a, b);
    else Serial.println("Invalid time");
  } else if (cmd == "STOP") {
    stopRinging();
  } else if (cmd == "OFF") {
    alarmOff();
  }
}

void handleSerial() {
  if (!Serial.available()) return;
  processCommand(Serial.readStringUntil('\n'));
}

// ───────── MQTT ─────────
void onMessage(char* topic, byte* payload, unsigned int len) {
  char buf[32];
  if (len > sizeof(buf) - 1) len = sizeof(buf) - 1;
  memcpy(buf, payload, len);
  buf[len] = 0;
  Serial.printf("MQTT cmd: %s\n", buf);
  processCommand(String(buf));
}

void publishState() {
  String json = "{\"temp\":";
  json += isnan(temp) ? String("null") : String(temp, 1);
  json += ",\"hum\":";
  json += isnan(hum) ? String("null") : String(hum, 0);
  json += ",\"alarm\":";
  if (ah >= 0) {
    char al[8];
    snprintf(al, sizeof(al), "%02d:%02d", ah, am);
    json += "\"";
    json += al;
    json += "\"";
  } else {
    json += "null";
  }
  json += ",\"ringing\":";
  json += ringing ? "true" : "false";
  json += "}";
  mqtt.publish(tState, json.c_str(), true);   // retained: 웹페이지가 열리면 바로 최신 상태를 받음
  lastPub = millis();
  statePending = false;
}

void mqttLoop() {
  if (!mqtt.connected()) {
    if (millis() - lastMqttTry > 5000) {
      lastMqttTry = millis();
      String cid = String(CLOCK_ID) + "-dev-" + String(ESP.getChipId(), HEX);
      // 연결이 끊기면 브로커가 대신 "offline"을 발행 (Last Will)
      if (mqtt.connect(cid.c_str(), nullptr, nullptr, tOnline, 0, true, "offline")) {
        mqtt.subscribe(tCmd);
        mqtt.publish(tOnline, "online", true);
        statePending = true;
        Serial.println("MQTT connected");
      }
    }
    return;
  }
  mqtt.loop();
  if (statePending || millis() - lastPub > 10000) publishState();
}

void setup() {
  Serial.begin(115200);
  Serial.setTimeout(100);

  pinMode(buzzer, OUTPUT);
  buzzOff();

  Wire.begin(D2, D1);
  lcd.init();
  lcd.backlight();
  dht.begin();

  lcd.setCursor(0, 0);
  lcd.print("Connecting WiFi");
  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid, password);

  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED) {
    if (millis() - start > 20000) {
      lcd.clear();
      lcd.print("WiFi failed");
      Serial.println("WiFi failed, restarting...");
      delay(2000);
      ESP.restart();
    }
    delay(500);
  }
  Serial.println("WiFi Connected");

  configTime(9 * 3600, 0, "pool.ntp.org", "time.google.com");

  lcd.clear();
  lcd.print("Syncing time...");
  while (time(nullptr) < 1000000000) {
    delay(200);
  }
  lcd.clear();

  snprintf(tCmd, sizeof(tCmd), "%s/cmd", CLOCK_ID);
  snprintf(tState, sizeof(tState), "%s/state", CLOCK_ID);
  snprintf(tOnline, sizeof(tOnline), "%s/online", CLOCK_ID);

  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setCallback(onMessage);
  mqtt.setSocketTimeout(3);
  mqtt.setKeepAlive(30);
}

void loop() {
  mqttLoop();
  handleSerial();

  time_t now = time(nullptr);
  struct tm* t = localtime(&now);
  int h = t->tm_hour, m = t->tm_min, s = t->tm_sec;

  // DHT: 2초마다, 실패하면 이전 값 유지
  if (millis() - lastDht >= 2000) {
    lastDht = millis();
    float nt = dht.readTemperature();
    float nh = dht.readHumidity();
    if (!isnan(nt)) temp = nt;
    if (!isnan(nh)) hum = nh;
  }

  // LCD: 초가 바뀔 때만 갱신
  if (s != lastSec) {
    lastSec = s;

    char line1[17];
    snprintf(line1, sizeof(line1), "%02d:%02d:%02d %s",
             h, m, s, (ah >= 0) ? "AL ON " : "AL OFF");
    lcd.setCursor(0, 0);
    lcd.print(line1);

    char line2[17];
    if (isnan(temp) || isnan(hum)) {
      snprintf(line2, sizeof(line2), "T:--C H:--%%    ");
    } else {
      snprintf(line2, sizeof(line2), "T:%2.0fC H:%2.0f%%    ", temp, hum);
    }
    lcd.setCursor(0, 1);
    lcd.print(line2);

    // 오른쪽 아래 글자: * = 웹 연결됨, - = 연결 안 됨
    lcd.setCursor(15, 1);
    lcd.print(mqtt.connected() ? "*" : "-");
  }

  // 알람 시작
  if (ah >= 0 && h == ah && m == am) {
    if (!alarmPlayed) {
      alarmPlayed = true;
      ringing = true;
      ringStart = millis();
      statePending = true;
      Serial.println("ALARM ON");
    }
  } else {
    alarmPlayed = false;
  }

  // 알람 울리는 동안: 삐-삐- 패턴 (0.3초 간격)
  if (ringing) {
    if (millis() - ringStart > RING_MAX) {
      ringing = false;
      buzzOff();
      statePending = true;
    } else if ((millis() / 300) % 2 == 0) {
      buzzOn();
    } else {
      buzzOff();
    }
  }
}
