# DryAlert - Sistem Pendeteksi Hujan & Proteksi Jemuran Otomatis

Proyek Tugas Besar Mata Kuliah **IF25-40311 Komputasi Pervasif** - Program Studi Teknik Informatika, Institut Teknologi Sumatera (2026).

## Anggota Kelompok
- Mekar Cendra Narwastu (123140074)
- Tri Putri Sormin (123140013)
- Mei Disti Ayuningtias (123140076)
- Najwa Syahirah Rosyan (123140178)

## Arsitektur Sistem
- **Device Layer:** ESP32 CH340, Sensor Hujan MH-RD (`D34`), Motor Servo SG90 (`D13`), Active Buzzer (`D19`).
- **Edge Layer:** Validasi ADC 12-bit, *Moving Average Filter* (8 sampel), Histeresis (`3400–3750`), durasi verifikasi 3 detik, *Calm Technology* (buzzer maks 5 detik), *Adaptivity*, dan *Ring Buffer* 20 slot (*Store-and-Forward*).
- **Cloud Layer:** Firebase Realtime Database (HTTPS/TLS REST API), Firebase Authentication, dan *Security Rules* (`auth != null`).
- **Application Layer:** Web Dashboard responsif (`dashboard/index.html`) dengan status *real-time*, riwayat *offline sync*, dan kontrol manual (*override*).

## Cara Menjalankan
1. Salin `firmware/DryAlert/secrets.example.h` menjadi `secrets.h`, lalu isi kredensial Wi-Fi dan Firebase.
2. Unggah `DryAlert.ino` ke ESP32 menggunakan Arduino IDE (pustaka `ESP32Servo` dan `ArduinoJson` v7).
3. Atur `firebase/database.rules.json` pada Firebase Realtime Database dan aktifkan login *Email/Password*.
4. Isi `firebaseConfig` pada `dashboard/index.html`, lalu buka via *Live Server* atau *hosting* statis.
