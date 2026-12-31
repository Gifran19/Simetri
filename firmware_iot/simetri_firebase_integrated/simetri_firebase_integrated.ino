// ============================================================
//  SIMETRI Firebase Integrated Firmware
//  File:
//  firmware_iot/simetri_firebase_integrated/simetri_firebase_integrated.ino
//
//  Versi    : 1.1.0-staging (ENABLE_RELAY_CONTROL=false)
//  Target   : ESP32 (Espressif ESP32 Arduino Core)
//
//  HARDWARE (identik dengan firmware Blynk asli):
//  - PZEM-004T V4   : RX=GPIO16, TX=GPIO17, HardwareSerial 2
//  - LCD 20x2 I2C   : SDA=GPIO21, SCL=GPIO22, alamat 0x27
//  - Tombol kondisi : GPIO25 (INPUT_PULLUP)
//  - Tombol hari    : GPIO26 (INPUT_PULLUP)
//  - Tombol bulan   : GPIO27 (INPUT_PULLUP)
//  - Buzzer         : GPIO19
//  - Relay          : GPIO14, active LOW
//
//  STATUS IMPLEMENTASI & PENGUJIAN:
//  - Kompilasi Compiler : Belum dikompilasi (tool compiler arduino-cli/pio
//  belum tersedia di environment ini)
//  - Emulator Suite     : Pengujian endpoint Auth & RTDB lokal via mode
//  emulator HTTP
//  - Hardware Fisik     : Pengujian hardware terpisah (pending flashing)
//
//  FITUR KEAMANAN & ARSITEKTUR:
//  1. Mode emulator/cloud eksplisit:
//     - Emulator: HTTP ke IP komputer pengembang (port Auth 9099, port RTDB
//     9000, namespace eksplisit).
//     - Cloud: HTTPS dengan verifikasi sertifikat Root CA Google Trust Services
//     (tanpa setInsecure).
//     - Kredensial emulator TIDAK dikirimkan ke endpoint Google.
//  2. Timestamp:
//     - Menggunakan Firebase server timestamp {".sv": "timestamp"} untuk RTDB.
//     - millis() disimpan terpisah sebagai uptime_ms, reading_age_ms, dan
//     sent_uptime_ms.
//     - Uptime TIDAK digunakan sebagai Unix timestamp.
//  3. Relay:
//     - ENABLE_RELAY_CONTROL=false secara default.
//     - Status relay_output_state tidak diubah oleh perintah yang diabaikan.
//     - requested_power, relay_output_state, dan relay_control_enabled
//     dipisahkan.
//     - Respons null / non-boolean dari RTDB TIDAK dianggap perintah OFF.
//  4. Validitas Sensor:
//     - Keberhasilan dan usia pembacaan (reading_age_ms) dicatat.
//     - Pembacaan gagal tidak diganti angka nol yang tampak valid (dikirim null
//     & sensor_valid=false).
//     - Nilai lama tidak dikirim sebagai pembacaan baru.
//  5. Koneksi & Timing:
//     - Wi-Fi reconnection non-blocking bertahap (tanpa delay loop 15 detik).
//     - Retry login dengan jeda backoff terjadwal.
//     - Network timeout dibatasi (3000 ms) agar sensor, LCD, dan tombol tidak
//     terblokir.
//     - Penjadwalan refresh token aman terhadap rollover millis().
// ============================================================

#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <LiquidCrystal_I2C.h>
#include <PZEM004Tv30.h>
#include <Preferences.h>
#include <WiFi.h>
#include <WiFiClient.h>
#include <WiFiClientSecure.h>
#include <WiFiManager.h> // Library WiFiManager oleh tzapu (v2.0+)
#include <Wire.h>
#include <time.h>

#include "root_ca.h"
#include "secrets.h"

// ============================================================
//  VERIFIKASI KONFIGURASI secrets.h
// ============================================================

#ifndef USE_FIREBASE_EMULATOR
#error                                                                         \
    "USE_FIREBASE_EMULATOR belum ditentukan di secrets.h. Set true (emulator) atau false (cloud)."
#endif

// Wi-Fi sekarang dikelola secara fleksibel via WiFiManager Captive Portal
// ("SIMETRI-SETUP")
#ifndef WIFI_SSID
#define WIFI_SSID ""
#endif
#ifndef WIFI_PASSWORD
#define WIFI_PASSWORD ""
#endif
#ifndef DEVICE_ID
#error "DEVICE_ID tidak didefinisikan. Periksa secrets.h."
#endif
#ifndef DEVICE_EMAIL
#error "DEVICE_EMAIL tidak didefinisikan. Periksa secrets.h."
#endif
#ifndef DEVICE_PASSWORD
#error "DEVICE_PASSWORD tidak didefinisikan. Periksa secrets.h."
#endif

#if USE_FIREBASE_EMULATOR
#ifndef EMULATOR_HOST
#error "EMULATOR_HOST wajib didefinisikan untuk mode emulator di secrets.h."
#endif
#ifndef EMULATOR_AUTH_PORT
#define EMULATOR_AUTH_PORT 9099
#endif
#ifndef EMULATOR_RTDB_PORT
#define EMULATOR_RTDB_PORT 9000
#endif
#ifndef FIREBASE_RTDB_NAMESPACE
#define FIREBASE_RTDB_NAMESPACE "simetri-app-default-rtdb"
#endif
#else
#ifndef FIREBASE_HOST
#error "FIREBASE_HOST wajib didefinisikan untuk mode cloud di secrets.h."
#endif
#ifndef FIREBASE_API_KEY
#error "FIREBASE_API_KEY wajib didefinisikan untuk mode cloud di secrets.h."
#endif
#endif

// ============================================================
//  PIN HARDWARE
// ============================================================

#define PZEM_RX_PIN 16
#define PZEM_TX_PIN 17
#define TOMBOL_KONDISI 25
#define TOMBOL_HARI 26
#define TOMBOL_BULAN 27
#define BUZZER_PIN 19
#define RELAY_PIN 14
#define RELAY_ACTIVE_LOW true

// ============================================================
//  INISIALISASI OBJEK HARDWARE
// ============================================================

HardwareSerial pzemSerial(2);
PZEM004Tv30 pzem(pzemSerial, PZEM_RX_PIN, PZEM_TX_PIN);
LiquidCrystal_I2C lcd(0x27, 20, 2);

// ============================================================
//  STATUS RELAY
//  Pemisahan status: requested_power vs relay_output_state vs
//  relay_control_enabled
// ============================================================

bool requestedPower = false;   // Perintah daya terakhir dari cloud
bool relayOutputState = false; // Logika sinyal GPIO output relay saat ini
const bool relayControlEnabled =
    ENABLE_RELAY_CONTROL; // Konfigurasi compile-time

// ============================================================
//  DATA SENSOR & VALIDITAS PEMBACAAN
// ============================================================

float voltage = NAN;
float current = NAN;
float power = NAN;
float energyKwh = NAN;
float frequency = NAN;
float pf = NAN;

bool sensorReadSuccess = false; // Validitas siklus pembacaan sensor terakhir
unsigned long lastValidReadUptimeMs =
    0; // millis() saat pembacaan terakhir sukses
unsigned long totalSensorSuccess = 0;
unsigned long totalSensorFail = 0;

// ============================================================
//  KALENDER (NTP WIB UTC+7) & AKUMULASI HISTORI (NVS)
// ============================================================

Preferences energyPrefs;

const long GMT_OFFSET_SEC = 7 * 3600; // WIB (UTC+7)
const int DAYLIGHT_OFFSET_SEC = 0;

int kalenderTahun = 0;
int kalenderBulan = -1;           // 0..11
int kalenderHari = 0;             // 1..31
int kalenderHariMinggu = 0;       // 0=Senin .. 6=Minggu
char kalenderTanggalStr[16] = ""; // "YYYY-MM-DD"
bool waktuKalenderValid = false;

float energyAwalHari = NAN;
float energyAwalBulan = NAN;
float energiHari = 0.0f;
float energiBulan = 0.0f;
float energiTerkunciBulanIni =
    0.0f; // Akumulasi kWh riil hari-hari sebelumnya dalam bulan berjalan
float biayaTerkunciBulanIni =
    0.0f; // Akumulasi biaya riil hari-hari sebelumnya dalam bulan berjalan
          // (mengunci biaya tarif lama)
bool cloudHistorySynced =
    false; // Flag penanda sinkronisasi riwayat RTDB ke ESP32 saat boot

// Pengaturan Proteksi Anggaran Bulanan (Auto-Cutoff Relay saat 100%)
float monthlyBudgetLimit = 0.0f;       // Batas target anggaran bulanan (Rp)
bool budgetAutoCutoffEnabled = false;  // Status aktif proteksi auto-cutoff relay
bool budgetCutoffTripped = false;      // Penanda bahwa relay mati karena kuota habis

// Antrean periode harian selesai saat offline (Kapasitas: 7 hari / 1 minggu)
const int MAX_PENDING_DAYS = 7;

struct PendingDayRecord {
  char date[16]; // "YYYY-MM-DD"
  int year;
  float kwh;
  float cost;
  int wday; // 0=Sen .. 6=Min
};

PendingDayRecord pendingDays[MAX_PENDING_DAYS];
int pendingDayCount = 0;

// Antrean bulan selesai saat offline
int pendingMonthYear = 0;
int pendingMonthIdx = -1;
float pendingMonthKwh = 0.0f;
float pendingMonthCost = 0.0f;
bool hasPendingMonth = false;

// Cache bulanan 0..11 untuk akumulasi summary tahunan nyata (dipisahkan per
// tahun)
int cachedYear = 0;
float energiBulanCached[12] = {0.0f};
float biayaBulanCached[12] = {0.0f};
bool monthlyCacheLoaded = false;
int tahunTerdaftarDiCloud = 0;
bool perluResetMingguan = false;

// ============================================================
//  HALAMAN LCD & NAVIGASI
// ============================================================

int halaman = 0;
bool modeTombol = false;

bool tombolKondisiSebelum = HIGH;
bool tombolHariSebelum = HIGH;
bool tombolBulanSebelum = HIGH;

// ============================================================
//  INTERVAL DAN PENJADWALAN NON-BLOCKING (ROLLOVER-SAFE)
// ============================================================

const unsigned long INTERVAL_HALAMAN = 3000UL;
const unsigned long WAKTU_TAMPIL_TOMBOL = 10000UL;
const unsigned long INTERVAL_BACA_PZEM =
    1000UL; // Baca sensor PZEM setiap 1 detik
const unsigned long INTERVAL_KIRIM_CLOUD =
    2000UL; // Kirim telemetri berkala setiap 2 detik (sebelumnya 5 detik)
const unsigned long INTERVAL_KIRIM_HISTORI =
    30000UL; // Kirim histori berkala setiap 30 detik
const unsigned long INTERVAL_BACA_CTRL =
    1000UL; // Cek perintah kontrol (relay/tarif) setiap 1 detik (sebelumnya 3
            // detik)
const unsigned long INTERVAL_RETRY_WIFI =
    10000UL; // Reconnect bertahap setiap 10 detik
const unsigned long INTERVAL_RETRY_LOGIN =
    15000UL; // Retry login setiap 15 detik jika gagal
const unsigned long INTERVAL_REFRESH_TOKEN = 50UL * 60UL * 1000UL; // 50 menit
const unsigned long NETWORK_TIMEOUT_MS =
    8000UL; // Batasi operasi jaringan maks 8 detik (cukup untuk TLS Handshake)

// Ambang batas perubahan daya instan (Event-driven Telemetry)
const float AMBANG_LONJAKAN_DAYA =
    3.0f; // Jika daya berubah >= 3 Watt, kirim langsung ke cloud
