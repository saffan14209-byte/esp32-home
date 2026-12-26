#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <DHT.h>
#include <Update.h>
#include <esp_ota_ops.h>

// رقم النسخة: GitHub بيحطه لحاله. صفر يعني النسخة انرفعت بالكيبل
#ifndef FW_VERSION
#define FW_VERSION 0
#endif

// من وين اللوحة بتجيب التحديث
const char* REPO = "https://github.com/saffan14209-byte/esp32-home";

// الأسرار فاضية هون، ومنقراها من ذاكرة اللوحة
String ssid, password, token, myChatId;

const int LED_PIN  = 13;
const int LED_GND  = 14;
const int DHT_GND  = 27;
const int DHT_DATA = 25;
const int DHT_VCC  = 32;
const int TRIG_PIN = 26;
const int ECHO_PIN = 33;

const float ALERT_ON  = 65;
const float ALERT_OFF = 60;
const float NEAR_CM   = 200;

// حدود المراقبة
const int DHT_MAX_FAILS = 6;                          // 6 قراءات غلط ورا بعض
const int WIFI_WEAK     = -80;                        // أضعف من هيك = مشكلة
const unsigned long ECHO_LIMIT = 10UL * 60 * 1000;    // 10 دقايق
const unsigned long ONE_DAY = 24UL * 60 * 60 * 1000;  // 24 ساعة

// حدود التحديث
const unsigned long UPDATE_EVERY = 60UL * 60 * 1000;  // دوّر على نسخة جديدة كل ساعة
const unsigned long TRIAL_LIMIT  = 5UL * 60 * 1000;   // النسخة الجديدة معها 5 دقايق تثبت حالها

DHT dht(DHT_DATA, DHT11);
WiFiClientSecure client;
Preferences memory;
long lastId = 0;
bool alertSent = false;
bool someoneNear = false;
int nearCount = 0;
unsigned long lastCheck = 0;
unsigned long lastPrint = 0;

// ذاكرة المراقبة
int dhtFails = 0;
bool dhtAlert = false;
unsigned long lastEcho = 0;
bool echoAlert = false;
int weakCount = 0;
bool wifiAlert = false;
bool wifiLost = false;
unsigned long lostAt = 0;
unsigned long lastDaily = 0;
int restarts = 0;

// ذاكرة التحديث
bool onTrial = false;        // هل هاي نسخة جديدة لسا عم نجربها؟
bool readySent = false;
int badVersion = 0;          // نسخة جربناها وما زبطت
unsigned long lastUpdateCheck = 0;

// قل للوحة: لا تعتمدي النسخة الجديدة لحالك، أنا بقرر بعد التجربة
extern "C" bool verifyRollbackLater() { return true; }

String cut(String body, String key, String stop) {
  int start = body.indexOf(key);
  if (start < 0) return "";
  start += key.length();
  int end = body.indexOf(stop, start);
  if (end < 0) return "";
  return body.substring(start, end);
}

bool sendMessage(String text) {
  HTTPClient http;
  http.begin(client, "https://api.telegram.org/bot" + token + "/sendMessage");
  http.addHeader("Content-Type", "application/json");
  int code = http.POST("{\"chat_id\":" + myChatId + ",\"text\":\"" + text + "\"}");
  http.end();
  Serial.print("Send code: ");
  Serial.println(code);
  return code == 200;
}

String getUpdate(String offset) {
  HTTPClient http;
  http.begin(client, "https://api.telegram.org/bot" + token + "/getUpdates?limit=1&offset=" + offset);
  int code = http.GET();
  String body = "";
  if (code == 200) {
    body = http.getString();
  } else {
    Serial.print("Read code: ");
    Serial.println(code);
  }
  http.end();
  return body;
}

String readRoom() {
  float t = dht.readTemperature();
  float h = dht.readHumidity();
  if (isnan(t) || isnan(h)) return "Sensor error";
  return "Temp: " + String(t, 1) + " C | Humidity: " + String(h, 0) + " %";
}

