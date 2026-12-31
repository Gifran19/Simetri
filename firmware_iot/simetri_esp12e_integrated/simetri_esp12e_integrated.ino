// ============================================================================
//  SIMETRI - Smart Energy Metering & Monitoring System
//  FIRMWARE CLEAN & STABLE: NODEMCU ESP-12E (ESP8266)
//  File: firmware_iot/simetri_esp12e_integrated/simetri_esp12e_integrated.ino
// ============================================================================
//  Desain Ulang: Ringan, Anti-Crash WDT, Responsif, dan Bebas Error
// ============================================================================

#include <ESP8266WiFi.h>
#include <WiFiClientSecure.h>
#include <ESP8266HTTPClient.h>
#include <WiFiManager.h>
#include <SoftwareSerial.h>
#include <PZEM004Tv30.h>
#include <LiquidCrystal_I2C.h>
#include <Wire.h>
#include <EEPROM.h>
#include <ArduinoJson.h>
#include <time.h>

#include "secrets.h"

// ============================================================
//  1. KONFIGURASI PIN HARDWARE (NODEMCU ESP-12E)
// ============================================================
#define PIN_I2C_SDA         D2  // GPIO 4
#define PIN_I2C_SCL         D1  // GPIO 5
#define PIN_PZEM_RX         D3  // GPIO 0  (ke TX PZEM)
#define PIN_PZEM_TX         D4  // GPIO 2  (ke RX PZEM)
#define PIN_TOMBOL_1        D5  // GPIO 14 (Kondisi / Tahan 5s Reset WiFi)
#define PIN_TOMBOL_2        D6  // GPIO 12 (Rekap Hari)
#define PIN_TOMBOL_3        D7  // GPIO 13 (Rekap Bulan)
#define PIN_RELAY           D0  // GPIO 16 (Relay Aktif LOW)
#define PIN_BUZZER          D8  // GPIO 15 (Buzzer Alarm)

#define WIFI_AP_NAME        "SIMETRI-ESP8266-SETUP"

// Inisialisasi Objek Hardware
SoftwareSerial pzemSerial(PIN_PZEM_RX, PIN_PZEM_TX);
PZEM004Tv30 pzem(pzemSerial);
LiquidCrystal_I2C lcd(0x27, 16, 2);

// ============================================================
//  2. VARIABEL SISTEM & ENERGI
// ============================================================
// Kontrol Relay
bool relayState = false;
bool requestedPower = true;
bool relayControlEnabled = ENABLE_RELAY_CONTROL;

// Proteksi Overload & Kuota
float batasDayaAktif = 1300.0f;
bool statusTripOverload = false;
unsigned long waktuMulaiTrip = 0;
const unsigned long DURASI_TRIP_MS = 10000UL;

float monthlyBudgetLimit = 300000.0f;
bool budgetAutoCutoffEnabled = false;
bool budgetCutoffTripped = false;

// Parameter Tarif & Akumulasi
float tarifPerKwh = 1352.0f;
float energiHari = 0.0f;
float energiTerkunciBulanIni = 0.0f;
float biayaTerkunciBulanIni = 0.0f;

// Data Bacaan Sensor PZEM
float tegangan = 0.0f;
float arus = 0.0f;
float daya = 0.0f;
float energiKwh = 0.0f;
float frekuensi = 50.0f;
float powerFactor = 1.0f;
bool sensorValid = false;

// Autentikasi Firebase
String idToken = "";
unsigned long tokenExpiresAtMs = 0;

// Navigasi Tampilan LCD
int halamanLcd = 0;
bool modeTombolAktif = false;
unsigned long waktuTombolAktif = 0;

// Timer Loop Non-Blocking
unsigned long timerPzemMs = 0;
unsigned long timerLcdMs = 0;
unsigned long timerTelemetriMs = 0;
unsigned long timerKontrolMs = 0;
unsigned long timerReconnectWiFiMs = 0;