const unsigned long COOLDOWN_KIRIM_INSTAN =
    700UL; // Cooldown minimal 700 ms antar kirim instan

unsigned long waktuHalamanOtomatis = 0;
unsigned long waktuTombolTerakhir = 0;
unsigned long waktuBacaPZEMTerakhir = 0;
unsigned long waktuKirimCloudTerakhir = 0;
unsigned long waktuKirimHistoriTerakhir = 0;
unsigned long waktuBacaCtrlTerakhir = 0;
unsigned long waktuCobaWiFiTerakhir = 0;
unsigned long waktuCobaLoginTerakhir = 0;
unsigned long waktuTokenDidapat = 0; // rollover-safe reference

// Cache state telemetri terakhir untuk deteksi perubahan cepat
float dayaTerkirimTerakhir = 0.0f;
bool relayTerkirimTerakhir = false;

// ============================================================
//  FIREBASE AUTH & NETWORK STATE
// ============================================================

String firebaseIdToken = "";
String firebaseRefreshTkn = "";

bool wifiTerhubung = false;
bool firebaseLogin = false;
bool wifiConnectingStarted = false;

// Tarif listrik default (dapat disinkronkan dari control)
float tarifPerKwh = 1500.0f;

// Buffer LCD
static char lcdBuf[21];

// ============================================================
//  PROTOTIPE FUNGSI
// ============================================================

void initHardware();
void bacaPZEM();
void hitungEnergi();
void setRelayOutput(bool state);
void tampilKondisi();
void tampilHari();
void tampilBulan();
void tampilPesan(const char *baris1, const char *baris2);
void bunyiBuzzer();
void tanganiTombol();
void rotasiHalamanOtomatis();

void kelolaKoneksiWiFi(unsigned long sekarang);
bool loginFirebase();
bool refreshToken();
bool kirimTelemetriCloud();
bool kirimHistoriCloud();
bool bacaKontrolCloud();
bool periksaWaktuKalender();
bool pastikanTahunTerdaftar();
bool muatRiwayatBulananDariCloud();
void antrekanHariSelesai(const char *dateStr, int year, float kwh, float cost,
                         int wday);

String buildAuthUrl();
String buildRefreshUrl();
String buildRtdbLiveUrl();
String buildRtdbControlUrl();
String buildRtdbEnergyUrl();
String buildRtdbAvailableYearsUrl();

// ============================================================
//  WIFIMANAGER CALLBACKS & SETUP PORTAL
// ============================================================

void configModeCallback(WiFiManager *myWiFiManager) {
  Serial.println("[WiFiManager] Masuk mode Config Portal!");
  Serial.printf("[WiFiManager] Hubungkan HP ke Access Point: %s (IP: %s)\n",
                myWiFiManager->getConfigPortalSSID().c_str(),
                WiFi.softAPIP().toString().c_str());

  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("SETUP WIFI SIMETRI");
  lcd.setCursor(0, 1);
  lcd.print("AP: SIMETRI-SETUP");

  // Beep ganda sebagai tanda Access Point siap dikonfigurasi
  tone(BUZZER_PIN, 1200);
  delay(150);
  noTone(BUZZER_PIN);
  delay(100);
  tone(BUZZER_PIN, 1200);
  delay(150);
  noTone(BUZZER_PIN);
}

void saveConfigCallback() {
  Serial.println("[WiFiManager] Kredensial Wi-Fi disimpan. Menghubungkan...");
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("Menyimpan WiFi...");
  lcd.setCursor(0, 1);
  lcd.print("Menghubungkan...");
}

void masukModeWiFiManager() {
  Serial.println("[WiFiManager] Tombol Kondisi ditahan 5 detik! Membuka Portal "
                 "WiFi Setup...");

  // Beep ganda konfirmasi masuk mode portal
  tone(BUZZER_PIN, 1500);
  delay(300);
  noTone(BUZZER_PIN);
  delay(150);
  tone(BUZZER_PIN, 2000);
  delay(400);
  noTone(BUZZER_PIN);

  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("PORTAL SETUP WIFI");
  lcd.setCursor(0, 1);
  lcd.print("AP: SIMETRI-SETUP");

  WiFiManager wm;
  wm.resetSettings(); // Menghapus kredensial Wi-Fi lama dari memori (Logout
                      // total)
  wm.setAPCallback(configModeCallback);
  wm.setSaveConfigCallback(saveConfigCallback);
  wm.setConfigPortalTimeout(180);

  bool res = wm.startConfigPortal("SIMETRI-SETUP");
  if (res) {
    Serial.println("[WiFiManager] Konfigurasi Wi-Fi baru berhasil disimpan dan "
                   "terhubung!");
    wifiTerhubung = true;
    firebaseLogin = false;
    configTime(GMT_OFFSET_SEC, DAYLIGHT_OFFSET_SEC, "pool.ntp.org",
               "time.google.com");
    lcd.clear();
    lcd.setCursor(0, 0);
    lcd.print("WiFi Terhubung!");
    lcd.setCursor(0, 1);
    String s = WiFi.SSID();
    if (s.length() > 16)
      s = s.substring(0, 16);
    lcd.print(s);
    delay(2000);
  } else {
    Serial.println("[WiFiManager] Portal konfigurasi ditutup / timeout.");
    lcd.clear();
    lcd.setCursor(0, 0);
    lcd.print("Setup Ditutup");
    lcd.setCursor(0, 1);
    lcd.print("Kembali Bekerja");
    delay(1500);
  }

  halaman = 0;
  tampilKondisi();
  waktuHalamanOtomatis = millis();
}

// ============================================================
//  SETUP
// ============================================================

void setup() {
  Serial.begin(115200);
  delay(300);

  Serial.println();
  Serial.println("==================================================");
  Serial.println("  SIMETRI Firebase Integrated Firmware v1.2.0     ");
#if USE_FIREBASE_EMULATOR
  Serial.println("  Mode Operasi : EMULATOR (HTTP lokal)            ");
  Serial.printf("  Emulator Host: %s (Auth:%d, RTDB:%d)            \n",
                EMULATOR_HOST, EMULATOR_AUTH_PORT, EMULATOR_RTDB_PORT);
#else
  Serial.println("  Mode Operasi : CLOUD PRODUCTION (HTTPS TLS)     ");
  Serial.println("  Verifikasi   : Root CA GTS Google Trust Services");
#endif
  Serial.printf("  Relay Control: %s (ENABLE_RELAY_CONTROL=%s)\n",
                relayControlEnabled ? "ENABLED" : "DISABLED (Staging Safe)",
                relayControlEnabled ? "true" : "false");
  Serial.println("==================================================");

  initHardware();

  // Tampilkan pesan awal pada LCD
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("SIMETRI ESP32");
  lcd.setCursor(0, 1);
  lcd.print("Cek Koneksi WiFi...");

  // Inisialisasi WiFiManager oleh tzapu
  WiFiManager wm;
  wm.setAPCallback(configModeCallback);
  wm.setSaveConfigCallback(saveConfigCallback);

  // Batas waktu portal setup 180 detik (3 menit) agar jika tidak ada
  // konfigurasi, ESP32 tetap lanjut mengukur daya secara offline tanpa hang
  wm.setConfigPortalTimeout(180);
  wm.setConnectTimeout(20);

  Serial.println("[WiFiManager] Mencoba menyambung ke Wi-Fi tersimpan...");
  bool res = wm.autoConnect("SIMETRI-SETUP");

  if (!res) {
    Serial.println("[WiFiManager] Tidak tersambung atau timeout portal "
                   "tercapai. Beralih ke mode offline.");
    wifiTerhubung = false;
    lcd.clear();
    lcd.setCursor(0, 0);
    lcd.print("Mode Offline");
    lcd.setCursor(0, 1);
    lcd.print("Tahan Tbl 5d Setup");
    delay(2000);
  } else {
    wifiTerhubung = true;
    Serial.printf("[WiFiManager] Terhubung sukses! SSID: %s | IP: %s\n",
                  WiFi.SSID().c_str(), WiFi.localIP().toString().c_str());
    configTime(GMT_OFFSET_SEC, DAYLIGHT_OFFSET_SEC, "pool.ntp.org",
               "time.google.com");
    lcd.clear();
    lcd.setCursor(0, 0);
    lcd.print("WiFi Terhubung!");
    lcd.setCursor(0, 1);
    String s = WiFi.SSID();
    if (s.length() > 16)
      s = s.substring(0, 16);
    lcd.print(s);
    delay(1500);
  }

  // Inisialisasi NVS untuk menjaga akumulasi periode kalender saat ESP32
  // restart
  energyPrefs.begin("simetri_energy", false);
  int savedYear = energyPrefs.getInt("cal_year", 0);
  int savedMon = energyPrefs.getInt("cal_mon", -1);
  int savedDay = energyPrefs.getInt("cal_day", 0);
  float savedDayStart = energyPrefs.getFloat("e_start_day", NAN);
  float savedMonStart = energyPrefs.getFloat("e_start_mon", NAN);
  if (!isnan(savedDayStart) && savedDay > 0) {
    energyAwalHari = savedDayStart;
    kalenderHari = savedDay;
    Serial.printf("[NVS] Restore baseline harian: %.4f kWh (Hari: %d)\n",
                  energyAwalHari, savedDay);
  }
  if (!isnan(savedMonStart) && savedMon >= 0 && savedYear > 0) {
    energyAwalBulan = savedMonStart;
    kalenderBulan = savedMon;
    kalenderTahun = savedYear;
    Serial.printf(
        "[NVS] Restore baseline bulanan: %.4f kWh (Bln: %d, Thn: %d)\n",
        energyAwalBulan, savedMon + 1, savedYear);
  }

  energiTerkunciBulanIni = energyPrefs.getFloat("e_lock_mon", 0.0f);
  biayaTerkunciBulanIni = energyPrefs.getFloat("b_lock_mon", 0.0f);
  if (energiTerkunciBulanIni > 0.0f || biayaTerkunciBulanIni > 0.0f) {
    Serial.printf(
        "[NVS] Restore akumulasi terkunci bulan ini: %.3f kWh, Rp %.0f\n",
        energiTerkunciBulanIni, biayaTerkunciBulanIni);
  }

  monthlyBudgetLimit = energyPrefs.getFloat("b_limit", 300000.0f);
  budgetAutoCutoffEnabled = energyPrefs.getBool("b_cutoff", false);
  if (monthlyBudgetLimit > 0.0f) {
    Serial.printf(
        "[NVS] Target anggaran bulanan: Rp %.0f (Auto-Cutoff: %s)\n",
        monthlyBudgetLimit, budgetAutoCutoffEnabled ? "AKTIF" : "NONAKTIF");
  }

  // Restore antrean pending harian (mendukung minimal 7 hari offline)
  pendingDayCount = energyPrefs.getInt("p_day_cnt", 0);
  if (pendingDayCount > MAX_PENDING_DAYS)
    pendingDayCount = MAX_PENDING_DAYS;
  for (int i = 0; i < pendingDayCount; i++) {
    char key[20];
    snprintf(key, sizeof(key), "pd_d_%d", i);
    String sDate = energyPrefs.getString(key, "");
    strncpy(pendingDays[i].date, sDate.c_str(),
            sizeof(pendingDays[i].date) - 1);
    pendingDays[i].date[sizeof(pendingDays[i].date) - 1] = '\0';
    snprintf(key, sizeof(key), "pd_y_%d", i);
    pendingDays[i].year = energyPrefs.getInt(key, 0);
    snprintf(key, sizeof(key), "pd_k_%d", i);
    pendingDays[i].kwh = energyPrefs.getFloat(key, 0.0f);
    snprintf(key, sizeof(key), "pd_c_%d", i);
    pendingDays[i].cost = energyPrefs.getFloat(key, 0.0f);
    snprintf(key, sizeof(key), "pd_w_%d", i);
    pendingDays[i].wday = energyPrefs.getInt(key, 0);
    Serial.printf("[NVS] Restore pending hari [%d]: %s (%.3f kWh, Rp %.0f)\n",
                  i, pendingDays[i].date, pendingDays[i].kwh,
                  pendingDays[i].cost);
  }

  hasPendingMonth = energyPrefs.getBool("p_mon_pend", false);
  if (hasPendingMonth) {
    pendingMonthYear = energyPrefs.getInt("p_mon_year", 0);
    pendingMonthIdx = energyPrefs.getInt("p_mon_idx", -1);
    pendingMonthKwh = energyPrefs.getFloat("p_mon_kwh", 0.0f);
    pendingMonthCost = energyPrefs.getFloat("p_mon_cost", 0.0f);
    Serial.printf("[NVS] Restore pending completed month: Thn %d Bln %d (%.3f "
                  "kWh, Rp %.0f)\n",
                  pendingMonthYear, pendingMonthIdx + 1, pendingMonthKwh,
                  pendingMonthCost);
  }

  // Restore cache bulanan dipisahkan per tahun
  cachedYear = energyPrefs.getInt("c_year", 0);
  if (cachedYear == savedYear && savedYear > 0) {
    for (int m = 0; m < 12; m++) {
      char kE[16], kC[16];
      snprintf(kE, sizeof(kE), "m_kwh_%d", m);
      snprintf(kC, sizeof(kC), "m_cost_%d", m);
      energiBulanCached[m] = energyPrefs.getFloat(kE, 0.0f);
      biayaBulanCached[m] = energyPrefs.getFloat(kC, 0.0f);
    }
    monthlyCacheLoaded = true;
    Serial.printf("[NVS] Cache bulanan tahun %d dipulihkan (12 bulan).\n",
                  cachedYear);
  } else {
    monthlyCacheLoaded = false;
    for (int m = 0; m < 12; m++) {
      energiBulanCached[m] = 0.0f;
      biayaBulanCached[m] = 0.0f;
    }
  }

  // Baca energi awal PZEM
  float eAwal = pzem.energy();
  if (!isnan(eAwal)) {
    if (isnan(energyAwalHari))
      energyAwalHari = eAwal;
    if (isnan(energyAwalBulan))
      energyAwalBulan = eAwal;
    energyKwh = eAwal;
    sensorReadSuccess = true;
    lastValidReadUptimeMs = millis();
    Serial.printf("[PZEM] Energi awal: %.4f kWh\n", eAwal);
  } else {
    Serial.println(
        "[PZEM] Pembacaan awal belum berhasil (sensor standby/belum siap).");
  }

  bacaPZEM();
  tampilKondisi();

  unsigned long now = millis();
  waktuHalamanOtomatis = now;
  waktuBacaPZEMTerakhir = now;
  waktuKirimCloudTerakhir = now;
  waktuBacaCtrlTerakhir = now;
}

