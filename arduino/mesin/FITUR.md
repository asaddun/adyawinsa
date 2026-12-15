# Checklist fitur `mesin.ino`

## Wi-Fi dan portal konfigurasi

- [x] SSID, password Wi-Fi, ID mesin, dan Device Name disimpan di Preferences ESP32, tetap ada setelah restart.
- [x] Portal konfigurasi sederhana terbuka saat Wi-Fi belum disimpan atau gagal tersambung.
- [x] DNS wildcard dan captive portal probes mengarahkan perangkat ke `http://192.168.4.1/`.
- [x] Nama access point memakai enam karakter terakhir MAC: `ESP-XXXXXX`; access point tanpa password.
- [x] Portal meminta ID mesin, Device Name, SSID, dan password Wi-Fi; field Device Name tepat di bawah ID mesin.
- [x] Portal menampilkan RSSI HP yang tersambung ke AP ESP secara live, dengan dBm dan progress bar untuk membantu mencari posisi ESP.
- [x] Jika Wi-Fi putus saat operasi, ESP mencoba reconnect langsung selama 60 detik sebelum membuka portal.
- [x] Portal timeout setelah 2 menit, lalu ESP mencoba Wi-Fi tersimpan selama 15 detik; jika gagal, ESP restart sekali.
- [x] Setelah restart karena Wi-Fi gagal, portal tetap terbuka sampai konfigurasi diperbaiki agar board tidak restart berulang.

## MQTT

- [x] Koneksi memakai broker, port, kredensial, dan topik dari `releases/mesin_4.2.0.ino`.
- [x] ESP menerima perintah `power` untuk restart/reset dan `wifi` untuk menyimpan konfigurasi Wi-Fi.
- [x] ESP subscribe ke topik respons mesin dan `sensor/broadcast`.
- [x] Status `idle` dikirim sebagai heartbeat MQTT setiap 30 detik saat koneksi MQTT aktif dan NTP sudah sinkron.
- [x] Payload status MQTT menyertakan MAC Wi-Fi ESP.
- [x] Balasan `status/success` dengan ID cocok mengonfirmasi batch cycletime dan pesan Andon; heartbeat tidak memakai ACK aplikasi.
- [x] LED pin 15 menyala saat Wi-Fi dan MQTT sama-sama terhubung; selain itu mati.
- [x] Empat input Andon dibaca pada pin 37-40: Leader (`AL`), QC (`AQ`), Maintenance (`AM`), dan Tool (`AT`).
- [x] Perubahan input Andon harus stabil 3 detik; payload mengikuti referensi (`action`, `id`, `button`, `ip`, `time`).
- [x] Preferences menyimpan status Andon terakhir per bagian (`action`, `button`, `time`); nilai baru menggantikan status tertunda sebelumnya di bagian yang sama.
- [x] Status Andon tertunda dikirim ulang saat MQTT aktif dan dihapus setelah balasan `status/success` dengan ID waktu yang cocok.

## Antrean cycletime

- [x] Catatan siklus yang belum terkonfirmasi disimpan di LittleFS sebagai `cycletime,waktu`.
- [x] Saat MQTT tersedia, data dikirim dalam batch `shoot-file`, maksimal 5 catatan per batch.
- [x] Catatan dihapus dari antrean setelah server mengirim balasan `status` dengan `value: "success"` dan ID batch yang cocok.
- [x] Catatan tetap tersimpan saat jaringan putus atau ESP restart, lalu dikirim ulang saat MQTT pulih.
- [x] ESP mencoba sinkronisasi NTP UTC setiap 15 detik tanpa restart.
- [x] Pembacaan sensor dan pengiriman antrean menunggu sampai NTP valid; siklus selama penantian tidak tercatat.

## HTTP firmware update

- [x] Memeriksa `version.txt` saat boot setelah NTP sinkron, lalu mengunduh `firmware.bin` jika versinya berbeda.
- [x] Pemeriksaan terjadwal tiap 5 menit; update berkala hanya pada Senin-Jumat pukul 09.00-15.00 WIB setelah mesin idle 10 menit.
- [x] Memakai endpoint yang sama dengan referensi; `firmware.bin` harus sudah berisi build ESP32-S2 sebelum `version.txt` dinaikkan.
- [x] Versi lokal awal mengikuti referensi: `4.2.0`.