const unsigned long JEDA_PZEM = 3000UL;       // Baca sensor tiap 3 detik
const unsigned long JEDA_LCD = 7000UL;        // Rotasi layar tiap 7 detik (ubah angka ini untuk lebih cepat/lambat)
const unsigned long JEDA_TELEMETRI = 10000UL; // Kirim cloud tiap 10 detik agar tidak memblokir tombol
const unsigned long JEDA_KONTROL = 15000UL;   // Tarik kontrol tiap 15 detik
const unsigned long JEDA_RECONNECT_WIFI = 15000UL; // Coba reconnect tiap 15 detik

// ============================================================
//  3. STRUKTUR & FUNGSI EEPROM
// ============================================================
#define EEPROM_MAGIC 0x53494D32 // "SIM2"
struct PengaturanSistem {
  uint32_t magic;
  float tarif;
  float budget;
  bool cutoff;
  float limitVA;
  float blnKwh;
  float blnBiaya;
  float hariKwh;
};

void simpanEEPROM() {
  PengaturanSistem data;
  data.magic = EEPROM_MAGIC;
  data.tarif = tarifPerKwh;
  data.budget = monthlyBudgetLimit;
  data.cutoff = budgetAutoCutoffEnabled;
  data.limitVA = batasDayaAktif;
  data.blnKwh = energiTerkunciBulanIni;
  data.blnBiaya = biayaTerkunciBulanIni;
  data.hariKwh = energiHari;
  EEPROM.put(0, data);
  EEPROM.commit();
}

void muatEEPROM() {
  EEPROM.begin(sizeof(PengaturanSistem));
  PengaturanSistem data;
  EEPROM.get(0, data);
  if (data.magic == EEPROM_MAGIC) {
    if (data.tarif > 0) tarifPerKwh = data.tarif;
    if (data.budget > 0) monthlyBudgetLimit = data.budget;
    budgetAutoCutoffEnabled = data.cutoff;
    if (data.limitVA > 0) batasDayaAktif = data.limitVA;
    energiTerkunciBulanIni = data.blnKwh;
    biayaTerkunciBulanIni = data.blnBiaya;
    energiHari = data.hariKwh;
    Serial.println(F("[EEPROM] Pengaturan tersimpan berhasil dimuat!"));
  } else {
    Serial.println(F("[EEPROM] Format baru diinisialisasi..."));
    simpanEEPROM();
  }
}

// ============================================================
//  4. KONTROL RELAY & BUZZER
// ============================================================
void setRelay(bool on) {
  if (!relayControlEnabled) {
    relayState = false;
    digitalWrite(PIN_RELAY, HIGH); // Mati
    return;
  }
  relayState = on;
  // Relay Active LOW: LOW = ON (Menyambung), HIGH = OFF (Terputus)
  digitalWrite(PIN_RELAY, on ? LOW : HIGH);
}

void bipBuzzer(int kali, int durasiMs) {
  for (int i = 0; i < kali; i++) {
    digitalWrite(PIN_BUZZER, HIGH);
    delay(durasiMs);
    digitalWrite(PIN_BUZZER, LOW);
    if (i < kali - 1) delay(durasiMs);
  }
}