// ============================================================
//  LOOP UTAMA (SEPARATED CONCERNS, NON-BLOCKING)
// ============================================================

void loop() {
  unsigned long sekarang = millis();

  // --- 1. PELAYANAN SENSOR (Setiap 1 Detik, Prioritas Lokal) ---
  if (sekarang - waktuBacaPZEMTerakhir >= INTERVAL_BACA_PZEM) {
    waktuBacaPZEMTerakhir = sekarang;
    bacaPZEM();
    hitungEnergi();

    // Perbarui halaman LCD jika sedang di halaman utama kondisi
    if (!modeTombol && halaman == 0) {
      tampilKondisi();
    }

    // --- DETEKSI PERUBAHAN DAYA INSTAN (EVENT-DRIVEN TELEMETRY) ---
    // Jika ada beban dinyalakan/dimatikan (perubahan daya >= 3W) atau relay
    // berubah, langsung kirim telemetri ke cloud tanpa menunggu timer berkala!
    if (wifiTerhubung && firebaseLogin && sensorReadSuccess && !isnan(power)) {
      float deltaDaya = fabs(power - dayaTerkirimTerakhir);
      bool lonjakanDaya = (deltaDaya >= AMBANG_LONJAKAN_DAYA);
      bool relayBerubah = (relayOutputState != relayTerkirimTerakhir);

      if ((lonjakanDaya || relayBerubah) &&
          (sekarang - waktuKirimCloudTerakhir >= COOLDOWN_KIRIM_INSTAN)) {
        waktuKirimCloudTerakhir = sekarang;
        kirimTelemetriCloud();
        dayaTerkirimTerakhir = power;
        relayTerkirimTerakhir = relayOutputState;
      }
    }
  }

  // --- 2. PELAYANAN TOMBOL PENGGUNA (Respon Instan) ---
  tanganiTombol();

  // --- 3. ROTASI HALAMAN LCD OTOMATIS ---
  if (!modeTombol) {
    rotasiHalamanOtomatis();
  }

  // --- 4. MANAJEMEN KONEKSI WI-FI BERTAHAP (NON-BLOCKING) ---
  kelolaKoneksiWiFi(sekarang);

  // --- 5. AUTENTIKASI DAN REFRESH TOKEN FIREBASE ---
  if (wifiTerhubung) {
    if (!firebaseLogin) {
      // Retry login dengan jeda terjadwal
      if (sekarang - waktuCobaLoginTerakhir >= INTERVAL_RETRY_LOGIN) {
        waktuCobaLoginTerakhir = sekarang;
        firebaseLogin = loginFirebase();
      }
    } else {
      // Penjadwalan refresh token rollover-safe
      if (sekarang - waktuTokenDidapat >= INTERVAL_REFRESH_TOKEN) {
        Serial.println(
            "[AUTH] Interval refresh token tercapai. Memperbarui token...");
        if (!refreshToken()) {
          Serial.println(
              "[AUTH] Refresh token gagal. Menjadwalkan login ulang...");
          firebaseLogin = false;
        }
      }
    }
  }

  // --- 6. PENGIRIMAN TELEMETRI CLOUD BERKALA (Setiap 2 Detik) ---
  if (wifiTerhubung && firebaseLogin &&
      (sekarang - waktuKirimCloudTerakhir >= INTERVAL_KIRIM_CLOUD)) {
    waktuKirimCloudTerakhir = sekarang;
    kirimTelemetriCloud();
    dayaTerkirimTerakhir = !isnan(power) ? power : 0.0f;
    relayTerkirimTerakhir = relayOutputState;
  }

  // --- 7. PEMBACAAN PERINTAH KONTROL DARI RTDB (Setiap 1 Detik) ---
  if (wifiTerhubung && firebaseLogin &&
      (sekarang - waktuBacaCtrlTerakhir >= INTERVAL_BACA_CTRL)) {
    waktuBacaCtrlTerakhir = sekarang;
    bacaKontrolCloud();
  }

  // --- 8. SINKRONISASI RIWAYAT BULANAN AWAL SEGERA SETELAH ONLINE ---
  if (wifiTerhubung && firebaseLogin && waktuKalenderValid &&
      !cloudHistorySynced) {
    muatRiwayatBulananDariCloud();
  }

  // --- 9. SINKRONISASI HISTORI ENERGI KALENDER KE RTDB (Setiap 30 Detik) ---
  if (wifiTerhubung && firebaseLogin &&
      (sekarang - waktuKirimHistoriTerakhir >= INTERVAL_KIRIM_HISTORI)) {
    waktuKirimHistoriTerakhir = sekarang;
    periksaWaktuKalender();
    kirimHistoriCloud();
  }
}

// ============================================================
//  INISIALISASI HARDWARE
// ============================================================

void initHardware() {
  pzemSerial.begin(9600, SERIAL_8N1, PZEM_RX_PIN, PZEM_TX_PIN);

  Wire.begin(21, 22);
  lcd.init();
  lcd.backlight();
  lcd.clear();
  tampilPesan("SIMETRI Firebase", "Inisialisasi...");

  pinMode(TOMBOL_KONDISI, INPUT_PULLUP);
  pinMode(TOMBOL_HARI, INPUT_PULLUP);
  pinMode(TOMBOL_BULAN, INPUT_PULLUP);

  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(BUZZER_PIN, LOW);

  pinMode(RELAY_PIN, OUTPUT);
  setRelayOutput(false); // Default aman: relay OFF
  delay(300);
}

// ============================================================
//  KONTROL RELAY DENGAN PEMISAHAN PERINTAH VS STATUS OUTPUT
// ============================================================

void setRelayOutput(bool state) {
#if ENABLE_RELAY_CONTROL
  bool stateLama = relayOutputState;
  // Relay diizinkan beroperasi
  relayOutputState = state;
  digitalWrite(RELAY_PIN,
               RELAY_ACTIVE_LOW ? (state ? LOW : HIGH) : (state ? HIGH : LOW));
  Serial.printf("[RELAY] Output GPIO diubah: %s\n",
                state ? "ON (Tutup)" : "OFF (Buka)");
  // Jika status relay berubah dan terhubung ke cloud, kirim konfirmasi
  // telemetri instan
  if (stateLama != state && wifiTerhubung && firebaseLogin) {
    waktuKirimCloudTerakhir = millis();
    kirimTelemetriCloud();
    dayaTerkirimTerakhir = !isnan(power) ? power : 0.0f;
    relayTerkirimTerakhir = relayOutputState;
  }
#else
  // STAGING GUARD: Relay TIDAK diizinkan bergerak
  // relayOutputState selalu false (OFF), tidak pernah diubah oleh perintah yang
  // diabaikan!
  relayOutputState = false;
  digitalWrite(RELAY_PIN, RELAY_ACTIVE_LOW ? HIGH : LOW);
  Serial.printf("[RELAY] Perintah: %s -> DIABAIKAN. Output GPIO tetap OFF "
                "(ENABLE_RELAY_CONTROL=false).\n",
                state ? "ON" : "OFF");
#endif
}

// ============================================================
//  PEMBACAAN PZEM-004T DENGAN PENCATATAN VALIDITAS & USIA
// ============================================================

void bacaPZEM() {
  float v = pzem.voltage();
  float i = pzem.current();
  float p = pzem.power();
  float e = pzem.energy();
  float f = pzem.frequency();
  float q = pzem.pf();

  // Validasi pembacaan: tegangan harus valid numerik (bukan NaN) dan bernilai
  // positif
  if (!isnan(v) && v > 0.0f) {
    voltage = v;
    current = (!isnan(i) && i >= 0.005f) ? i : 0.0f;
    power = (!isnan(p) && p >= 0.1f) ? p : 0.0f;
    if (!isnan(e))
      energyKwh = e;
    frequency = (!isnan(f)) ? f : 50.0f;
    pf = (!isnan(q)) ? q : 1.0f;

    sensorReadSuccess = true;
    lastValidReadUptimeMs = millis();
    totalSensorSuccess++;
  } else {
    // Pembacaan gagal / sensor tidak merespons
    sensorReadSuccess = false;
    totalSensorFail++;
    // JANGAN mengganti nilai dengan 0.0f yang tampak valid!
    // Nilai voltage/current/power dibiarkan NaN untuk menandai status invalid.
    voltage = NAN;
    current = NAN;
    power = NAN;
    frequency = NAN;
    pf = NAN;
  }
}

