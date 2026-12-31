# DamzMapEditor-AML (libDamzMapEditor64.so)

Plugin Android Mod Loader 64-bit (arm64-v8a) untuk GTA San Andreas Android 2.10 dengan UI Tall Right Rail berbasis Dear ImGui v1.91.8.

## Fitur dan alur UI

- Tall Right Rail: panel vertikal slide-in dari sisi kanan dengan mode Hidden, Chip, Rail, dan Gizmo.
- Tiga tab utama: Maps untuk slot, Catalog untuk mencari/memilih entitas, dan Edit untuk pengaturan UI serta kecepatan transform.
- Transform focus: setelah entitas dipilih, rail disembunyikan dan kontrol posisi/rotasi/skala tampil. Skala hanya tersedia untuk objek. OK menyimpan perubahan; bila penyimpanan gagal, mode edit dan backup tetap aktif. Cancel mengembalikan model, nama, sumber, anim metadata, posisi, rotasi, dan skala ke kondisi awal.
- Named mapping JSON: saat membuat mapping, pengguna mengisi nama. File memakai nama tersebut (mis. `Kota_Bandung.json`); nama ganda memunculkan peringatan dengan saran otomatis `(1)`, `(2)`, dan seterusnya. File lama tidak ditimpa. File legacy `mapping_X.json` tetap didukung.
- Atomic save: tulis ke `.tmp`, flush dan fsync, lalu rename ke file tujuan. Pembuatan mapping baru memakai pemeriksaan eksklusif agar file bernama sama tidak tertimpa.
- Parser JSON ringan tanpa library eksternal, dengan validasi field wajib, tipe data, angka, escape, Unicode, UID, dan koordinat world. File rusak ditolak tanpa mengubah entitas yang sedang dimuat.
- Perlindungan slot: spawn dan save hanya aktif untuk mapping yang sudah di-Load. Slot ditandai [L] jika dimuat dan * jika memiliki perubahan belum disimpan. Load ulang/Unload ditolak ketika ada perubahan yang belum disimpan, agar data tidak hilang.
- Performa: daftar katalog dan entitas mapping memakai clipping/cache; antrean spawn/transform/penghapusan dibatasi dua perintah per game tick. Posisi mapping yang dimuat dipertahankan persis; snap ke tanah hanya diterapkan pada spawn baru dari katalog.
- Lifecycle UI: status GL dipulihkan setelah render dan renderer ImGui dibuat ulang ketika EGL context game berubah.
- Entitas: 14.309 objek stock, 299 model Actor/Ped dari PEDS.IDE (ID 0-299), dan 212 kendaraan stock (ID 400-611, termasuk mobil, motor, sepeda, boat, heli, pesawat, kereta, dan trailer). Ped menyimpan metadata ePedType untuk proses spawn.

Data perangkat utama: `/storage/emulated/0/Android_unprotected/data/com.rockstargames.gtasa/files/DamzMods/MapEditor/` (fallback: `/storage/emulated/0/Android/data/com.rockstargames.gtasa/files/DamzMods/MapEditor/`).
- `maps/` — file JSON hasil mapping, memakai nama yang diberikan saat membuat mapping (contoh `Kota_Bandung.json`).
- `SA-MP/models/` — aset model SA-MP (.dff).
- `SA-MP/textures/` — aset tekstur SA-MP (.txd).
- `SA-MP/collision/` — aset collision SA-MP (.col).

Plugin membuat folder SA-MP beserta subfoldernya secara otomatis. Untuk mengaktifkan objek SA-MP, salin `catalog.csv`, `SAMP.ide`, `SAMP.IMG`, dan `collision/AllSAMPCOLs.col` dari paket ke folder `MapEditor/SA-MP/`. IMG berisi seluruh DFF, TXD, dan IFP yang dibutuhkan; folder `models/`, `textures/`, dan `animations/` di paket adalah salinan sumber untuk pemeriksaan/arsip.

Build: Android NDK r26d, CMake, Dear ImGui v1.91.8, header AML. Workflow menjalankan tes host penyimpanan sebelum build arm64-v8a.

## Katalog aset objek SA-MP

- MapEditor membaca katalog tambahan opsional dari `SA-MP/catalog.csv` saat plugin dimuat. Baris dengan `source=samp_local` menggantikan pilihan stock untuk ID yang sama, agar tidak ada dua baris yang mengarah ke satu ID game.
- Paket runtime memakai `SA-MP/SAMP.ide`, `SA-MP/SAMP.IMG`, `SA-MP/catalog.csv`, dan `SA-MP/collision/AllSAMPCOLs.col`. Katalog berisi 1.435 entri (1.433 objek `objs` dan 2 model animasi `anim`); IMG berisi 1.435 DFF, 208 TXD, dan 3 IFP.
- MapEditor membuat `SA-MP/DAMZ_SAMP.DAT`, lalu memanggil loader DAT standar sebelum retail `GTA.DAT`. Directive `IDE`, `IMG`, dan `COLFILE` hanya memakai alias relatif pendek `DMSAMP.IDE`, `DMSAMP.IMG`, dan `DMSAMP.COL` di root `files/`; ini menghindari path absolut Android yang terlalu panjang untuk field arsip streaming GTA. Alias dibuat sebagai symlink/hardlink, dengan salinan bertahap sebagai fallback.
- Objek SA-MP yang telah didaftarkan memakai jalur spawn normal `CStreaming::RequestModel` dan `CObject::Create`. Jika hook atau aset runtime tidak tersedia, plugin mencatat alasan dan tidak menganggap katalog saja sebagai model yang siap.
- Build CI memeriksa compile ARM64, tes host, dan invariant. Render serta tabrakan masih memerlukan uji langsung pada GTA SA Android 2.10 ARM64; hasil perangkat belum diklaim sebelum ada log uji.