float readDistance() {
  digitalWrite(TRIG_PIN, LOW);
  delayMicroseconds(2);
  digitalWrite(TRIG_PIN, HIGH);
  delayMicroseconds(10);
  digitalWrite(TRIG_PIN, LOW);
  long t = pulseIn(ECHO_PIN, HIGH, 25000);
  if (t == 0) return 999;
  lastEcho = millis();          // الحساس رد، سجّل الوقت
  return t * 0.0343 / 2;
}

// ليش اشتغلت اللوحة من جديد؟
String restartReason() {
  esp_reset_reason_t r = esp_reset_reason();
  if (r == ESP_RST_POWERON)  return "power on";
  if (r == ESP_RST_BROWNOUT) return "LOW POWER";
  if (r == ESP_RST_PANIC)    return "CODE CRASH";
  if (r == ESP_RST_INT_WDT || r == ESP_RST_TASK_WDT || r == ESP_RST_WDT) return "CODE STUCK";
  return "other";
}

// تقرير كامل عن صحة الجهاز
String statusText() {
  bool dhtOk  = (dhtFails == 0);
  bool echoOk = (millis() - lastEcho < ECHO_LIMIT);
  unsigned long minutes = millis() / 60000;
  String s = "Version: " + String(FW_VERSION);
  s += "\\nDHT11: ";
  s += dhtOk ? "OK" : "PROBLEM";
  s += "\\nDistance: ";
  s += echoOk ? "OK" : "NO ECHO";
  s += "\\nWiFi: " + String(WiFi.RSSI()) + " dBm";
  s += "\\nRestarts: " + String(restarts);
  s += "\\nWorking for: " + String(minutes / 60) + " h " + String(minutes % 60) + " min";
  return s;
}

// شو رقم آخر نسخة على GitHub؟ (صفر = ما قدرنا نعرف)
int latestVersion() {
  WiFiClientSecure web;
  web.useBuiltinCACertBundle();      // تأكد إنو هاد GitHub الحقيقي
  HTTPClient http;
  http.setFollowRedirects(HTTPC_DISABLE_FOLLOW_REDIRECTS);
  http.begin(web, String(REPO) + "/releases/latest");
  http.GET();
  String where = http.getLocation();  // آخره هيك: /releases/tag/v12
  http.end();
  int at = where.indexOf("/tag/v");
  if (at < 0) return 0;
  return where.substring(at + 6).toInt();
}

// نزّل النسخة واكتبها بالمكان الفاضي. النسخة القديمة ما منلمسها
// بيرجع نص فاضي إذا كلشي تمام، أو سبب المشكلة
String installVersion(int version) {
  WiFiClientSecure web;
  web.useBuiltinCACertBundle();
  HTTPClient http;
  http.useHTTP10(true);
  http.setTimeout(10000);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.begin(web, String(REPO) + "/releases/download/v" + String(version) + "/home.bin");
  int code = http.GET();
  int size = http.getSize();
  if (code != 200 || size <= 0) {
    http.end();
    return "download code " + String(code);
  }
  if (!Update.begin(size)) {
    http.end();
    return Update.errorString();
  }
  unsigned long start = millis();
  while (http.getStream().available() == 0 && millis() - start < 10000) delay(10);
  Update.writeStream(http.getStream());
  http.end();
  // end بتفحص إنو الملف وصل كامل وسليم، وبعدها بس بتختاره للتشغيل
  if (!Update.end()) {
    String why = Update.errorString();
    Update.abort();
    return why;
  }
  return "";
}

// asked = true إذا إنت كتبت update، و false إذا الفحص التلقائي
void checkUpdate(bool asked) {
  lastUpdateCheck = millis();
  if (onTrial) {
    if (asked) sendMessage("Still testing version " + String(FW_VERSION) + ". Try again in 5 min");
    return;
  }
  int latest = latestVersion();
  if (latest == 0) {
    if (asked) sendMessage("Cannot read the version from GitHub");
    return;
  }
  if (latest <= FW_VERSION) {
    if (asked) sendMessage("No update. Version " + String(FW_VERSION) + " is the newest");
    return;
  }
  if (!asked && latest == badVersion) return;   // جربناها قبل وما زبطت

  sendMessage("Updating: version " + String(FW_VERSION) + " to " + String(latest) + ". Do not unplug");
  client.stop();                                // فضّي ذاكرة للتنزيل
  String why = installVersion(latest);
  if (why != "") {
    sendMessage("Update failed: " + why + ". Version " + String(FW_VERSION) + " still works");
    return;
  }
  memory.begin("ota", false);
  memory.putInt("try", latest);
  memory.end();
  ESP.restart();
}