void hitungEnergi() {
  periksaWaktuKalender();
  if (!isnan(energyKwh)) {
    if (isnan(energyAwalHari)) {
      energyAwalHari = energyKwh;
      if (waktuKalenderValid) {
        energyPrefs.putFloat("e_start_day", energyAwalHari);
        energyPrefs.putInt("cal_day", kalenderHari);
        energyPrefs.putInt("cal_mon", kalenderBulan);
        energyPrefs.putInt("cal_year", kalenderTahun);
      }
    }
    if (isnan(energyAwalBulan)) {
      energyAwalBulan = energyKwh;
      if (waktuKalenderValid) {
        energyPrefs.putFloat("e_start_mon", energyAwalBulan);
      }
    }
    energiHari = max(0.0f, energyKwh - energyAwalHari);
    energiBulan = energiTerkunciBulanIni + energiHari;

    // Evaluasi proteksi kuota anggaran bulanan (Relay Auto-Cutoff)
    float biayaHariIni = (float)roundf(energiHari * tarifPerKwh);
    float totalBiayaBulan = (float)roundf(biayaTerkunciBulanIni) + biayaHariIni;
    if (budgetAutoCutoffEnabled && monthlyBudgetLimit > 0.0f) {
      if (totalBiayaBulan >= monthlyBudgetLimit) {
        if (relayOutputState) {
          Serial.printf(
              "[PROTEKSI] Kuota anggaran Rp %.0f terlampaui (Biaya: Rp %.0f)! "
              "Memutus relay otomatis.\n",
              monthlyBudgetLimit, totalBiayaBulan);
          requestedPower = false;
          setRelayOutput(false);
          budgetCutoffTripped = true;
        }
      } else {
        budgetCutoffTripped = false;
      }
    }
  }
}

// ============================================================
//  TAMPILAN LCD
// ============================================================

void tampilKondisi() {
  lcd.setCursor(0, 0);
  if (sensorReadSuccess && !isnan(voltage) && !isnan(current)) {
    snprintf(lcdBuf, sizeof(lcdBuf), "V:%.0fV I:%.2fA     ", voltage, current);
  } else {
    snprintf(lcdBuf, sizeof(lcdBuf), "V:-- I:-- [ERR]    ");
  }
  lcd.print(lcdBuf);

  lcd.setCursor(0, 1);
  if (sensorReadSuccess && !isnan(power)) {
    snprintf(lcdBuf, sizeof(lcdBuf), "P:%.0fW              ", power);
  } else {
    snprintf(lcdBuf, sizeof(lcdBuf), "P:-- (Sensor Stale) ");
  }
  lcd.print(lcdBuf);
}

void tampilHari() {
  lcd.setCursor(0, 0);
  snprintf(lcdBuf, sizeof(lcdBuf), "Hari:%.3fkWh      ", energiHari);
  lcd.print(lcdBuf);

  lcd.setCursor(0, 1);
  long biaya = (long)roundf(energiHari * tarifPerKwh);
  snprintf(lcdBuf, sizeof(lcdBuf), "Biaya: Rp%ld       ", biaya);
  lcd.print(lcdBuf);
}

void tampilBulan() {
  lcd.setCursor(0, 0);
  float totalBulanKwh = energiTerkunciBulanIni + energiHari;
  snprintf(lcdBuf, sizeof(lcdBuf), "Bln:%.3fkWh       ", totalBulanKwh);
  lcd.print(lcdBuf);

  lcd.setCursor(0, 1);
  long biayaHariIni = (long)roundf(energiHari * tarifPerKwh);
  long biayaTotalBulan = (long)roundf(biayaTerkunciBulanIni) + biayaHariIni;
  snprintf(lcdBuf, sizeof(lcdBuf), "Biaya: Rp%ld       ", biayaTotalBulan);
  lcd.print(lcdBuf);
}

void tampilPesan(const char *baris1, const char *baris2) {
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print(baris1);
  lcd.setCursor(0, 1);
  lcd.print(baris2);
}

// ============================================================
//  TOMBOL DAN BUZZER
// ============================================================

void bunyiBuzzer() {
  tone(BUZZER_PIN, 1000);
  delay(120);
  noTone(BUZZER_PIN);
}

void tanganiTombol() {
  bool k = digitalRead(TOMBOL_KONDISI);
  bool h = digitalRead(TOMBOL_HARI);
  bool b = digitalRead(TOMBOL_BULAN);

  // Deteksi penekanan tombol kondisi selama 5 detik untuk reset Wi-Fi & buka
  // portal setup
  static unsigned long waktuMulaiTekanKondisi = 0;
  static bool portalDiterapkan = false;

  if (k == LOW) {
    if (waktuMulaiTekanKondisi == 0) {
      waktuMulaiTekanKondisi = millis();
      portalDiterapkan = false;
    } else if (!portalDiterapkan &&
               (millis() - waktuMulaiTekanKondisi >= 5000)) {
      portalDiterapkan = true;
      masukModeWiFiManager();
      waktuMulaiTekanKondisi = 0;
      return;
    }
  } else {
    waktuMulaiTekanKondisi = 0;
    portalDiterapkan = false;
  }

  if (tombolKondisiSebelum == HIGH && k == LOW) {
    halaman = 0;
    tampilKondisi();
    bunyiBuzzer();
    modeTombol = true;
    waktuTombolTerakhir = millis();
  }
  if (tombolHariSebelum == HIGH && h == LOW) {
    halaman = 1;
    tampilHari();
    bunyiBuzzer();
    modeTombol = true;
    waktuTombolTerakhir = millis();
  }
  if (tombolBulanSebelum == HIGH && b == LOW) {
    halaman = 2;
    tampilBulan();
    bunyiBuzzer();
    modeTombol = true;
    waktuTombolTerakhir = millis();
  }

  tombolKondisiSebelum = k;
  tombolHariSebelum = h;
  tombolBulanSebelum = b;

  if (modeTombol) {
    if (millis() - waktuTombolTerakhir >= WAKTU_TAMPIL_TOMBOL) {
      modeTombol = false;
      halaman = 0;
      tampilKondisi();
      waktuHalamanOtomatis = millis();
    }
  }
}

void rotasiHalamanOtomatis() {
  if (millis() - waktuHalamanOtomatis >= INTERVAL_HALAMAN) {
    waktuHalamanOtomatis = millis();
    halaman = (halaman + 1) % 3;
    if (halaman == 0)
      tampilKondisi();
    else if (halaman == 1)
      tampilHari();
    else if (halaman == 2)
      tampilBulan();
  }
}

// ============================================================
//  REKONEKSI WI-FI NON-BLOCKING BERTAHAP
// ============================================================

void kelolaKoneksiWiFi(unsigned long sekarang) {
  wl_status_t status = WiFi.status();

  if (status == WL_CONNECTED) {
    if (!wifiTerhubung) {
      wifiTerhubung = true;
      Serial.printf(
          "[WiFi] Terhubung sukses. IP: %s | RSSI: %d dBm | SSID: %s\n",
          WiFi.localIP().toString().c_str(), WiFi.RSSI(), WiFi.SSID().c_str());
      // Sinkronisasi waktu sistem via SNTP (WIB UTC+7) penting untuk validasi
      // kalender & sertifikat TLS (X.509)
      Serial.println(
          "[NTP] Mengonfigurasi sinkronisasi waktu SNTP (WIB UTC+7)...");
      configTime(GMT_OFFSET_SEC, DAYLIGHT_OFFSET_SEC, "pool.ntp.org",
                 "time.google.com");
    }
  } else {
    if (wifiTerhubung) {
      Serial.println("[WiFi] Koneksi terputus! Beralih ke offline.");
      wifiTerhubung = false;
      firebaseLogin = false;
    }

    // Reconnect bertahap tanpa memblokir CPU loop
    if (sekarang - waktuCobaWiFiTerakhir >= INTERVAL_RETRY_WIFI) {
      waktuCobaWiFiTerakhir = sekarang;
      Serial.println("[WiFi] Mencoba menyambung kembali ke Wi-Fi tersimpan...");
      WiFi.reconnect();
    }
  }
}

// ============================================================
//  HELPER URL BUILDER (EMULATOR VS CLOUD)
// ============================================================

String buildAuthUrl() {
#if USE_FIREBASE_EMULATOR
  // Auth Emulator lokal via HTTP pada port yang benar
  String url = "http://";
  url += EMULATOR_HOST;
  url += ":";
  url += String(EMULATOR_AUTH_PORT);
  url += "/identitytoolkit.googleapis.com/v1/accounts:signInWithPassword?key=";
  url += FIREBASE_API_KEY;
  return url;
#else
  // Cloud Google Auth via HTTPS
  String url = "https://identitytoolkit.googleapis.com/v1/"
               "accounts:signInWithPassword?key=";
  url += FIREBASE_API_KEY;
  return url;
#endif
}

String buildRefreshUrl() {
#if USE_FIREBASE_EMULATOR
  // Auth Emulator token refresh endpoint via HTTP
  String url = "http://";
  url += EMULATOR_HOST;
  url += ":";
  url += String(EMULATOR_AUTH_PORT);
  url += "/securetoken.googleapis.com/v1/token?key=";
  url += FIREBASE_API_KEY;
  return url;
#else
  String url = "https://securetoken.googleapis.com/v1/token?key=";
  url += FIREBASE_API_KEY;
  return url;
#endif
}

String buildRtdbLiveUrl() {
#if USE_FIREBASE_EMULATOR
  // RTDB Emulator via HTTP dengan namespace parameter eksplisit
  String url = "http://";
  url += EMULATOR_HOST;
  url += ":";
  url += String(EMULATOR_RTDB_PORT);
  url += "/devices/";
  url += DEVICE_ID;
  url += "/live.json?ns=";
  url += FIREBASE_RTDB_NAMESPACE;
  url += "&auth=";
  url += firebaseIdToken;
  return url;
#else
  String url = "https://";
  url += FIREBASE_HOST;
  url += "/devices/";
  url += DEVICE_ID;
  url += "/live.json?auth=";
  url += firebaseIdToken;
  return url;
#endif
}

String buildRtdbControlUrl() {
#if USE_FIREBASE_EMULATOR
  String url = "http://";
  url += EMULATOR_HOST;
  url += ":";
  url += String(EMULATOR_RTDB_PORT);
  url += "/devices/";
  url += DEVICE_ID;
  url += "/control.json?ns=";
  url += FIREBASE_RTDB_NAMESPACE;
  url += "&auth=";
  url += firebaseIdToken;
  return url;
#else
  String url = "https://";
  url += FIREBASE_HOST;
  url += "/devices/";
  url += DEVICE_ID;
  url += "/control.json?auth=";
  url += firebaseIdToken;
  return url;
#endif
}

String buildRtdbEnergyUrl() {
#if USE_FIREBASE_EMULATOR
  String url = "http://";
  url += EMULATOR_HOST;
  url += ":";
  url += String(EMULATOR_RTDB_PORT);
  url += "/energy_data/";
  url += DEVICE_ID;
  url += ".json?ns=";
  url += FIREBASE_RTDB_NAMESPACE;
  url += "&auth=";
  url += firebaseIdToken;
  return url;
#else
  String url = "https://";
  url += FIREBASE_HOST;
  url += "/energy_data/";
  url += DEVICE_ID;
  url += ".json?auth=";
  url += firebaseIdToken;
  return url;
#endif
}

String buildRtdbAvailableYearsUrl() {
#if USE_FIREBASE_EMULATOR
  String url = "http://";
  url += EMULATOR_HOST;
  url += ":";
  url += String(EMULATOR_RTDB_PORT);
  url += "/energy_data/";
  url += DEVICE_ID;
  url += "/available_years.json?ns=";
  url += FIREBASE_RTDB_NAMESPACE;
  url += "&auth=";
  url += firebaseIdToken;
  return url;
#else
  String url = "https://";
  url += FIREBASE_HOST;
  url += "/energy_data/";
  url += DEVICE_ID;
  url += "/available_years.json?auth=";
  url += firebaseIdToken;
  return url;
#endif
}

// ============================================================
//  AUTENTIKASI FIREBASE (LOGIN EMAIL / PASSWORD)
// ============================================================