// ============================================================
//  5. PEMBACAAN SENSOR PZEM-004T (ANTI WATCHDOG CRASH)
// ============================================================
void bacaPZEM() {
  ESP.wdtFeed();
  yield();

  // 1. Cek tegangan terlebih dahulu
  float v = pzem.voltage();
  ESP.wdtFeed();
  yield();

  // Jika PZEM belum disambungkan ke listrik AC 220V atau tidak merespons:
  // JANGAN lanjutkan panggil fungsi lain agar tidak terjadi blocking timeout 6 detik!
  if (isnan(v) || v <= 0.0f) {
    sensorValid = false;
    return;
  }

  // 2. Jika tegangan valid, baru baca parameter lainnya secara aman
  float i = pzem.current(); ESP.wdtFeed(); yield();
  float p = pzem.power(); ESP.wdtFeed(); yield();
  float e = pzem.energy(); ESP.wdtFeed(); yield();
  float f = pzem.frequency(); ESP.wdtFeed(); yield();
  float pfVal = pzem.pf(); ESP.wdtFeed(); yield();

  tegangan = v;
  arus = (isnan(i) || i < 0.0f) ? 0.0f : i;
  daya = (isnan(p) || p < 0.0f) ? 0.0f : p;
  frekuensi = isnan(f) ? 50.0f : f;
  powerFactor = isnan(pfVal) ? 1.0f : pfVal;
  if (!isnan(e)) energiKwh = e;

  sensorValid = true;

  // Akumulasi Energi (Wh -> kWh)
  float deltaKwh = (daya * (JEDA_PZEM / 1000.0f)) / 3600000.0f;
  energiHari += deltaKwh;

  // Proteksi Beban Lebih (Overload)
  if (batasDayaAktif > 0.0f && daya > batasDayaAktif) {
    if (!statusTripOverload && relayState) {
      Serial.printf("[OVERLOAD] Daya %.1fW > Batas %.1fW! Relay diputus.\n", daya, batasDayaAktif);
      statusTripOverload = true;
      waktuMulaiTrip = millis();
      setRelay(false);
      bipBuzzer(3, 100);
    }
  }

  // Pemulihan otomatis dari overload setelah 10 detik
  if (statusTripOverload && (millis() - waktuMulaiTrip >= DURASI_TRIP_MS)) {
    Serial.println(F("[OVERLOAD] Memulihkan relay..."));
    statusTripOverload = false;
    if (requestedPower && !budgetCutoffTripped) {
      setRelay(true);
    }
  }

  // Proteksi Anggaran Bulanan (Auto-Cutoff 100%)
  float totalBiayaBulan = roundf(biayaTerkunciBulanIni) + roundf(energiHari * tarifPerKwh);
  if (budgetAutoCutoffEnabled && monthlyBudgetLimit > 0.0f) {
    if (totalBiayaBulan >= monthlyBudgetLimit) {
      if (relayState) {
        Serial.printf("[BUDGET] Biaya Rp %.0f melebihi budget Rp %.0f! Relay diputus.\n",
                      totalBiayaBulan, monthlyBudgetLimit);
        setRelay(false);
        requestedPower = false;
        budgetCutoffTripped = true;
        bipBuzzer(4, 150);
      }
    } else {
      budgetCutoffTripped = false;
    }
  }
}

// ============================================================
//  6. TAMPILAN LCD 16x2
// ============================================================
void tampilkanLCD() {
  lcd.clear();
  switch (halamanLcd) {
    case 0: // Layar Kondisi Real-Time (Tombol 1)
      lcd.setCursor(0, 0);
      lcd.printf("V:%5.1fV P:%4.0fW", tegangan, daya);
      lcd.setCursor(0, 1);
      lcd.printf("I:%5.2f A", arus);
      break;

    case 1: // Layar Rekap Harian (Tombol 2)
      lcd.setCursor(0, 0);
      lcd.printf("Hari: %.2f kWh", energiHari);
      lcd.setCursor(0, 1);
      lcd.printf("Biaya: Rp %.0f", roundf(energiHari * tarifPerKwh));
      break;

    case 2: // Layar Rekap Bulanan (Tombol 3)
      float biayaBulan = roundf(biayaTerkunciBulanIni) + roundf(energiHari * tarifPerKwh);
      float kwhBulan = energiTerkunciBulanIni + energiHari;
      lcd.setCursor(0, 0);
      lcd.printf("Bln: %.1f kWh", kwhBulan);
      lcd.setCursor(0, 1);
      if (budgetCutoffTripped) {
        lcd.print("!KUOTA HABIS!");
      } else {
        lcd.printf("Biaya: Rp %.0f", biayaBulan);
      }
      break;
  }
}