// ارجع للنسخة القديمة
void goBack() {
  Serial.println("New version failed, going back");
  esp_ota_mark_app_invalid_rollback_and_reboot();
}

// النسخة الجديدة لازم توصل لـTelegram و GitHub، وإلا منرجع للقديمة
void checkTrial() {
  if (!onTrial) return;
  if (millis() > TRIAL_LIMIT) goBack();
  if (WiFi.status() != WL_CONNECTED || !readySent || latestVersion() == 0) return;

  if (esp_ota_mark_app_valid_cancel_rollback() != ESP_OK) return;
  onTrial = false;
  memory.begin("ota", false);
  memory.putInt("try", 0);
  memory.putInt("bad", 0);
  memory.end();
  badVersion = 0;
  sendMessage("Update OK! Now on version " + String(FW_VERSION));
}

bool sendReady() {
  return sendMessage("Ready! Version " + String(FW_VERSION) + "\\n" + readRoom() + "\\nRestart number " + String(restarts) + " (" + restartReason() + ")");
}

void checkMessages() {
  String body = getUpdate(String(lastId + 1));
  String id = cut(body, "\"update_id\":", ",");
  if (id == "") return;
  lastId = id.toInt();

  String chatId = cut(body, "\"chat\":{\"id\":", ",");
  if (chatId != myChatId) return;

  String text = cut(body, "\"text\":\"", "\"");
  text.toLowerCase();
  text.trim();

  if (text == "on") {
    digitalWrite(LED_PIN, HIGH);
    sendMessage("LED is ON");
  } else if (text == "off") {
    digitalWrite(LED_PIN, LOW);
    sendMessage("LED is OFF");
  } else if (text == "temp") {
    sendMessage(readRoom());
  } else if (text == "dist") {
    sendMessage("Distance: " + String(readDistance(), 0) + " cm");
  } else if (text == "status") {
    sendMessage(statusText());
  } else if (text == "update") {
    checkUpdate(true);
  } else {
    sendMessage("Commands: temp, dist, status, update, on, off");
  }
}

void checkHumidity() {
  float h = dht.readHumidity();
  if (isnan(h)) return;
  if (h > ALERT_ON && !alertSent) alertSent = sendMessage("ALERT! " + readRoom());
  if (h < ALERT_OFF) alertSent = false;
}

void checkPassing() {
  float d = readDistance();

  if (millis() - lastPrint > 1000) {
    lastPrint = millis();
    Serial.print("Distance: ");
    Serial.println(d);
  }

  if (d < NEAR_CM) nearCount++;
  else nearCount = 0;

  if (nearCount >= 2 && !someoneNear) {
    someoneNear = true;
    sendMessage("Someone passed! " + String(d, 0) + " cm");
  }
  if (d > NEAR_CM + 10) someoneNear = false;
}

// هل كل القطع بخير؟
void checkHealth() {
  // 1. حساس الحرارة
  float t = dht.readTemperature();
  float h = dht.readHumidity();
  bool bad = isnan(t) || isnan(h) || t < -10 || t > 60 || h < 1 || h > 100;
  if (bad) dhtFails++;
  else dhtFails = 0;
  if (dhtFails >= DHT_MAX_FAILS && !dhtAlert) dhtAlert = sendMessage("PROBLEM: DHT11 is not working");
  if (dhtFails == 0 && dhtAlert) dhtAlert = !sendMessage("FIXED: DHT11 is OK");

  // 2. حساس المسافة
  bool noEcho = (millis() - lastEcho > ECHO_LIMIT);
  if (noEcho && !echoAlert) echoAlert = sendMessage("CHECK: no distance echo for 10 min");
  if (!noEcho && echoAlert) echoAlert = !sendMessage("FIXED: distance sensor is OK");

  // 3. قوة الـWiFi
  int rssi = WiFi.RSSI();
  if (rssi < WIFI_WEAK) weakCount++;
  else weakCount = 0;
  if (weakCount >= 6 && !wifiAlert) wifiAlert = sendMessage("WEAK WIFI: " + String(rssi) + " dBm");
  if (rssi > WIFI_WEAK + 5) wifiAlert = false;

  // 4. رسالة كل يوم
  if (millis() - lastDaily > ONE_DAY) {
    if (sendMessage("I am working!\\n" + statusText())) lastDaily = millis();
  }
}