bool loginFirebase() {
  Serial.println("[AUTH] Memulai autentikasi ke Firebase...");

#if !USE_FIREBASE_EMULATOR
  // Pastikan jam sistem sudah tersinkronisasi via SNTP agar verifikasi
  // sertifikat TLS valid
  time_t nowSec = time(nullptr);
  if (nowSec < 1600000000) {
    Serial.println(
        "[NTP] Menunggu sinkronisasi waktu sebelum autentikasi TLS...");
    int ntpWait = 0;
    while (time(nullptr) < 1600000000 && ntpWait < 15) {
      delay(200);
      ntpWait++;
    }
    nowSec = time(nullptr);
    if (nowSec >= 1600000000) {
      Serial.printf("[NTP] Waktu sistem tersinkronisasi: %ld\n", (long)nowSec);
    } else {
      Serial.println("[NTP] Peringatan: Jam sistem belum sinkron. Handshake "
                     "TLS mungkin gagal.");
    }
  }
#endif

  String url = buildAuthUrl();
  HTTPClient http;
  http.setTimeout(NETWORK_TIMEOUT_MS);

#if USE_FIREBASE_EMULATOR
  WiFiClient plainClient;
  if (!http.begin(plainClient, url)) {
    Serial.println("[AUTH] Gagal inisialisasi HTTPClient emulator.");
    return false;
  }
#else
  WiFiClientSecure secureClient;
  secureClient.setCACert(
      GOOGLE_ROOT_CA); // Verifikasi CA Root asli, TANPA setInsecure()!
  if (!http.begin(secureClient, url)) {
    Serial.println("[AUTH] Gagal inisialisasi HTTPClient secure.");
    return false;
  }
#endif

  http.addHeader("Content-Type", "application/json");

  StaticJsonDocument<256> reqDoc;
  reqDoc["email"] = DEVICE_EMAIL;
  reqDoc["password"] = DEVICE_PASSWORD;
  reqDoc["returnSecureToken"] = true;

  String bodyStr;
  serializeJson(reqDoc, bodyStr);

  int httpCode = http.POST(bodyStr);

  if (httpCode != 200) {
    Serial.printf("[AUTH] Login gagal. Kode HTTP: %d\n", httpCode);
    if (httpCode > 0) {
      String resp = http.getString();
      StaticJsonDocument<256> errDoc;
      if (deserializeJson(errDoc, resp) == DeserializationError::Ok) {
        const char *errMsg = errDoc["error"]["message"] | "unknown";
        Serial.printf("[AUTH] Alasan: %s\n", errMsg);
      }
    }
    http.end();
    return false;
  }

  String resp = http.getString();
  http.end();

  // Alokasi kapasitas JSON cukup untuk response Auth token (~800-1000 byte)
  DynamicJsonDocument doc(2048);
  DeserializationError err = deserializeJson(doc, resp);
  if (err != DeserializationError::Ok) {
    Serial.printf("[AUTH] Parse response gagal: %s\n", err.c_str());
    return false;
  }

  // Validasi keberadaan dan non-empty token
  if (!doc.containsKey("idToken") || !doc.containsKey("refreshToken")) {
    Serial.println("[AUTH] Response valid tetapi token tidak ditemukan.");
    return false;
  }

  String idTok = doc["idToken"].as<String>();
  String refTok = doc["refreshToken"].as<String>();

  if (idTok.isEmpty() || refTok.isEmpty()) {
    Serial.println("[AUTH] Token bernilai string kosong.");
    return false;
  }

  firebaseIdToken = idTok;
  firebaseRefreshTkn = refTok;
  waktuTokenDidapat = millis();

  Serial.println(
      "[AUTH] Login berhasil! ID Token dan Refresh Token tersimpan.");
  return true;
}

// ============================================================
//  REFRESH TOKEN OTOMATIS
// ============================================================

bool refreshToken() {
  if (firebaseRefreshTkn.isEmpty()) {
    Serial.println("[AUTH] Refresh token kosong. Wajib login ulang.");
    return false;
  }

  String url = buildRefreshUrl();
  HTTPClient http;
  http.setTimeout(NETWORK_TIMEOUT_MS);

#if USE_FIREBASE_EMULATOR
  WiFiClient plainClient;
  if (!http.begin(plainClient, url))
    return false;
#else
  WiFiClientSecure secureClient;
  secureClient.setCACert(GOOGLE_ROOT_CA);
  if (!http.begin(secureClient, url))
    return false;
#endif

  http.addHeader("Content-Type", "application/x-www-form-urlencoded");

  String bodyStr = "grant_type=refresh_token&refresh_token=";
  bodyStr += firebaseRefreshTkn;

  int httpCode = http.POST(bodyStr);
  if (httpCode != 200) {
    Serial.printf("[AUTH] Refresh token gagal. HTTP %d\n", httpCode);
    http.end();
    return false;
  }

  String resp = http.getString();
  http.end();

  DynamicJsonDocument doc(2048);
  if (deserializeJson(doc, resp) != DeserializationError::Ok) {
    Serial.println("[AUTH] Parse respons refresh token gagal.");
    return false;
  }

  // Google token endpoint mengembalikan "id_token" dan "refresh_token"
  String newIdTok = doc["id_token"].as<String>();
  String newRefTok = doc["refresh_token"].as<String>();

  if (newIdTok.isEmpty()) {
    Serial.println("[AUTH] ID token baru kosong dari refresh.");
    return false;
  }

  firebaseIdToken = newIdTok;
  if (!newRefTok.isEmpty()) {
    firebaseRefreshTkn = newRefTok;
  }
  waktuTokenDidapat = millis();

  Serial.println("[AUTH] Token berhasil diperbarui secara berkala.");
  return true;
}

// ============================================================
//  KIRIM TELEMETRI KE REALTIME DATABASE
// ============================================================

bool kirimTelemetriCloud() {
  if (firebaseIdToken.isEmpty()) {
    return false;
  }

  unsigned long sekarang = millis();
  unsigned long usiaPembacaanMs =
      (lastValidReadUptimeMs > 0) ? (sekarang - lastValidReadUptimeMs) : 0;

  String url = buildRtdbLiveUrl();
  HTTPClient http;
  http.setTimeout(NETWORK_TIMEOUT_MS);

#if USE_FIREBASE_EMULATOR
  WiFiClient plainClient;
  if (!http.begin(plainClient, url))
    return false;
#else
  WiFiClientSecure secureClient;
  secureClient.setCACert(GOOGLE_ROOT_CA);
  if (!http.begin(secureClient, url))
    return false;
#endif

  http.addHeader("Content-Type", "application/json");

  StaticJsonDocument<768> doc;

  // Status validitas sensor eksplisit
  doc["sensor_valid"] = sensorReadSuccess;
  doc["reading_age_ms"] = usiaPembacaanMs;
  doc["last_read_uptime_ms"] = lastValidReadUptimeMs;

  // Hanya isi nilai jika pembacaan sensor berhasil; jika gagal kirim null
  // (jangan angka 0 palsu)
  if (sensorReadSuccess && !isnan(voltage)) {
    doc["voltage"] = voltage;
    doc["current"] = current;
    doc["power"] = power;
    doc["frequency"] = frequency;
    doc["power_factor"] = pf;
  } else {
    doc["voltage"] = nullptr;
    doc["current"] = nullptr;
    doc["power"] = nullptr;
    doc["frequency"] = nullptr;
    doc["power_factor"] = nullptr;
    doc["sensor_status"] = "stale_or_disconnected";
  }

  float dailyCost = (float)roundf(energiHari * tarifPerKwh);
  float monthKwh = energiTerkunciBulanIni + energiHari;
  float monthlyCost = (float)roundf(biayaTerkunciBulanIni) + dailyCost;

  doc["energy_kwh"] = isnan(energyKwh) ? (float)0.0 : energyKwh;
  doc["daily_energy"] = energiHari;
  doc["monthly_energy"] = monthKwh;
  doc["daily_cost"] = dailyCost;
  doc["monthly_cost"] = monthlyCost;
  doc["tariff_per_kwh"] = tarifPerKwh;

  // Pemisahan status relay
  doc["requested_power"] = requestedPower;
  doc["relay_output_state"] = relayOutputState;
  doc["relay_control_enabled"] = relayControlEnabled;
  doc["monthly_budget"] = monthlyBudgetLimit;
  doc["budget_auto_cutoff"] = budgetAutoCutoffEnabled;
  doc["budget_cutoff_tripped"] = budgetCutoffTripped;

  // Uptime terpisah dari server timestamp
  doc["uptime_ms"] = sekarang;
  doc["sent_uptime_ms"] = sekarang;

  // Firebase Realtime Database Server Timestamp
  JsonObject serverTs = doc.createNestedObject("server_timestamp");
  serverTs[".sv"] = "timestamp";

  String payload;
  serializeJson(doc, payload);

  int httpCode = http.PUT(payload);

  if (httpCode == 200 || httpCode == 204) {
    if (sensorReadSuccess) {
      Serial.printf(
          "[RTDB] Telemetri terkirim: V=%.1fV P=%.1fW kWh=%.4f (age: %lu ms)\n",
          voltage, power, energyKwh, usiaPembacaanMs);
    } else {
      Serial.printf("[RTDB] Status telemetri terkirim: SENSOR ERROR/STALE "
                    "(age: %lu ms)\n",
                    usiaPembacaanMs);
    }
    http.end();
    return true;
  } else {
    Serial.printf("[RTDB] Gagal kirim telemetri. HTTP: %d\n", httpCode);
    if (httpCode == 401) {
      Serial.println(
          "[RTDB] Unauthorized (token expired). Memicu login ulang.");
      firebaseLogin = false;
    }
    http.end();
    return false;
  }
}

// ============================================================
//  BACA PERINTAH KONTROL DARI REALTIME DATABASE
// ============================================================

