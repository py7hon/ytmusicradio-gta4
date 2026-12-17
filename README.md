# YTMusicRadio (GTA IV)

Mod pemutar musik **YouTube Music** berbentuk overlay HP di dalam game **Grand Theft Auto IV** (32-bit), tanpa ketergantungan ScriptHook, dengan backend API YouTube Music menggunakan [`innertube-asm`](https://github.com/py7hon/innertube-asm) (`innertube.dll`).

---

## Arsitektur

Karena GTA IV adalah aplikasi **32-bit (x86)** sedangkan `innertube.dll` adalah library **64-bit (x86-64)**, mod ini dibagi menjadi dua komponen yang berkomunikasi lewat Named Pipe (`\\.\pipe\YTMusicRadioPipe-v1`) dengan protokol baris UTF-8 dipisahkan tab ([`proto.h`](proto.h)):

1. **`YTMusicRadio.asi`** ([`asi.c`](asi.c)) — *32-bit*
   - Berjalan di dalam proses GTA IV.
   - Melakukan hook Direct3D 9 `Present` untuk menggambar UI HP di layar.
   - Menangkap input keyboard saat HP terbuka.
   - Catatan: audio diputar di luar mixer game (tidak posisional), sehingga radio mobil di dalam game perlu dimatikan secara manual.

2. **`ytm-helper.exe`** ([`helper.c`](helper.c)) — *64-bit*
   - Dijalankan sebagai proses terpisah oleh ASI plugin.
   - Memuat `innertube.dll` secara runtime (`it_call`) untuk pencarian, radio, playlist, charts, stream URL, dan lirik.
   - Memutar audio secara native menggunakan **Windows Media Foundation** (`IMFSourceReader`) dan **WASAPI** shared mode (tanpa player eksternal).
   - Mendukung lirik biasa maupun lirik tersinkronisasi (format TTML / LRC).

---

## Fitur Utama

- **Overlay HP in-game** dengan skala layar yang dapat diatur (`50%`–`200%`).
- **Pencarian Lagu & Playlist** langsung dari dalam game.
- **Now Playing & Kontrol Pemutaran**: Play/Pause, Next, Previous, Queue, History, Radio lanjutan otomatis, dan pengaturan Volume.
- **Charts & Playlist**: akses daftar tangga lagu serta playlist favorit dari `config.ini`.
- **Lirik Lagu**: tampilan lirik standar dan lirik tersinkronisasi.

---

## Struktur Instalasi

Letakkan file hasil build dan dependensi di direktori GTA IV dengan susunan berikut:

```text
Grand Theft Auto IV/
├── YTMusicRadio.asi          (atau di dalam folder plugins/)
└── YTMusicRadio/
    ├── ytm-helper.exe
    ├── innertube.dll         (dari https://github.com/py7hon/innertube-asm)
    └── config.ini
```

> Saat berjalan, mod akan membuat file log `YTMusicRadio.log` dan `ytm-helper.log` di folder `YTMusicRadio/` untuk keperluan debugging.

---

## Konfigurasi (`config.ini`)

File [`config.ini`](config.ini) diletakkan di dalam folder `YTMusicRadio/`, sejajar dengan `ytm-helper.exe`:

| Kunci | Default | Keterangan |
|---|---|---|
| `toggle_key` | `F6` | Tombol buka/tutup HP (`F1`–`F24`, satu huruf seperti `M`, atau kode VK angka). |
| `volume` | `80` | Volume awal (`0`–`100`). |
| `playlist_id` | *(kosong)* | ID playlist YouTube Music favorit (contoh: `PLxxxxxxxxxxxxxxxx`) agar muncul di menu HP. |
| `phone_scale` | `100` | Ukuran UI HP dalam persen (`50`–`200`). |
| `cookie_file` | *(kosong)* | Path file berisi nilai header `Cookie` dari `music.youtube.com` (relatif terhadap folder `YTMusicRadio/`). **Jangan bagikan file cookie ke siapa pun.** |

---

## Kontrol di Dalam Game

- **`F6`** (atau `toggle_key` di `config.ini`): Buka / tutup overlay HP.
- **`↑` / `↓` / `←` / `→`**: Navigasi menu, daftar lagu, dan kontrol pemutaran.
- **`Enter`**: Pilih menu / putar lagu / konfirmasi.
- **`Backspace`**: Kembali ke layar sebelumnya (atau hapus karakter saat mengetik pencarian).
- **`Spasi`**: Play / Pause (saat tidak sedang mengetik di kolom pencarian).
- **`Esc`**: Tutup HP.

---

## Cara Build (Cross-Compile dari Linux)

Skrip [`build.sh`](build.sh) menggunakan toolchain MinGW-w64 di Linux:
- **64-bit (`ytm-helper.exe`)**: `x86_64-w64-mingw32-gcc` (dengan `-lmfplat -lmf -lmfreadwrite -lmfuuid -lole32 -luuid -lwinmm`).
- **32-bit (`YTMusicRadio.asi`)**: `i686-w64-mingw32-gcc` (dengan `-shared -ld3d9 -lgdi32 -luser32 -lkernel32`).

> **Catatan Struktur Folder:** [`build.sh`](build.sh) dan [`tests/test_proto.c`](tests/test_proto.c) saat ini masih mereferensikan folder `src/` (`src/helper.c`, `src/asi.c`, `../src/proto.h`), sedangkan file sumber berada langsung di root direktori `source/`. Sesuaikan path atau letakkan file sumber ke dalam `src/` sebelum menjalankan `build.sh` atau mengompilasi unit test.

---

## Referensi & Kredit

- **[innertube-asm](https://github.com/py7hon/innertube-asm)** — library x86-64 (`innertube.dll`) untuk berinteraksi dengan YouTube Music / InnerTube API.