// ============================================================
//  7. RESET WIFI & BUKA HOTSPOT WIFIMANAGER
// ============================================================
void bukaPortalWiFi() {
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("Reset WiFi...");
  lcd.setCursor(0, 1);
  lcd.print("Buka Hotspot...");
  bipBuzzer(2, 100);

  WiFiManager wm;
  wm.resetSettings(); // Hapus WiFi lama
  wm.setConfigPortalTimeout(180);

  wm.setAPCallback([](WiFiManager *myWM) {
    lcd.clear();
    lcd.setCursor(0, 0);
    lcd.print("Hotspot HP Aktif");
    lcd.setCursor(0, 1);
    lcd.print("ESP8266-SETUP");
    Serial.printf("\n[WIFI] Hotspot '%s' Aktif! Buka 192.168.4.1\n", WIFI_AP_NAME);
  });

  if (!wm.startConfigPortal(WIFI_AP_NAME)) {
    Serial.println(F("[WIFI] Timeout konfigurasi!"));
    lcd.clear();
    lcd.setCursor(0, 0);
    lcd.print("Timeout Portal!");
    delay(2000);
  } else {
    Serial.println(F("[WIFI] WiFi baru tersimpan! Restarting..."));
    lcd.clear();
    lcd.setCursor(0, 0);
    lcd.print("WiFi Tersimpan!");
    lcd.setCursor(0, 1);
    String ssidName = WiFi.SSID();
    if (ssidName.length() > 16) ssidName = ssidName.substring(0, 16);
    lcd.print(ssidName);
    bipBuzzer(2, 100);
    delay(2000);
    ESP.restart();
  }
}

// ============================================================
//  8. TOMBOL BERBASIS INTERRUPT
//  Setiap penekanan langsung "ditangkap" oleh interrupt, sehingga tidak ada
//  klik yang terlewat walaupun loop sedang sibuk (kirim data Firebase, baca PZEM).
//  T1 (D5): klik = Kondisi (V, P, I) | tahan 5 detik = Reset Wi-Fi
//  T2 (D6): klik = Rekap Hari
//  T3 (D7): klik = Rekap Bulan
//  Jika 2 tombol atau lebih ditekan bersamaan -> diabaikan.
// ============================================================
#ifndef IRAM_ATTR
#define IRAM_ATTR ICACHE_RAM_ATTR
#endif

volatile bool flagTekan[3] = {false, false, false};
volatile unsigned long waktuTekanIsr[3] = {0, 0, 0};

void IRAM_ATTR isrTombol1() {
  unsigned long n = millis();
  if (n - waktuTekanIsr[0] > 40UL) { waktuTekanIsr[0] = n; flagTekan[0] = true; }
}
void IRAM_ATTR isrTombol2() {
  unsigned long n = millis();
  if (n - waktuTekanIsr[1] > 40UL) { waktuTekanIsr[1] = n; flagTekan[1] = true; }
}
void IRAM_ATTR isrTombol3() {
  unsigned long n = millis();
  if (n - waktuTekanIsr[2] > 40UL) { waktuTekanIsr[2] = n; flagTekan[2] = true; }
}

void inisialisasiTombolInterrupt() {
  attachInterrupt(digitalPinToInterrupt(PIN_TOMBOL_1), isrTombol1, FALLING);
  attachInterrupt(digitalPinToInterrupt(PIN_TOMBOL_2), isrTombol2, FALLING);
  attachInterrupt(digitalPinToInterrupt(PIN_TOMBOL_3), isrTombol3, FALLING);
}

void tampilHalaman(int h) {
  halamanLcd = h;
  modeTombolAktif = true;
  waktuTombolAktif = millis();
  tampilkanLCD();
}