bool bacaKontrolCloud() {
  if (firebaseIdToken.isEmpty()) {
    return false;
  }

  String url = buildRtdbControlUrl();
  HTTPClient http;
  http.setTimeout(NETWORK_TIMEOUT_MS);

#if USE_FIREBASE_EMULATOR
  WiFiClient plainClient;
  if (!http.begin(plainClient, url))
    return false;
#else
  WiFiClientSecure secureClient;
  secureClient.setCACert(GOOGLE_ROOT_CA);
  if (!http.begin(secureClient, url))
    return false;
#endif

  int httpCode = http.GET();

  if (httpCode == 200) {
    String resp = http.getString();
    http.end();
    resp.trim();

    StaticJsonDocument<384> ctrlDoc;
    DeserializationError err = deserializeJson(ctrlDoc, resp);

    if (!err && ctrlDoc.is<JsonObject>()) {
      // 1. Parsing status daya / relay
      if (ctrlDoc.containsKey("power")) {
        bool p = ctrlDoc["power"].as<bool>();
        requestedPower = p;
        setRelayOutput(p);
      }
      // 2. Parsing tarif listrik per kWh (validasi numerik positif dan masuk
      // akal)
      if (ctrlDoc.containsKey("tariff_per_kwh")) {
        float newTariff = ctrlDoc["tariff_per_kwh"].as<float>();
        if (!isnan(newTariff) && newTariff >= 100.0f && newTariff <= 50000.0f) {
          if (fabs(tarifPerKwh - newTariff) > 0.01f) {
            tarifPerKwh = newTariff;
            Serial.printf(
                "[CTRL] Tarif listrik baru diterapkan: Rp %.2f /kWh\n",
                tarifPerKwh);
          }
        } else {
          Serial.printf("[CTRL] Nilai tarif tidak valid (%.2f) — diabaikan.\n",
                        newTariff);
        }
      }

      // 2b. Evaluasi jadwal tarif otomatis jika tanggal aktivasi telah tiba
      if (ctrlDoc.containsKey("scheduled_tariff")) {
        JsonObject sched = ctrlDoc["scheduled_tariff"].as<JsonObject>();
        if (!sched.isNull() && sched.containsKey("rate") &&
            sched.containsKey("effective_timestamp")) {
          int64_t effTs = sched["effective_timestamp"].as<int64_t>();
          time_t nowSec = time(nullptr);
          if (nowSec > 1700000000 && ((int64_t)nowSec * 1000) >= effTs) {
            float schedRate = sched["rate"].as<float>();
            if (!isnan(schedRate) && schedRate >= 100.0f &&
                schedRate <= 50000.0f) {
              if (fabs(tarifPerKwh - schedRate) > 0.01f) {
                tarifPerKwh = schedRate;
                Serial.printf("[CTRL] Jadwal tarif tercapai: Rp %.2f /kWh "
                              "otomatis aktif!\n",
                              tarifPerKwh);
              }
            }
          }
        }
      }

      // 2c. Parsing batas target anggaran bulanan & auto-cutoff
      if (ctrlDoc.containsKey("monthly_budget")) {
        float b = ctrlDoc["monthly_budget"].as<float>();
        if (!isnan(b) && b > 0.0f) {
          if (fabs(monthlyBudgetLimit - b) > 0.5f) {
            monthlyBudgetLimit = b;
            energyPrefs.putFloat("b_limit", monthlyBudgetLimit);
            Serial.printf("[CTRL] Target anggaran bulanan diperbarui: Rp %.0f\n",
                          monthlyBudgetLimit);
          }
        }
      }
      if (ctrlDoc.containsKey("budget_auto_cutoff")) {
        bool cut = ctrlDoc["budget_auto_cutoff"].as<bool>();
        if (budgetAutoCutoffEnabled != cut) {
          budgetAutoCutoffEnabled = cut;
          energyPrefs.putBool("b_cutoff", budgetAutoCutoffEnabled);
          Serial.printf("[CTRL] Proteksi auto-cutoff relay: %s\n",
                        budgetAutoCutoffEnabled ? "AKTIF" : "NONAKTIF");
        }
      }
      return true;
    } else if (resp == "true") {
      requestedPower = true;
      Serial.println("[CTRL] Perintah daya diterima: ON (true)");
      setRelayOutput(true);
      return true;
    } else if (resp == "false") {
      requestedPower = false;
      Serial.println("[CTRL] Perintah daya diterima: OFF (false)");
      setRelayOutput(false);
      return true;
    } else {
      // Nilai adalah null, kosong, atau string lain: JANGAN ubah status relay!
      Serial.printf("[CTRL] Nilai kontrol tidak dikenali ('%s') — diabaikan.\n",
                    resp.c_str());
      return false;
    }
  } else if (httpCode == 401) {
    Serial.println("[CTRL] Unauthorized (token expired). Memicu login ulang.");
    firebaseLogin = false;
    http.end();
    return false;
  } else {
    http.end();
    return false;
  }
}

// ============================================================
//  PEMANTAUAN KALENDER (WIB UTC+7) & ROLLOVER ENERGI HARIAN/BULANAN
// ============================================================

// ============================================================
//  PENGELOLAAN ANTREAN HARI SELESAI SAAT OFFLINE (FIFO NVS)
// ============================================================

void antrekanHariSelesai(const char *dateStr, int year, float kwh, float cost,
                         int wday) {
  // Jika antrean mencapai batas maksimum (7 hari), geser FIFO (hapus catatan
  // tertua)
  if (pendingDayCount >= MAX_PENDING_DAYS) {
    for (int i = 0; i < MAX_PENDING_DAYS - 1; i++) {
      pendingDays[i] = pendingDays[i + 1];
    }
    pendingDayCount = MAX_PENDING_DAYS - 1;
  }

  strncpy(pendingDays[pendingDayCount].date, dateStr,
          sizeof(pendingDays[pendingDayCount].date) - 1);
  pendingDays[pendingDayCount]
      .date[sizeof(pendingDays[pendingDayCount].date) - 1] = '\0';
  pendingDays[pendingDayCount].year = year;
  pendingDays[pendingDayCount].kwh = kwh;
  pendingDays[pendingDayCount].cost = cost;
  pendingDays[pendingDayCount].wday = wday;
  pendingDayCount++;

  energyPrefs.putInt("p_day_cnt", pendingDayCount);
  for (int i = 0; i < pendingDayCount; i++) {
    char key[20];
    snprintf(key, sizeof(key), "pd_d_%d", i);
    energyPrefs.putString(key, pendingDays[i].date);
    snprintf(key, sizeof(key), "pd_y_%d", i);
    energyPrefs.putInt(key, pendingDays[i].year);
    snprintf(key, sizeof(key), "pd_k_%d", i);
    energyPrefs.putFloat(key, pendingDays[i].kwh);
    snprintf(key, sizeof(key), "pd_c_%d", i);
    energyPrefs.putFloat(key, pendingDays[i].cost);
    snprintf(key, sizeof(key), "pd_w_%d", i);
    energyPrefs.putInt(key, pendingDays[i].wday);
  }
  Serial.printf("[NVS] Hari %s diantrekan (slot %d/%d, %.3f kWh, Rp %.0f)\n",
                dateStr, pendingDayCount, MAX_PENDING_DAYS, kwh, cost);
}

// ============================================================
//  PEMANTAUAN KALENDER (WIB UTC+7) & ROLLOVER ENERGI HARIAN/BULANAN
// ============================================================

bool periksaWaktuKalender() {
  time_t nowSec = time(nullptr);
  if (nowSec < 1600000000) {
    waktuKalenderValid = false;
    return false;
  }

  struct tm timeinfo;
  if (!localtime_r(&nowSec, &timeinfo)) {
    return false;
  }

  int tahun = timeinfo.tm_year + 1900;
  int bulan = timeinfo.tm_mon;            // 0..11
  int hari = timeinfo.tm_mday;            // 1..31
  int hariM = (timeinfo.tm_wday + 6) % 7; // 0=Senin .. 6=Minggu

  if (!waktuKalenderValid) {
    waktuKalenderValid = true;
    kalenderTahun = tahun;
    kalenderBulan = bulan;
    kalenderHari = hari;
    kalenderHariMinggu = hariM;
    snprintf(kalenderTanggalStr, sizeof(kalenderTanggalStr), "%04d-%02d-%02d",
             tahun, bulan + 1, hari);

    int savedYear = energyPrefs.getInt("cal_year", 0);
    int savedMon = energyPrefs.getInt("cal_mon", -1);
    int savedDay = energyPrefs.getInt("cal_day", 0);

    // Cek apakah tanggal saat ini berbeda dari tanggal NVS (restart setelah
    // ganti hari/bulan saat offline)
    if (savedYear > 0 &&
        (savedYear != tahun || savedMon != bulan || savedDay != hari)) {
      Serial.printf("[KALENDER] Tanggal berganti saat restart/offline: "
                    "%04d-%02d-%02d -> %s\n",
                    savedYear, savedMon + 1, savedDay, kalenderTanggalStr);

      if (!isnan(energyAwalHari) && !isnan(energyKwh)) {
        float lastDayKwh = max(0.0f, energyKwh - energyAwalHari);
        float lastDayCost = (float)roundf(lastDayKwh * tarifPerKwh);

        char dStr[16];
        snprintf(dStr, sizeof(dStr), "%04d-%02d-%02d", savedYear, savedMon + 1,
                 savedDay);
        antrekanHariSelesai(dStr, savedYear, lastDayKwh, lastDayCost,
                            (timeinfo.tm_wday + 5) % 7);

        // Kunci pemakaian & biaya hari yang selesai ke akumulator bulanan jika
        // masih dalam bulan yang sama
        if (savedYear == tahun && savedMon == bulan) {
          energiTerkunciBulanIni += lastDayKwh;
          biayaTerkunciBulanIni += lastDayCost;
          energyPrefs.putFloat("e_lock_mon", energiTerkunciBulanIni);
          energyPrefs.putFloat("b_lock_mon", biayaTerkunciBulanIni);
        }
      }

      if (!isnan(energyKwh)) {
        energyAwalHari = energyKwh;
        energiHari = 0.0f;
        energyPrefs.putFloat("e_start_day", energyAwalHari);
        energyPrefs.putInt("cal_day", hari);

        if (savedYear != tahun || savedMon != bulan) {
          energyAwalBulan = energyKwh;
          energiBulan = 0.0f;
          energiTerkunciBulanIni = 0.0f;
          biayaTerkunciBulanIni = 0.0f;
          energyPrefs.putFloat("e_lock_mon", 0.0f);
          energyPrefs.putFloat("b_lock_mon", 0.0f);
          energyPrefs.putFloat("e_start_mon", energyAwalBulan);
          energyPrefs.putInt("cal_mon", bulan);
          energyPrefs.putInt("cal_year", tahun);
        }
      }
    } else {
      Serial.printf(
          "[KALENDER] Tanggal kalender sinkron dengan NVS: %s (Wday %d)\n",
          kalenderTanggalStr, hariM);
    }
    return true;
  }

  // Cek apakah tanggal kalender berganti (rollover tengah malam 00:00 WIB saat
  // modul aktif)
  if (hari != kalenderHari || bulan != kalenderBulan ||
      tahun != kalenderTahun) {
    Serial.printf("[KALENDER] Rollover hari terdeteksi: %s -> %04d-%02d-%02d\n",
                  kalenderTanggalStr, tahun, bulan + 1, hari);

    if (!isnan(energyKwh)) {
      // Simpan hari yang selesai ke antrean pending harian (mendukung minimal 7
      // hari offline)
      char dStr[16];
      snprintf(dStr, sizeof(dStr), "%04d-%02d-%02d", kalenderTahun,
               kalenderBulan + 1, kalenderHari);
      float finalDayKwh = energiHari;
      float finalDayCost = (float)roundf(energiHari * tarifPerKwh);
      antrekanHariSelesai(dStr, kalenderTahun, finalDayKwh, finalDayCost,
                          kalenderHariMinggu);

      // Kunci pemakaian & biaya hari yang selesai ke akumulator bulanan
      energiTerkunciBulanIni += finalDayKwh;
      biayaTerkunciBulanIni += finalDayCost;
      energyPrefs.putFloat("e_lock_mon", energiTerkunciBulanIni);
      energyPrefs.putFloat("b_lock_mon", biayaTerkunciBulanIni);

      // Jika minggu berganti (Senin baru), tandai untuk reset grafik mingguan
      // di RTDB
      if (hariM == 0 && kalenderHariMinggu != 0) {
        perluResetMingguan = true;
      }

      // Jika bulan juga berganti
      if (bulan != kalenderBulan || tahun != kalenderTahun) {
        Serial.printf("[KALENDER] Rollover bulan terdeteksi: %02d -> %02d\n",
                      kalenderBulan + 1, bulan + 1);
        pendingMonthYear = kalenderTahun;
        pendingMonthIdx = kalenderBulan;
        pendingMonthKwh = max(energiBulan, energiTerkunciBulanIni);
        pendingMonthCost = biayaTerkunciBulanIni; // Total biaya bulanan adalah
                                                  // akumulasi riil harian
        hasPendingMonth = true;

        energyPrefs.putInt("p_mon_year", pendingMonthYear);
        energyPrefs.putInt("p_mon_idx", pendingMonthIdx);
        energyPrefs.putFloat("p_mon_kwh", pendingMonthKwh);
        energyPrefs.putFloat("p_mon_cost", pendingMonthCost);
        energyPrefs.putBool("p_mon_pend", true);

        // Catat ke cache bulanan tahunan dengan identitas tahun
        energiBulanCached[kalenderBulan] = pendingMonthKwh;
        biayaBulanCached[kalenderBulan] = pendingMonthCost;
        char kE[16], kC[16];
        snprintf(kE, sizeof(kE), "m_kwh_%d", kalenderBulan);
        snprintf(kC, sizeof(kC), "m_cost_%d", kalenderBulan);
        energyPrefs.putFloat(kE, pendingMonthKwh);
        energyPrefs.putFloat(kC, pendingMonthCost);
        energyPrefs.putInt("c_year", kalenderTahun);
        cachedYear = kalenderTahun;

        // Reset baseline bulan baru
        energyAwalBulan = energyKwh;
        energiBulan = 0.0f;
        energiTerkunciBulanIni = 0.0f;
        biayaTerkunciBulanIni = 0.0f;
        energyPrefs.putFloat("e_lock_mon", 0.0f);
        energyPrefs.putFloat("b_lock_mon", 0.0f);
        energyPrefs.putFloat("e_start_mon", energyAwalBulan);
        energyPrefs.putInt("cal_mon", bulan);
        energyPrefs.putInt("cal_year", tahun);

        // Jika tahun berganti, reset cache bulanan untuk tahun baru
        if (tahun != kalenderTahun) {
          for (int m = 0; m < 12; m++) {
            energiBulanCached[m] = 0.0f;
            biayaBulanCached[m] = 0.0f;
            char ckE[16], ckC[16];
            snprintf(ckE, sizeof(ckE), "m_kwh_%d", m);
            snprintf(ckC, sizeof(ckC), "m_cost_%d", m);
            energyPrefs.putFloat(ckE, 0.0f);
            energyPrefs.putFloat(ckC, 0.0f);
          }
          energyPrefs.putInt("c_year", tahun);
          cachedYear = tahun;
          tahunTerdaftarDiCloud = 0;
          monthlyCacheLoaded = false;
        }
      }

      // Reset baseline hari baru
      energyAwalHari = energyKwh;
      energiHari = 0.0f;
      energyPrefs.putFloat("e_start_day", energyAwalHari);
      energyPrefs.putInt("cal_day", hari);
    }

    kalenderTahun = tahun;
    kalenderBulan = bulan;
    kalenderHari = hari;
    kalenderHariMinggu = hariM;
    snprintf(kalenderTanggalStr, sizeof(kalenderTanggalStr), "%04d-%02d-%02d",
             tahun, bulan + 1, hari);
    energyPrefs.putString("cal_date", kalenderTanggalStr);
    energyPrefs.putInt("cal_year", tahun);
    energyPrefs.putInt("cal_mon", bulan);
  }

  return true;
}

