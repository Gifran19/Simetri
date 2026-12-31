# Panduan Firmware SIMETRI ESP-12E (ESP8266MOD) + WiFiManager

Dokumen ini adalah panduan lengkap untuk merakit kabel, mengonfigurasi, dan mengunggah (*flashing*) firmware ke modul **NodeMCU ESP-12E / ESP8266MOD** dengan fitur **WiFiManager** (konfigurasi Wi-Fi langsung dari smartphone tanpa perlu ubah-ubah kodingan).

---

## 1. Skema Pengkabelan (Pinout NodeMCU ESP-12E)

Sesuai foto board NodeMCU Anda, gunakan deretan pin sebelah kanan (D0 – D8):

| Pin Modul / Sensor | Label Pin di Board | GPIO Asli | Keterangan & Fungsi |
| :--- | :--- | :--- | :--- |
| **LCD I2C (SCL)** | **D1** | `GPIO 5` | Jalur I2C Clock LCD |
| **LCD I2C (SDA)** | **D2** | `GPIO 4` | Jalur I2C Data LCD |
| **PZEM-004T (TX)** | **D3** | `GPIO 0` | Dihubungkan ke pin RX SoftwareSerial |
| **PZEM-004T (RX)** | **D4** | `GPIO 2` | Dihubungkan ke pin TX SoftwareSerial |
| **Tombol 1 (Kondisi/Relay)** | **D5** | `GPIO 14` | Klik: Toggle Relay. **Tahan 5s: Buka Portal Wi-Fi HP** |
| **Tombol 2 (Rekap Hari)** | **D6** | `GPIO 12` | Kaki 1 ke D6, Kaki 2 ke pin **G (GND)** |
| **Tombol 3 (Rekap Bulan)** | **D7** | `GPIO 13` | Kaki 1 ke D7, Kaki 2 ke pin **G (GND)** |
| **Relay Signal (IN)** | **D0** | `GPIO 16` | Kontrol Relay (Active LOW) |
| **Buzzer Signal (+)** | **D8** | `GPIO 15` | Sinyal bip alarm proteksi & portal |
| **Power 5V (PZEM, LCD, Relay)** | **VIN / VU** | 5V | Sumber daya 5V dari USB |
| **Ground Bersama (GND)** | **G** | Ground | Ground bersama semua modul & tombol |

> 💡 **Ground Tombol**:  
> Pin **G (Ground)** berada tepat di atas pin **D5**. Hubungkan salah satu kaki dari ketiga tombol ke pin Ground tersebut. Tidak butuh resistor tambahan karena firmware sudah mengaktifkan `INPUT_PULLUP`.

---

## 2. Cara Setting Wi-Fi Menggunakan Smartphone (WiFiManager)

Anda **tidak perlu lagi menulis nama dan password Wi-Fi di kodingan**!

### Skenario A: Pertama Kali Dinyalakan
1. Nyalakan perangkat ESP-12E.
2. Karena belum ada Wi-Fi yang tersimpan, layar LCD akan menampilkan:
   ```
   Setup WiFi HP:
   SIMETRI-SETUP
   ```
3. Buka menu **Wi-Fi** di ponsel Anda.
4. Cari dan hubungkan ponsel ke hotspot bernama **`SIMETRI-ESP8266-SETUP`**.
5. Layar HP akan otomatis memunculkan pop-up browser (*Captive Portal*). Jika tidak muncul otomatis, buka browser di HP dan ketik alamat: **`192.168.4.1`**.
6. Tekan tombol **Configure WiFi**.
7. Pilih nama Wi-Fi rumah Anda dari daftar scan, masukkan password-nya, lalu tekan **Save**.
8. ESP-12E akan otomatis tersambung ke Wi-Fi rumah dan password tersebut **tersimpan permanen di memori flash**.

### Skenario B: Ingin Ganti Wi-Fi di Kemudian Hari
Ada dua cara mudah tanpa perlu mencolok ke komputer:
* **Cara 1 (Saat alat menyala)**: Tahan **Tombol 1 (D5)** selama **5 detik** sampai buzzer berbunyi 3 kali. Hotspot `SIMETRI-SETUP` akan kembali aktif.
* **Cara 2 (Saat colok adaptor)**: Tahan **Tombol 1 (D5)** sambil menyalakan perangkat, lalu lepas. Hotspot `SIMETRI-SETUP` akan langsung aktif.

---

## 3. Pengaturan Arduino IDE

1. Buka Arduino IDE.
2. Board: **Tools** $\rightarrow$ **Board** $\rightarrow$ **ESP8266 Boards** $\rightarrow$ **NodeMCU 1.0 (ESP-12E Module)**.
3. Library yang wajib diinstal via **Sketch** $\rightarrow$ **Include Library** $\rightarrow$ **Manage Libraries**:
   - **`WiFiManager`** (oleh tzapu / tablatronix)
   - **`PZEM004Tv30`** (oleh Mandar Joshi)
   - **`LiquidCrystal_I2C`** (oleh Frank de Brabander / Marco Schwartz)
   - **`ArduinoJson`** (v6.x)

---

## 4. Cara Menghubungkan ke Aplikasi SIMETRI

1. Jalankan script registrasi perangkat backend:
   ```powershell
   node scripts/register_device.js --mode=production SIMETRI_ESP8266_001 60 "SIMETRI ESP8266 001"
   ```
2. Salin kode pairing 6 digit yang dihasilkan.
3. Buka aplikasi SIMETRI di ponsel $\rightarrow$ Halaman Pengaturan $\rightarrow$ Sambungkan Perangkat $\rightarrow$ Masukkan kode tersebut.