void periksaTombol() {
  static bool t1Aktif = false;
  static unsigned long mulaiT1 = 0;

  unsigned long now = millis();
  bool lvl1 = (digitalRead(PIN_TOMBOL_1) == LOW);
  bool lvl2 = (digitalRead(PIN_TOMBOL_2) == LOW);
  bool lvl3 = (digitalRead(PIN_TOMBOL_3) == LOW);

  // Ambil & bersihkan flag penekanan secara atomik
  noInterrupts();
  bool f1 = flagTekan[0];
  bool f2 = flagTekan[1];
  bool f3 = flagTekan[2];
  unsigned long w1 = waktuTekanIsr[0];
  flagTekan[0] = flagTekan[1] = flagTekan[2] = false;
  interrupts();

  int jmlFlag = (f1 ? 1 : 0) + (f2 ? 1 : 0) + (f3 ? 1 : 0);
  int jmlLow = (lvl1 ? 1 : 0) + (lvl2 ? 1 : 0) + (lvl3 ? 1 : 0);

  // Dua tombol atau lebih bersamaan -> ESP tidak merespons
  if (jmlFlag > 1 || jmlLow > 1) {
    t1Aktif = false;
    digitalWrite(PIN_BUZZER, LOW);
    return;
  }

  if (f2) {
    Serial.println(F("[TOMBOL 2] Klik -> Rekap Hari"));
    bipBuzzer(1, 60);
    tampilHalaman(1);
  }

  if (f3) {
    Serial.println(F("[TOMBOL 3] Klik -> Rekap Bulan"));
    bipBuzzer(1, 60);
    tampilHalaman(2);
  }

  if (f1) {
    t1Aktif = true;
    mulaiT1 = w1;
    digitalWrite(PIN_BUZZER, HIGH); // buzzer bunyi selama tombol 1 ditahan
    Serial.println(F("[TOMBOL 1] Ditekan"));
  }

  if (t1Aktif) {
    if (lvl1) {
      // Masih ditahan
      if (now - mulaiT1 >= 5000UL) {
        t1Aktif = false;
        digitalWrite(PIN_BUZZER, LOW);
        Serial.println(F("\n[TOMBOL 1] DITAHAN 5 DETIK -> Reset Wi-Fi & buka Hotspot"));
        bukaPortalWiFi();
        return;
      }
      digitalWrite(PIN_BUZZER, HIGH);
    } else {
      // Dilepas sebelum 5 detik -> tampilan kondisi
      t1Aktif = false;
      digitalWrite(PIN_BUZZER, LOW);
      Serial.println(F("[TOMBOL 1] Klik -> Kondisi (V, P, I)"));
      tampilHalaman(0);
    }
  }

  if (modeTombolAktif && (now - waktuTombolAktif >= 10000UL)) {
    modeTombolAktif = false;
  }
}

// ============================================================
//  9. KOMUNIKASI CLOUD FIREBASE REST
// ============================================================
bool loginFirebase() {
  static unsigned long lastLogin = 0;
  if (lastLogin != 0 && (millis() - lastLogin < 15000UL)) return false;
  lastLogin = millis();

  Serial.printf("[AUTH] Mulai login Firebase... heap=%u\n", ESP.getFreeHeap());
  ESP.wdtFeed();
  yield();

  // Objek besar dialokasikan di HEAP (bukan stack) agar stack ESP8266 (4KB) tidak jebol
  BearSSL::WiFiClientSecure *client = new BearSSL::WiFiClientSecure();
  client->setInsecure();
  client->setBufferSizes(4096, 512); // Google mengirim record TLS besar, 2048 terlalu kecil
  client->setTimeout(8000);

  HTTPClient *http = new HTTPClient();
  http->setTimeout(8000);
  String url = "https://identitytoolkit.googleapis.com/v1/accounts:signInWithPassword?key=";
  url += FIREBASE_API_KEY;

  bool berhasil = false;
  if (http->begin(*client, url)) {
    http->addHeader("Content-Type", "application/json");

    StaticJsonDocument<256> reqDoc;
    reqDoc["email"] = DEVICE_EMAIL;
    reqDoc["password"] = DEVICE_PASSWORD;
    reqDoc["returnSecureToken"] = true;

    String body;
    serializeJson(reqDoc, body);

    int code = http->POST(body);
    ESP.wdtFeed();
    if (code == 200) {
      String resp = http->getString();
      // Filter: simpan hanya idToken & expiresIn (respons asli >1.5KB)
      StaticJsonDocument<64> filter;
      filter["idToken"] = true;
      filter["expiresIn"] = true;
      DynamicJsonDocument respDoc(2048);
      DeserializationError err = deserializeJson(respDoc, resp, DeserializationOption::Filter(filter));
      if (err == DeserializationError::Ok) {
        idToken = respDoc["idToken"].as<String>();
        long expSec = atol(respDoc["expiresIn"] | "3600");
        tokenExpiresAtMs = millis() + (expSec * 1000UL) - 60000UL;
        Serial.println(F("[AUTH] Login Firebase Berhasil!"));
        berhasil = !idToken.isEmpty();
      } else {
        Serial.printf("[AUTH] Gagal parse JSON: %s\n", err.c_str());
      }
    } else {
      Serial.printf("[AUTH] Login gagal, code: %d (%s)\n", code, HTTPClient::errorToString(code).c_str());
      if (code > 0) Serial.println(http->getString());
    }
    http->end();
  } else {
    Serial.println(F("[AUTH] http.begin gagal"));
  }
  delete http;
  delete client;
  Serial.printf("[AUTH] Selesai. heap=%u\n", ESP.getFreeHeap());
  return berhasil;
}