void setup() {
  Serial.begin(115200);

  pinMode(TRIG_PIN, OUTPUT);
  digitalWrite(TRIG_PIN, LOW);
  pinMode(ECHO_PIN, INPUT);

  pinMode(LED_GND, OUTPUT);
  digitalWrite(LED_GND, LOW);
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, LOW);

  pinMode(DHT_GND, OUTPUT);
  digitalWrite(DHT_GND, LOW);
  pinMode(DHT_VCC, OUTPUT);
  digitalWrite(DHT_VCC, HIGH);
  delay(2000);
  dht.begin();

  // عدّاد التشغيل، محفوظ حتى لو انقطعت الكهرباء
  memory.begin("home", false);
  restarts = memory.getInt("restarts", 0) + 1;
  memory.putInt("restarts", restarts);
  memory.end();

  // هل نحنا نسخة جديدة تحت التجربة؟
  esp_ota_img_states_t state;
  onTrial = esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK
            && state == ESP_OTA_IMG_PENDING_VERIFY;

  // إذا جربنا نسخة ولقينا حالنا على غيرها، يعني ما زبطت
  memory.begin("ota", false);
  int tried = memory.getInt("try", 0);
  bool cameBack = (tried != 0 && tried != FW_VERSION);
  if (cameBack) {
    memory.putInt("bad", tried);
    memory.putInt("try", 0);
  }
  badVersion = memory.getInt("bad", 0);
  memory.end();

  // اقرأ الأسرار من ذاكرة اللوحة
  memory.begin("secrets", true);
  ssid     = memory.getString("ssid", "");
  password = memory.getString("pass", "");
  token    = memory.getString("token", "");
  myChatId = memory.getString("chat", "");
  memory.end();
  if (ssid == "" || token == "" || myChatId == "") {
    Serial.println("NO SECRETS");
    if (onTrial) goBack();
    while (true) delay(1000);
  }

  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid.c_str(), password.c_str());
  Serial.print("Connecting");
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
    if (onTrial && millis() > TRIAL_LIMIT) goBack();
  }
  Serial.println();
  Serial.println("Connected!");

  client.setInsecure();
  String id = cut(getUpdate("-1"), "\"update_id\":", ",");
  if (id != "") lastId = id.toInt();

  lastEcho = millis();
  lastDaily = millis();
  lastUpdateCheck = millis();
  readySent = sendReady();
  if (cameBack) sendMessage("Version " + String(tried) + " did not work. Back to version " + String(FW_VERSION));
}

void loop() {
  if (WiFi.status() == WL_CONNECTED) {
    if (wifiLost) {                            // رجع الـWiFi
      unsigned long minutes = (millis() - lostAt) / 60000;
      if (sendMessage("WiFi is back. Lost for " + String(minutes) + " min")) wifiLost = false;
    }
    checkPassing();
    if (millis() - lastCheck > 5000) {
      lastCheck = millis();
      checkMessages();
      checkHumidity();
      checkHealth();
      if (!readySent) readySent = sendReady();
      // نسخة الكيبل (رقمها صفر) بتتحدث بس إذا إنت طلبت
      if (FW_VERSION > 0 && millis() - lastUpdateCheck > UPDATE_EVERY) checkUpdate(false);
      checkTrial();
    }
  } else if (!wifiLost) {                      // انقطع الـWiFi
    wifiLost = true;
    lostAt = millis();
  }
  if (onTrial && millis() > TRIAL_LIMIT) goBack();
  delay(100);
}
