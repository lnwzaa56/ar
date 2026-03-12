#include <ESP8266WiFi.h>
#include <Firebase_ESP_Client.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include "HX711.h"
#include "addons/TokenHelper.h"
#include "addons/RTDBHelper.h"

// --- 1. WiFi and Firebase ---
#define WIFI_SSID "Wtt.Kan_2.4G"
#define WIFI_PASSWORD "0985074672"
#define API_KEY "AIzaSyDUBrzYarm-kq7x5r-En6VmZWk3Ia4qEcE"
#define FIREBASE_URL "smart-package-guard-default-rtdb.asia-southeast1.firebasedatabase.app"

// --- 2. Pin Config ---
#define RELAY_PIN D0
#define BUZZER_PIN D3         // ถ้า Upload ไม่เข้า ให้ถอดสายขานี้ออกก่อน
#define LOADCELL_DOUT_PIN D5
#define LOADCELL_SCK_PIN D6
#define VIB_SENSOR_PIN D8

// --- 3. Weight Config (Fixed as requested) ---
HX711 scale;
const float CALIBRATION_FACTOR = 1270.15; // ใช้ค่าคงที่ตามที่คุณกำหนด

LiquidCrystal_I2C lcd(0x27, 16, 2);
FirebaseData fbdo;
FirebaseData streamData;
FirebaseAuth auth;
FirebaseConfig config;

// --- 4. Variables ---
unsigned long prevWeightMillis = 0;
bool isUnlocking = false;
unsigned long unlockStartTime = 0;
volatile bool newCommandReceived = false;
volatile bool targetLockState = true;

int vibeHitCount = 0;
unsigned long lastVibeTime = 0;
const int VIBE_HIT_THRESHOLD = 20; 
const unsigned long VIBE_TIME_WINDOW = 2000;

float lastWeightStable = 0.0;
int parcelCount = 0;
int triggerID = 0; 

const float STABILITY_MARGIN = 0.05;         
const unsigned long CHANGE_COOLDOWN = 4000;
unsigned long lastTriggerTime = 0;

// --- 5. Functions ---

void streamCallback(FirebaseStream data) {
  if (data.dataType() == "boolean") {
    targetLockState = data.boolData();
    newCommandReceived = true;
  }
}

void streamTimeoutCallback(bool timeout) {
  if (timeout) Serial.println("Stream timeout...");
}

void triggerCamera() {
  triggerID++; 
  Firebase.RTDB.setIntAsync(&fbdo, "/smartbox/camera/triggerID", triggerID);
  lcd.setCursor(0, 1);
  lcd.print("Capturing.....  "); 
  Serial.printf(">> CAMERA TRIGGERED: #%d\n", triggerID); 
}

void sirenAlarm() {
  Serial.println("!!! SIREN ACTIVATED !!!");
  for (int i = 0; i < 6; i++) { 
    tone(BUZZER_PIN, 1500); 
    delay(200);
    yield(); 
    tone(BUZZER_PIN, 800);  
    delay(200);
    yield();
  }
  noTone(BUZZER_PIN);
}

void setup() {
  Serial.begin(115200);
  pinMode(RELAY_PIN, OUTPUT);
  digitalWrite(RELAY_PIN, LOW);
  pinMode(BUZZER_PIN, OUTPUT);
  pinMode(VIB_SENSOR_PIN, INPUT);

  Wire.begin();
  lcd.init();
  lcd.backlight();
  lcd.print("SYSTEM STARTING");

  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  while (WiFi.status() != WL_CONNECTED) { delay(500); Serial.print("."); }
  
  // --- Initialize Scale (Fixed Logic) ---
  scale.begin(LOADCELL_DOUT_PIN, LOADCELL_SCK_PIN);
  scale.set_scale(CALIBRATION_FACTOR);
  scale.tare(); 

  config.api_key = API_KEY;
  config.database_url = FIREBASE_URL;
  config.signer.test_mode = true;
  Firebase.begin(&config, &auth);
  Firebase.reconnectWiFi(true);

  if (Firebase.RTDB.beginStream(&streamData, "/smartbox/lock/status")) {
    Firebase.RTDB.setStreamCallback(&streamData, streamCallback, streamTimeoutCallback);
  }

  Firebase.RTDB.setIntAsync(&fbdo, "/smartbox/parcel/count", 0);
  Firebase.RTDB.setIntAsync(&fbdo, "/smartbox/camera/triggerID", 0);

  lcd.clear();
  lcd.print("SmartBox Online");
}