void pastikanToken() {
  if (idToken.isEmpty() || millis() >= tokenExpiresAtMs) {
    loginFirebase();
  }
}

void kirimTelemetriCloud() {
  if (WiFi.status() != WL_CONNECTED) return;
  pastikanToken();
  if (idToken.isEmpty()) return;

  ESP.wdtFeed();
  yield();

  WiFiClientSecure client;
  client.setInsecure();
  client.setBufferSizes(4096, 512);
  client.setTimeout(5000);

  HTTPClient http;
  http.setTimeout(5000);
  String url = "https://" + String(FIREBASE_HOST) + "/devices/" + String(DEVICE_ID) + "/live.json?auth=" + idToken;

  if (!http.begin(client, url)) return;
  http.addHeader("Content-Type", "application/json");

  float biayaHari = roundf(energiHari * tarifPerKwh);
  float totalKwhBulan = energiTerkunciBulanIni + energiHari;
  float totalBiayaBulan = roundf(biayaTerkunciBulanIni) + biayaHari;

  StaticJsonDocument<512> doc;
  doc["sensor_valid"] = sensorValid;
  if (sensorValid) {
    doc["voltage"] = tegangan;
    doc["current"] = arus;
    doc["power"] = daya;
    doc["frequency"] = frekuensi;
    doc["power_factor"] = powerFactor;
  }
  doc["energy_kwh"] = energiKwh;
  doc["daily_kwh"] = energiHari;
  doc["daily_cost"] = biayaHari;
  doc["monthly_kwh"] = totalKwhBulan;
  doc["monthly_cost"] = totalBiayaBulan;
  doc["relay_state"] = relayState;
  doc["requested_power"] = requestedPower;
  doc["trip_overload"] = statusTripOverload;
  doc["monthly_budget"] = monthlyBudgetLimit;
  doc["budget_auto_cutoff"] = budgetAutoCutoffEnabled;
  doc["budget_cutoff_tripped"] = budgetCutoffTripped;
  doc["updated_at"] = (uint32_t)time(nullptr);

  String payload;
  serializeJson(doc, payload);
  http.sendRequest("PATCH", payload);
  http.end();
}

void ambilKontrolCloud() {
  if (WiFi.status() != WL_CONNECTED) return;
  pastikanToken();
  if (idToken.isEmpty()) return;

  ESP.wdtFeed();
  yield();

  WiFiClientSecure client;
  client.setInsecure();
  client.setBufferSizes(4096, 512);
  client.setTimeout(5000);

  HTTPClient http;
  http.setTimeout(5000);
  String url = "https://" + String(FIREBASE_HOST) + "/devices/" + String(DEVICE_ID) + "/control.json?auth=" + idToken;

  if (!http.begin(client, url)) return;
  int code = http.GET();
  if (code == 200) {
    String payload = http.getString();
    StaticJsonDocument<384> doc;
    if (deserializeJson(doc, payload) == DeserializationError::Ok) {
      if (doc.containsKey("power")) {
        bool pwr = doc["power"].as<bool>();
        if (pwr != requestedPower) {
          requestedPower = pwr;
          if (requestedPower && budgetCutoffTripped) budgetCutoffTripped = false;
          setRelay(requestedPower);
        }
      }
      if (doc.containsKey("limit_va")) {
        float lim = doc["limit_va"].as<float>();
        if (lim > 0 && lim != batasDayaAktif) {
          batasDayaAktif = lim;
          simpanEEPROM();
        }
      }
      if (doc.containsKey("tariff_per_kwh")) {
        float trf = doc["tariff_per_kwh"].as<float>();
        if (trf > 0 && trf != tarifPerKwh) {
          tarifPerKwh = trf;
          simpanEEPROM();
        }
      }
      if (doc.containsKey("monthly_budget")) {
        float mb = doc["monthly_budget"].as<float>();
        if (mb > 0 && mb != monthlyBudgetLimit) {
          monthlyBudgetLimit = mb;
          simpanEEPROM();
        }
      }
      if (doc.containsKey("budget_auto_cutoff")) {
        bool cut = doc["budget_auto_cutoff"].as<bool>();
        if (cut != budgetAutoCutoffEnabled) {
          budgetAutoCutoffEnabled = cut;
          simpanEEPROM();
        }
      }
    }
  }
  http.end();
}