### Perlindungan ukuran record collision

- Sebelum file collision didaftarkan, plugin membuat `collision/AllSAMPCOLs_safe.col` dengan memvalidasi setiap header/ukuran record, lalu menautkannya sebagai alias relatif pendek `DMSAMP.COL`.
- Loader collision GTA memakai buffer scratch tetap 32 KiB. Record dengan payload lebih dari `0x8000` byte tidak diteruskan ke loader agar tidak menimpa memori.
- Record yang valid dan berada dalam batas tetap dipertahankan. Pada paket SA-MP yang diaudit, 1.428 dari 1.437 record aman dipertahankan; 9 record berukuran terlalu besar dilewati. Model tetap terdaftar melalui IDE/IMG, tetapi 9 model tersebut tidak mendapat collision dari arsip ini.
- Jika arsip collision hilang atau strukturnya rusak, plugin tetap dapat mendaftarkan IDE/IMG dan tidak memasukkan directive COLFILE yang tidak aman.


## Loader aset SA-MP Android 2.10 ARM64

- Paket runtime harus menyediakan `SA-MP/SAMP.ide`, `SA-MP/SAMP.IMG`, `SA-MP/collision/AllSAMPCOLs.col`, dan `SA-MP/catalog.csv`. Jangan menghapus entri IFP dari IMG karena dua model animasi menggunakannya.
- Pada startup, plugin membuat `SA-MP/DAMZ_SAMP.DAT` lalu memasang hook `CFileLoader::LoadLevel`. Tepat sebelum game memproses retail `GTA.DAT`, plugin memuat DAT tambahan yang berisi directive standar `IDE`, `IMG`, dan `COLFILE`.
- Dengan urutan itu, IDE membuat model info, IMG terdaftar sebelum pemindaian awal `CStreaming::Init`, dan COL dibaca melalui collision loader bawaan. ID custom kemudian memakai jalur spawn `RequestModel` + `CObject::Create` yang sudah ada.
- Hook hanya aktif bila ketiga aset runtime tersedia. Kegagalan menemukan symbol atau file akan dicatat dan tidak mengganti jalur stock.
- Host tests dan build ARM64 memeriksa integrasi statis; hasil render/collision tetap wajib diuji di GTA SA Android 2.10 pada perangkat sebenarnya. Tidak ada klaim runtime perangkat sebelum ada log uji game.

## Katalog objek GTA SA

- Katalog bawaan disimpan pada `catalog/gta_sa_objects.csv`: **14.309 object model ID unik**, **299 actor/ped stock**, dan **212 vehicle stock**. Data objek menggabungkan 9.930 ID dari MTA Map Editor object browser dengan 4.379 ID tambahan dari definisi IDE retail GTA SA.
- Data IDE mencakup section `objs`, `tobj`, dan `anim` dari 59 file IDE; kategori dikelompokkan menurut area dunia, interior, props, infrastruktur, detail level, dan bagian kendaraan. Definisi LOD/level-detail ikut dipertahankan sebagai entri terpisah bila ID-nya unik.
- Total katalog terbagi ke **63 kategori**. Kategori bersarang ditampilkan sebagai jalur, misalnya `Buildings / Houses & Apartments`, `World / Los Santos`, dan `Interiors`.
- Pencarian mencocokkan ID, nama tampilan, nama model/DFF, alias, kata kunci, dan kategori. Daftar menggunakan clipping agar hanya baris yang terlihat yang digambar setiap frame.
- Sumber data: MTA Map Editor object browser `objects.xml`, retail GTA SA IDE definitions (branch `2.01` dari `Google61/gta3sa.app`), `PEDS.IDE` retail definitions, dan `vehicles.ide`. Katalog mempertahankan satu entri per ID untuk setiap jenis.
- Katalog sudah di-embed saat build; tidak perlu menyalin CSV katalog ke perangkat.


## Katalog stock

- Object: 14.309 model unik dari browser objek MTA dan definisi IDE retail GTA SA.
- Actor/Ped: 299 definisi model unik dari retail `PEDS.IDE` (rentang ID 0–299; ID 74 memang tidak didefinisikan pada file sumber). Setiap baris menyimpan `ePedType` untuk pembuatan ped. Untuk mencegah tipe yang tidak didukung oleh `CPopulation::AddPed` menyebabkan null dereference, PLAYER1/PLAYER2/PLAYER_NETWORK/PLAYER_UNUSED, COP, dan BUM memakai konstruksi CIVMALE dengan ID model visual tetap dipertahankan. Perilaku khusus polisi/player/homeless tidak disimulasikan.
- Vehicle: 212 baris model dari retail `vehicles.ide` (ID 400–611), termasuk tiga entri yang sebelumnya belum ada: Emperor (585), Wayfarer (586), dan Dodo (593).
- Tes host memeriksa jumlah entri dan keunikan ID per tipe, validitas `ePedType`, tipe polisi/pemadam, pencarian model, dan filter kategori.

## Status runtime yang perlu diuji

- Object stock: memakai hook streaming dan `CObject::Create`.
- Vehicle stock: memakai `CCarCtrl::CreateCarForScript`.
- Actor/Ped stock: kini memakai `CPopulation::AddPed` dengan `ePedType` dari `PEDS.IDE`; ketersediaan simbol dan perilaku spawn harus diverifikasi di GTA SA Android 2.10 arm64.
- SA-MP custom assets: runtime loader mendaftarkan IDE, IMG, dan COL sebelum pemindaian awal streaming GTA melalui DAT tambahan. `SAMP.IMG` berisi 1.435 DFF, 208 TXD, dan 3 IFP; collision disediakan dalam `AllSAMPCOLs.col`. Render dan collision tetap memerlukan verifikasi perangkat.