void loop() {
  // --- 1. Serial Command (Tare Only) ---
  if (Serial.available()) {
    String command = Serial.readStringUntil('\n'); 
    command.trim();
    if (command == "tare") {
      scale.tare();
      Serial.println(">> Tared.");
    }
  }

  // --- 2. Lock & Relay ---
  if (newCommandReceived) {
    newCommandReceived = false;
    if (targetLockState == false) {
      digitalWrite(RELAY_PIN, HIGH);
      isUnlocking = true;
      unlockStartTime = millis();
      FirebaseJson json;
      json.set("type", "remote_unlock");
      Firebase.RTDB.pushJSONAsync(&fbdo, "/smartbox/logs", &json);
    } else {
      digitalWrite(RELAY_PIN, LOW);
      isUnlocking = false;
    }
  }

  if (isUnlocking && (millis() - unlockStartTime >= 10000)) {
    digitalWrite(RELAY_PIN, LOW);
    isUnlocking = false;
    Firebase.RTDB.setBoolAsync(&fbdo, "/smartbox/lock/status", true);
  }

  // --- 3. Weight & Parcel Counting (Using Fixed Scale Logic) ---
  if (millis() - prevWeightMillis > 500) {
    prevWeightMillis = millis();
    
    if (scale.is_ready()) {
      float weight = scale.get_units(5); // อ่านค่าเฉลี่ย 5 ครั้ง
      if (weight < 0) weight = 0.0;     // ป้องกันค่าติดลบตามตัวอย่างของคุณ

      // แปลงเป็น kg เพื่อส่ง Firebase (สมมติว่าหน่วยเดิมเป็นกรัม)
      float weightKg = weight / 1000.0;

      // ส่งน้ำหนักไป Firebase
      static float lastSentW = -1.0;
      if (abs(weightKg - lastSentW) > 0.01) {
          Firebase.RTDB.setFloatAsync(&fbdo, "/smartbox/weight/totalKg", weightKg);
          lastSentW = weightKg;
      }

      // ตรวจสอบการเพิ่ม/ลดพัสดุ (อ้างอิงความต่าง 100 กรัม)
      unsigned long now = millis();
      if (now - lastTriggerTime > CHANGE_COOLDOWN) {
        float delta = weight - lastWeightStable;
        if (abs(delta) >= 100.0) { // เปลี่ยนแปลงเกิน 100g
          if (delta > 0) parcelCount++;
          else parcelCount = max(0, parcelCount - 1);
          
          lastWeightStable = weight;
          lastTriggerTime = now;
          Firebase.RTDB.setIntAsync(&fbdo, "/smartbox/parcel/count", parcelCount);
          triggerCamera();
        }
      }

      // แสดงผล LCD
      lcd.setCursor(0, 0);
      lcd.print("W:"); 
      if (weight < 1000) {
        lcd.print(weight, 1); lcd.print("g ");
      } else {
        lcd.print(weightKg, 2); lcd.print("kg ");
      }
      lcd.print("P:"); lcd.print(parcelCount); lcd.print("  ");
    }
    
    lcd.setCursor(0, 1);
    lcd.print(isUnlocking ? ">> UNLOCKING << " : "Status: Locked  ");
  }

  // --- 4. Vibration & Siren ---
  if (digitalRead(VIB_SENSOR_PIN) == HIGH) {
    unsigned long nowV = millis();
    if (nowV - lastVibeTime > VIBE_TIME_WINDOW) vibeHitCount = 0;
    vibeHitCount++;
    lastVibeTime = nowV;
    if (vibeHitCount >= VIBE_HIT_THRESHOLD) {
      vibeHitCount = 0; 
      sirenAlarm();
      triggerCamera();
      FirebaseJson json;
      json.set("type", "vibration_alert");
      Firebase.RTDB.pushJSONAsync(&fbdo, "/smartbox/logs", &json);
    }
    delay(50);
  }
}