// ============================================================
//  10. SETUP UTAMA
// ============================================================
WiFiEventHandler handlerWifiPutus;

void setup() {
  system_update_cpu_freq(SYS_CPU_160MHZ); // TLS 2x lebih cepat, mencegah watchdog saat login Firebase
  Serial.begin(115200);
  delay(300);
  Serial.printf("\n[BOOT] Alasan reset: %s\n", ESP.getResetReason().c_str());
  handlerWifiPutus = WiFi.onStationModeDisconnected([](const WiFiEventStationModeDisconnected& e) {
    Serial.printf("[WIFI] PUTUS! kode alasan=%d (2=auth, 8=assoc leave, 200=AP hilang, 201=no AP, 202=pass salah, 205=gagal konek)\n", e.reason);
  });
  Serial.println(F("\n\n========================================"));
  Serial.println(F("  SIMETRI ESP-12E NodeMCU (Clean Build)"));
  Serial.println(F("========================================"));

  // Konfigurasi Pin
  pinMode(PIN_RELAY, OUTPUT);
  pinMode(PIN_BUZZER, OUTPUT);
  pinMode(PIN_TOMBOL_1, INPUT_PULLUP);
  pinMode(PIN_TOMBOL_2, INPUT_PULLUP);
  pinMode(PIN_TOMBOL_3, INPUT_PULLUP);
  inisialisasiTombolInterrupt();

  setRelay(requestedPower);
  bipBuzzer(1, 100);

  // Status Pin Awal (Bisa dicek via Serial Monitor)
  Serial.printf("[PIN CHECK] T1(D5)=%d, T2(D6)=%d, T3(D7)=%d (Normal=1 saat dilepas)\n",
                digitalRead(PIN_TOMBOL_1), digitalRead(PIN_TOMBOL_2), digitalRead(PIN_TOMBOL_3));

  // Inisialisasi I2C & Layar LCD
  Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL);
  lcd.init();
  lcd.backlight();
  lcd.setCursor(0, 0);
  lcd.print("SIMETRI ESP-12E");
  lcd.setCursor(0, 1);
  lcd.print("Inisialisasi...");

  // Inisialisasi Serial Sensor PZEM
  pzemSerial.begin(9600);
  pzemSerial.setTimeout(150); // Timeout cepat agar pembacaan tidak memblokir tombol

  // Muat Pengaturan dari Flash EEPROM
  muatEEPROM();

  // Koneksi Wi-Fi via WiFiManager
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("Koneksi Wi-Fi...");

  WiFiManager wm;
  wm.setConfigPortalTimeout(180); // Timeout 3 menit jika belum dikonfigurasi

  wm.setAPCallback([](WiFiManager *myWM) {
    lcd.clear();
    lcd.setCursor(0, 0);
    lcd.print("Setup WiFi HP:");
    lcd.setCursor(0, 1);
    lcd.print("ESP8266-SETUP");
    Serial.printf("\n[WIFI] Hotspot '%s' Aktif! Hubungkan HP ke 192.168.4.1\n", WIFI_AP_NAME);
    bipBuzzer(2, 100);
  });

  bool connected = wm.autoConnect(WIFI_AP_NAME);

  if (connected && WiFi.status() == WL_CONNECTED) {
    // Matikan AP & Optimalkan Mode Client Tetap Terhubung
    WiFi.mode(WIFI_STA);
    WiFi.softAPdisconnect(true);
    WiFi.setSleepMode(WIFI_NONE_SLEEP);
    WiFi.setAutoReconnect(true);
    WiFi.persistent(true); // Simpan kredensial permanen di Flash agar tidak keluar Wi-Fi

    Serial.printf("\n[WIFI] Terhubung! SSID: %s | IP: %s\n",
                  WiFi.SSID().c_str(), WiFi.localIP().toString().c_str());

    lcd.clear();
    lcd.setCursor(0, 0);
    lcd.print("WiFi Terhubung!");
    lcd.setCursor(0, 1);
    String ssidName = WiFi.SSID();
    if (ssidName.isEmpty()) ssidName = WiFi.localIP().toString();
    if (ssidName.length() > 16) ssidName = ssidName.substring(0, 16);
    lcd.print(ssidName);
    delay(2000);

    // Sinkron Waktu NTP (Non-blocking background)
    configTime(7 * 3600, 0, "pool.ntp.org", "time.nist.gov");
    Serial.println(F("[NTP] Sinkronisasi jam dimulai..."));
  } else {
    Serial.println(F("\n[WIFI] Mode Offline Standby."));
    lcd.clear();
    lcd.setCursor(0, 0);
    lcd.print("WiFi Offline");
    delay(1000);
  }

  lcd.clear();
  tampilkanLCD(); // Langsung masuk ke layar utama! Tidak ada lagi stuck di Login Firebase
}