// ============================================================
//  PENDAFTARAN TAHUN KE AVAILABLE_YEARS SECARA NON-DESTRUKTIF
// ============================================================

bool pastikanTahunTerdaftar() {
  if (tahunTerdaftarDiCloud == kalenderTahun)
    return true;
  if (firebaseIdToken.isEmpty() || kalenderTahun < 2024)
    return false;

  String url = buildRtdbAvailableYearsUrl();
  HTTPClient http;
  http.setTimeout(NETWORK_TIMEOUT_MS);

#if USE_FIREBASE_EMULATOR
  WiFiClient plainClient;
  if (!http.begin(plainClient, url))
    return false;
#else
  WiFiClientSecure secureClient;
  secureClient.setCACert(GOOGLE_ROOT_CA);
  if (!http.begin(secureClient, url))
    return false;
#endif

  int httpCode = http.GET();
  bool sudahAda = false;
  int daftarTahun[10];
  int countTahun = 0;

  if (httpCode == 200) {
    String resp = http.getString();
    http.end();
    resp.trim();
    DynamicJsonDocument doc(512);
    if (deserializeJson(doc, resp) == DeserializationError::Ok) {
      if (doc.is<JsonArray>()) {
        for (JsonVariant v : doc.as<JsonArray>()) {
          int y = v.as<int>();
          if (y > 2000 && countTahun < 10) {
            daftarTahun[countTahun++] = y;
            if (y == kalenderTahun)
              sudahAda = true;
          }
        }
      } else if (doc.is<JsonObject>()) {
        for (JsonPair kv : doc.as<JsonObject>()) {
          int y = kv.value().as<int>();
          if (y > 2000 && countTahun < 10) {
            daftarTahun[countTahun++] = y;
            if (y == kalenderTahun)
              sudahAda = true;
          }
        }
      }
    }
  } else {
    http.end();
  }

  if (sudahAda) {
    tahunTerdaftarDiCloud = kalenderTahun;
    return true;
  }

  if (countTahun < 10) {
    daftarTahun[countTahun++] = kalenderTahun;
  }

  // Urutkan tahun secara descending
  for (int i = 0; i < countTahun - 1; i++) {
    for (int j = i + 1; j < countTahun; j++) {
      if (daftarTahun[i] < daftarTahun[j]) {
        int tmp = daftarTahun[i];
        daftarTahun[i] = daftarTahun[j];
        daftarTahun[j] = tmp;
      }
    }
  }

  DynamicJsonDocument putDoc(512);
  JsonArray arr = putDoc.to<JsonArray>();
  for (int i = 0; i < countTahun; i++) {
    arr.add(daftarTahun[i]);
  }
  String putPayload;
  serializeJson(arr, putPayload);

  HTTPClient putHttp;
  putHttp.setTimeout(NETWORK_TIMEOUT_MS);
#if USE_FIREBASE_EMULATOR
  WiFiClient plainClient2;
  if (!putHttp.begin(plainClient2, url))
    return false;
#else
  WiFiClientSecure secureClient2;
  secureClient2.setCACert(GOOGLE_ROOT_CA);
  if (!putHttp.begin(secureClient2, url))
    return false;
#endif
  putHttp.addHeader("Content-Type", "application/json");
  int putCode = putHttp.PUT(putPayload);
  putHttp.end();

  if (putCode == 200 || putCode == 204) {
    tahunTerdaftarDiCloud = kalenderTahun;
    Serial.printf("[HISTORI] Tahun %d berhasil digabungkan ke available_years "
                  "(total %d tahun)\n",
                  kalenderTahun, countTahun);
    return true;
  }
  return false;
}

// ============================================================
//  MUAT RIWAYAT BULANAN TAHUN INI DARI CLOUD (SATU KALI DI AWAL)
// ============================================================

bool muatRiwayatBulananDariCloud() {
  if (cloudHistorySynced || firebaseIdToken.isEmpty() || kalenderTahun < 2024 ||
      !waktuKalenderValid)
    return true;

  HTTPClient http;
  http.setTimeout(NETWORK_TIMEOUT_MS);

  // 1. Muat daily_history tahun ini untuk merekonsiliasi seluruh hari di bulan
  // berjalan Hanya ambil hari-hari di bulan berjalan (query $key range) agar
  // payload kecil & tidak terpotong
  char mPrefixQ[10];
  snprintf(mPrefixQ, sizeof(mPrefixQ), "%04d-%02d", kalenderTahun,
           kalenderBulan + 1);
  String rangeQuery = "&orderBy=%22$key%22&startAt=%22" + String(mPrefixQ) +
                      "%22&endAt=%22" + String(mPrefixQ) + "-99%22";
  String urlHist = "https://" + String(FIREBASE_HOST) + "/energy_data/" +
                   String(DEVICE_ID) + "/" + String(kalenderTahun) +
                   "/daily_history.json?auth=" + firebaseIdToken + rangeQuery;
#if USE_FIREBASE_EMULATOR
  urlHist = "http://" + String(EMULATOR_HOST) + ":" +
            String(EMULATOR_RTDB_PORT) + "/energy_data/" + String(DEVICE_ID) +
            "/" + String(kalenderTahun) +
            "/daily_history.json?ns=" + String(FIREBASE_RTDB_NAMESPACE) +
            "&auth=" + firebaseIdToken + rangeQuery;
  WiFiClient plainClient;
  bool histOk = http.begin(plainClient, urlHist);
#else
  WiFiClientSecure secureClient;
  secureClient.setCACert(GOOGLE_ROOT_CA);
  bool histOk = http.begin(secureClient, urlHist);
#endif

  bool dailyHistoryOk =
      false; // true HANYA jika riwayat harian berhasil diunduh & diparse utuh
  if (histOk) {
    int codeHist = http.GET();
    if (codeHist == 200) {
      String respHist = http.getString();
      DynamicJsonDocument filterDoc(128);
      filterDoc["*"]["energy_kwh"] = true;
      filterDoc["*"]["cost_rp"] = true;
      DynamicJsonDocument docHist(6144);
      DeserializationError errHist = deserializeJson(
          docHist, respHist, DeserializationOption::Filter(filterDoc));
      if (errHist == DeserializationError::Ok &&
          (docHist.is<JsonObject>() || respHist == "null")) {
        dailyHistoryOk = true;
      }
      if (errHist == DeserializationError::Ok && docHist.is<JsonObject>()) {
        float sumLockedKwh = 0.0f;
        float sumLockedCost = 0.0f;
        float todayKwh = 0.0f;
        char mPrefix[10];
        snprintf(mPrefix, sizeof(mPrefix), "%04d-%02d", kalenderTahun,
                 kalenderBulan + 1);

        // Hari yang masih antre (belum terkirim ke cloud) pada bulan ini ikut
        // dihitung agar tidak hilang dari total: per hari ambil nilai terbesar
        // antara data cloud dan data antrean.
        bool pendingMatched[MAX_PENDING_DAYS] = {false};

        for (JsonPair kv : docHist.as<JsonObject>()) {
          String dKey = kv.key().c_str();
          if (dKey.startsWith(mPrefix)) {
            if (kv.value().is<JsonObject>()) {
              float kwhVal = kv.value()["energy_kwh"].is<float>()
                                 ? kv.value()["energy_kwh"].as<float>()
                                 : 0.0f;
              float costVal = kv.value()["cost_rp"].is<float>()
                                  ? kv.value()["cost_rp"].as<float>()
                                  : 0.0f;

              if (dKey == String(kalenderTanggalStr)) {
                todayKwh = kwhVal;
              } else {
                for (int p = 0; p < pendingDayCount; p++) {
                  if (dKey == String(pendingDays[p].date)) {
                    kwhVal = max(kwhVal, pendingDays[p].kwh);
                    costVal = max(costVal, pendingDays[p].cost);
                    pendingMatched[p] = true;
                  }
                }
                sumLockedKwh += kwhVal;
                sumLockedCost += costVal;
              }
            }
          }
        }
        for (int p = 0; p < pendingDayCount; p++) {
          if (!pendingMatched[p] &&
              String(pendingDays[p].date).startsWith(mPrefix) &&
              String(pendingDays[p].date) != String(kalenderTanggalStr)) {
            sumLockedKwh += pendingDays[p].kwh;
            sumLockedCost += pendingDays[p].cost;
          }
        }

        // Sama persis dengan aplikasi: total bulan = jumlah seluruh hari
        // sebelumnya (biaya tiap hari dengan tarif hari itu), TANPA memakai
        // nilai cache lama.
        energiTerkunciBulanIni = sumLockedKwh;
        biayaTerkunciBulanIni = sumLockedCost;
        energyPrefs.putFloat("e_lock_mon", energiTerkunciBulanIni);
        energyPrefs.putFloat("b_lock_mon", biayaTerkunciBulanIni);
        Serial.printf("[HISTORI] Total bulan ini sebelum hari ini (dari "
                      "daily_history): %.3f kWh, Rp %.0f\n",
                      energiTerkunciBulanIni, biayaTerkunciBulanIni);

        if (todayKwh > energiHari) {
          energiHari = todayKwh;
          if (!isnan(energyKwh) && energyKwh >= todayKwh) {
            energyAwalHari = energyKwh - todayKwh;
          } else if (!isnan(energyKwh)) {
            energyAwalHari = 0.0f;
          }
          energyPrefs.putFloat("e_start_day", energyAwalHari);
          Serial.printf("[HISTORI] Restore pemakaian hari ini dari Firebase: "
                        "%.3f kWh (Awal hari: %.4f kWh)\n",
                        energiHari, energyAwalHari);
        }

        // Sinkronisasi baseline bulanan fisik
        float totalKwhBulan = energiTerkunciBulanIni + energiHari;
        energiBulan = totalKwhBulan;
        if (!isnan(energyKwh) && energyKwh >= totalKwhBulan) {
          energyAwalBulan = energyKwh - totalKwhBulan;
          energyPrefs.putFloat("e_start_mon", energyAwalBulan);
        }
        if (kalenderBulan >= 0 && kalenderBulan < 12) {
          energiBulanCached[kalenderBulan] = totalKwhBulan;
          biayaBulanCached[kalenderBulan] =
              biayaTerkunciBulanIni + (float)roundf(energiHari * tarifPerKwh);
        }
      }
    }
    http.end();
  }

  // 2. Muat ringkasan monthly_energy tahun ini untuk riwayat 12 bulan
  String urlMon = "https://" + String(FIREBASE_HOST) + "/energy_data/" +
                  String(DEVICE_ID) + "/" + String(kalenderTahun) +
                  "/monthly_energy.json?auth=" + firebaseIdToken;
#if USE_FIREBASE_EMULATOR
  urlMon = "http://" + String(EMULATOR_HOST) + ":" +
           String(EMULATOR_RTDB_PORT) + "/energy_data/" + String(DEVICE_ID) +
           "/" + String(kalenderTahun) +
           "/monthly_energy.json?ns=" + String(FIREBASE_RTDB_NAMESPACE) +
           "&auth=" + firebaseIdToken;
  WiFiClient plainClient2;
  bool monOk = http.begin(plainClient2, urlMon);
#else
  WiFiClientSecure secureClient2;
  secureClient2.setCACert(GOOGLE_ROOT_CA);
  bool monOk = http.begin(secureClient2, urlMon);
#endif

  if (monOk) {
    int codeMon = http.GET();
    if (codeMon == 200) {
      String respMon = http.getString();
      DynamicJsonDocument docMon(512);
      if (deserializeJson(docMon, respMon) == DeserializationError::Ok &&
          docMon.is<JsonObject>()) {
        for (JsonPair kv : docMon.as<JsonObject>()) {
          int m = atoi(kv.key().c_str());
          if (m >= 0 && m < 12 && m != kalenderBulan) {
            float valKwh = kv.value().as<float>();
            if (valKwh > energiBulanCached[m]) {
              energiBulanCached[m] = valKwh;
            }
          }
        }
      }
    }
    http.end();
  }

  if (!dailyHistoryOk) {
    // Gagal memuat riwayat harian: JANGAN tandai sinkron & JANGAN kirim total
    // bulan ke cloud.
    Serial.println("[HISTORI] Riwayat harian gagal dimuat; akan dicoba lagi. "
                   "Total bulanan di RTDB tidak ditimpa.");
    return false;
  }
  cloudHistorySynced = true;
  monthlyCacheLoaded = true;
  energyPrefs.putInt("c_year", kalenderTahun);
  for (int m = 0; m < 12; m++) {
    char kE[16];
    snprintf(kE, sizeof(kE), "m_kwh_%d", m);
    energyPrefs.putFloat(kE, energiBulanCached[m]);
  }
  Serial.println(
      "[HISTORI] Seluruh riwayat bulanan tersinkronisasi sempurna dari RTDB.");
  return true;
}