// ============================================================
//  RECONNECT WI-FI OTOMATIS TANPA RESET PERANGKAT
// ============================================================
void cekReconnectWiFi() {
  if (WiFi.status() == WL_CONNECTED) return;

  unsigned long sekarang = millis();
  if (sekarang - timerReconnectWiFiMs >= JEDA_RECONNECT_WIFI) {
    timerReconnectWiFiMs = sekarang;
    Serial.println(F("[WIFI] Terputus! Mencoba reconnect menggunakan Wi-Fi tersimpan..."));
    WiFi.reconnect(); // Pakai kredensial tersimpan, tanpa mengubah mode/membatalkan proses konek
    yield();
  }
}

// ============================================================
//  11. LOOP UTAMA (NON-BLOCKING)
// ============================================================
void loop() {
  ESP.wdtFeed();
  unsigned long now = millis();

  // 1. Periksa Tombol Fisik (Real-time responsif setiap loop)
  periksaTombol();
  cekReconnectWiFi();

  // LOG DIAGNOSA tiap 2 detik (lihat di Serial Monitor 115200)
  static unsigned long timerDiag = 0;
  if (now - timerDiag >= 2000UL) {
    timerDiag = now;
    Serial.printf("[DIAG] WiFi=%d heap=%u | D5=%d D6=%d D7=%d (1=lepas) | V=%.1f valid=%d | RELAY: state=%d minta=%d pinD0=%d enabled=%d token=%d\n",
                  WiFi.status(), ESP.getFreeHeap(),
                  digitalRead(PIN_TOMBOL_1), digitalRead(PIN_TOMBOL_2), digitalRead(PIN_TOMBOL_3),
                  tegangan, sensorValid,
                  relayState, requestedPower, digitalRead(PIN_RELAY), relayControlEnabled, !idToken.isEmpty());
  }

  // 2. Baca Sensor PZEM
  if (now - timerPzemMs >= JEDA_PZEM) {
    timerPzemMs = now;
    bacaPZEM();
    periksaTombol();
  }

  // 3. Perbarui Layar LCD (Rotasi otomatis jika tombol tidak sedang ditekan)
  if (!modeTombolAktif && (now - timerLcdMs >= JEDA_LCD)) {
    timerLcdMs = now;
    halamanLcd = (halamanLcd + 1) % 3;
    tampilkanLCD();
  }

  // 4. Komunikasi Cloud Firebase (Telemetri & Kontrol Bergantian)
  if (WiFi.status() == WL_CONNECTED) {
    if (now - timerTelemetriMs >= JEDA_TELEMETRI) {
      timerTelemetriMs = now;
      kirimTelemetriCloud();
      periksaTombol();
      yield();
    } else if (now - timerKontrolMs >= JEDA_KONTROL) {
      timerKontrolMs = now;
      ambilKontrolCloud();
      periksaTombol();
      yield();
    }
  }

  // Jeda yield agar Wi-Fi background task berjalan stabil
  yield();
}