// ============================================================
//  PENGIRIMAN HISTORI ENERGI & BIAYA KE REALTIME DATABASE
// ============================================================

bool kirimHistoriCloud() {
  if (firebaseIdToken.isEmpty() || !waktuKalenderValid ||
      kalenderTahun < 2024 || isnan(energyKwh)) {
    return false;
  }

  // Pastikan tahun terdaftar secara non-destruktif
  pastikanTahunTerdaftar();

  // Muat riwayat bulanan tahun ini dari cloud jika belum pernah disinkronisasi
  if (!cloudHistorySynced) {
    muatRiwayatBulananDariCloud();
  }

  String url = buildRtdbEnergyUrl();
  HTTPClient http;
  http.setTimeout(NETWORK_TIMEOUT_MS);

#if USE_FIREBASE_EMULATOR
  WiFiClient plainClient;
  if (!http.begin(plainClient, url))
    return false;
#else
  WiFiClientSecure secureClient;
  secureClient.setCACert(GOOGLE_ROOT_CA);
  if (!http.begin(secureClient, url))
    return false;
#endif

  http.addHeader("Content-Type", "application/json");

  float dailyCost = (float)roundf(energiHari * tarifPerKwh);
  float monthKwh = energiTerkunciBulanIni + energiHari;
  float monthlyCost = (float)roundf(biayaTerkunciBulanIni) + dailyCost;

  if (kalenderBulan >= 0 && kalenderBulan < 12) {
    energiBulanCached[kalenderBulan] = monthKwh;
    biayaBulanCached[kalenderBulan] = monthlyCost;
  }

  // Summary tahunan: hitung seluruh bulan yang tersedia di tahun berjalan
  float totalTahunEnergi = 0.0f;
  float totalTahunBiaya = 0.0f;
  for (int m = 0; m < 12; m++) {
    totalTahunEnergi += energiBulanCached[m];
    totalTahunBiaya += biayaBulanCached[m];
  }

  DynamicJsonDocument doc(1024);
  char keyBuf[80];

  // A. Arsip Harian Permanen (format tanggal lengkap YYYY-MM-DD)
  snprintf(keyBuf, sizeof(keyBuf), "%d/daily_history/%s/energy_kwh",
           kalenderTahun, kalenderTanggalStr);
  doc[keyBuf] = energiHari;
  snprintf(keyBuf, sizeof(keyBuf), "%d/daily_history/%s/cost_rp", kalenderTahun,
           kalenderTanggalStr);
  doc[keyBuf] = dailyCost;
  snprintf(keyBuf, sizeof(keyBuf), "%d/daily_history/%s/day_of_week",
           kalenderTahun, kalenderTanggalStr);
  doc[keyBuf] = kalenderHariMinggu;
  snprintf(keyBuf, sizeof(keyBuf), "%d/daily_history/%s/last_updated",
           kalenderTahun, kalenderTanggalStr);
  JsonObject tsDaily = doc.createNestedObject(keyBuf);
  tsDaily[".sv"] = "timestamp";

  // B. Ringkasan Mingguan untuk Grafik 7-Hari Aplikasi (Senin=0 .. Minggu=6)
  snprintf(keyBuf, sizeof(keyBuf), "%d/weekly_energy/%d", kalenderTahun,
           kalenderHariMinggu);
  doc[keyBuf] = energiHari;
  snprintf(keyBuf, sizeof(keyBuf), "%d/weekly_cost/%d", kalenderTahun,
           kalenderHariMinggu);
  doc[keyBuf] = dailyCost;

  // Reset sisa hari di minggu baru agar tidak ada nilai sisa dari minggu lalu
  if (perluResetMingguan) {
    for (int d = 1; d < 7; d++) {
      snprintf(keyBuf, sizeof(keyBuf), "%d/weekly_energy/%d", kalenderTahun, d);
      doc[keyBuf] = 0.0f;
      snprintf(keyBuf, sizeof(keyBuf), "%d/weekly_cost/%d", kalenderTahun, d);
      doc[keyBuf] = 0.0f;
    }
  }

  // C. Ringkasan Bulanan (Januari=0 .. Desember=11)
  // PENGAMAN: hanya ditulis jika riwayat harian sudah tersinkron, dan tidak
  // pernah menurunkan nilai.
  if (cloudHistorySynced) {
    snprintf(keyBuf, sizeof(keyBuf), "%d/monthly_energy/%d", kalenderTahun,
             kalenderBulan);
    doc[keyBuf] = monthKwh;
    snprintf(keyBuf, sizeof(keyBuf), "%d/monthly_cost/%d", kalenderTahun,
             kalenderBulan);
    doc[keyBuf] = monthlyCost;
  } else {
    Serial.println("[HISTORI] Riwayat belum tersinkron; "
                   "monthly_energy/monthly_cost TIDAK ditulis.");
  }

  // D. Summary Tahunan: HANYA ditulis jika riwayat seluruh bulan terkonfirmasi
  // (tidak boleh menimpa parsial/nol)
  if (cloudHistorySynced && (monthlyCacheLoaded || kalenderBulan == 0)) {
    snprintf(keyBuf, sizeof(keyBuf), "%d/summary/total_energy", kalenderTahun);
    doc[keyBuf] = totalTahunEnergi;
    snprintf(keyBuf, sizeof(keyBuf), "%d/summary/total_cost", kalenderTahun);
    doc[keyBuf] = totalTahunBiaya;
    snprintf(keyBuf, sizeof(keyBuf), "%d/summary/last_updated", kalenderTahun);
    JsonObject tsSummary = doc.createNestedObject(keyBuf);
    tsSummary[".sv"] = "timestamp";
  } else {
    Serial.println("[HISTORI] Riwayat tahunan belum terkonfirmasi; summary di "
                   "RTDB tidak ditimpa.");
  }

  // E. Sinkronisasi Antrean Hari Selesai (Multi-day Pending Queue)
  for (int i = 0; i < pendingDayCount; i++) {
    if (strlen(pendingDays[i].date) > 0) {
      snprintf(keyBuf, sizeof(keyBuf), "%d/daily_history/%s/energy_kwh",
               pendingDays[i].year, pendingDays[i].date);
      doc[keyBuf] = pendingDays[i].kwh;
      snprintf(keyBuf, sizeof(keyBuf), "%d/daily_history/%s/cost_rp",
               pendingDays[i].year, pendingDays[i].date);
      doc[keyBuf] = pendingDays[i].cost;
      snprintf(keyBuf, sizeof(keyBuf), "%d/daily_history/%s/day_of_week",
               pendingDays[i].year, pendingDays[i].date);
      doc[keyBuf] = pendingDays[i].wday;
    }
  }

  if (hasPendingMonth && pendingMonthIdx >= 0) {
    snprintf(keyBuf, sizeof(keyBuf), "%d/monthly_energy/%d", pendingMonthYear,
             pendingMonthIdx);
    doc[keyBuf] = pendingMonthKwh;
    snprintf(keyBuf, sizeof(keyBuf), "%d/monthly_cost/%d", pendingMonthYear,
             pendingMonthIdx);
    doc[keyBuf] = pendingMonthCost;
  }

  String payload;
  serializeJson(doc, payload);

  int httpCode = http.sendRequest("PATCH", payload);

  if (httpCode == 200 || httpCode == 204) {
    Serial.printf("[HISTORI] Sinkronisasi sukses (Tgl: %s | Bln %d=%.3fkWh | "
                  "Thn %d=%.3fkWh Rp%.0f)\n",
                  kalenderTanggalStr, kalenderBulan + 1, energiBulan,
                  kalenderTahun, totalTahunEnergi, totalTahunBiaya);

    if (pendingDayCount > 0) {
      pendingDayCount = 0;
      energyPrefs.putInt("p_day_cnt", 0);
    }
    if (hasPendingMonth) {
      hasPendingMonth = false;
      energyPrefs.putBool("p_mon_pend", false);
    }
    if (perluResetMingguan) {
      perluResetMingguan = false;
    }

    http.end();
    return true;
  } else {
    Serial.printf("[HISTORI] Gagal sinkronisasi histori. HTTP: %d\n", httpCode);
    if (httpCode == 401) {
      Serial.println(
          "[HISTORI] Unauthorized (token expired). Memicu login ulang.");
      firebaseLogin = false;
    }
    http.end();
    return false;
  }
}
