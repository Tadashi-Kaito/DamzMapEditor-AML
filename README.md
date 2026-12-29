# DamzMapEditor-AML (libDamzMapEditor64.so)

Plugin Android Mod Loader 64-bit (arm64-v8a) untuk GTA San Andreas Android 2.10 dengan UI Tall Right Rail berbasis Dear ImGui v1.91.8.

## Fitur dan alur UI

- Tall Right Rail: panel vertikal slide-in dari sisi kanan dengan mode Hidden, Chip, Rail, dan Gizmo.
- Tiga tab utama: Maps untuk slot, Catalog untuk mencari/memilih entitas, dan Edit untuk pengaturan UI serta kecepatan transform.
- Transform focus: setelah entitas dipilih, rail disembunyikan dan kontrol posisi/rotasi/skala tampil. OK menyimpan perubahan; bila penyimpanan gagal, mode edit dan backup tetap aktif. Cancel mengembalikan transform awal.
- Named mapping JSON: saat membuat mapping, pengguna mengisi nama. File memakai nama tersebut (mis. `Kota_Bandung.json`); nama ganda memunculkan peringatan dengan saran otomatis `(1)`, `(2)`, dan seterusnya. File lama tidak ditimpa. File legacy `mapping_X.json` tetap didukung.
- Atomic save: tulis ke `.tmp`, flush dan fsync, lalu rename ke file tujuan. Pembuatan mapping baru memakai pemeriksaan eksklusif agar file bernama sama tidak tertimpa.
- Parser JSON ringan tanpa library eksternal, dengan validasi data world dan slot.
- Entitas: objek GTA SA (sa_stock; katalog dapat diperluas dengan samp_local), Actors/ped dengan metadata animasi (dict, name, loop), dan kendaraan darat saja. Boat, Plane, dan Heli otomatis difilter.

Data perangkat: `/storage/emulated/0/Android/data/com.rockstargames.gtasa/files/DamzMods/MapEditor/`
- `maps/` — file JSON hasil mapping, memakai nama yang diberikan saat membuat mapping (contoh `Kota_Bandung.json`).
- `SA-MP/models/` — aset model SA-MP (.dff).
- `SA-MP/textures/` — aset tekstur SA-MP (.txd).
- `SA-MP/collision/` — aset collision SA-MP (.col).

Plugin membuat folder SA-MP beserta subfoldernya secara otomatis. Salin seluruh aset SA-MP ke folder yang sesuai di dalam `MapEditor/SA-MP/`. Folder `MapEditor` tidak digunakan untuk menyimpan katalog atau ikon bawaan; katalog standar sudah ditanam ke dalam plugin. Catatan: pembuatan folder belum berarti semua DFF/TXD/COL sudah dapat dimuat langsung—integrasi loader aset custom harus selesai dan diverifikasi sebelum aset tersebut bisa di-spawn.

Build: Android NDK r26d, CMake, Dear ImGui v1.91.8, header AML. Workflow menjalankan tes host penyimpanan sebelum build arm64-v8a.

## Katalog objek GTA SA

- Katalog bawaan disimpan pada `catalog/gta_sa_objects.csv`: **14.309 model ID unik** setelah menggabungkan 9.930 ID dari MTA Map Editor object browser dengan 4.379 ID tambahan dari definisi IDE retail GTA SA.
- Data IDE mencakup section `objs`, `tobj`, dan `anim` dari 59 file IDE; kategori dikelompokkan menurut area dunia, interior, props, infrastruktur, detail level, dan bagian kendaraan. Definisi LOD/level-detail ikut dipertahankan sebagai entri terpisah bila ID-nya unik.
- Total katalog terbagi ke **63 kategori**. Kategori bersarang ditampilkan sebagai jalur, misalnya `Buildings / Houses & Apartments`, `World / Los Santos`, dan `Interiors`.
- Pencarian mencocokkan ID, nama tampilan, nama model/DFF, alias, kata kunci, dan kategori. Daftar menggunakan clipping agar hanya baris yang terlihat yang digambar setiap frame.
- Sumber data: MTA Map Editor object browser `objects.xml` serta retail GTA SA IDE definitions (branch `2.01` dari `Google61/gta3sa.app`). Karena beberapa ID terdefinisi ulang pada beberapa file IDE, katalog mempertahankan satu entri per ID dan menghindari duplikasi.
- Katalog sudah di-embed saat build; tidak perlu menyalin CSV katalog ke perangkat.


## Katalog stock

- Object: 14.309 model unik dari browser objek MTA dan definisi IDE retail GTA SA.
- Actor/Ped: 276 baris model dari retail `peds.ide` (ID 0–299, termasuk slot mission/special).
- Vehicle: 212 baris model dari retail `vehicles.ide` (ID 400–611), termasuk tiga entri yang sebelumnya belum ada: Emperor (585), Wayfarer (586), dan Dodo (593).
- Tes host memeriksa jumlah entri dan keunikan ID per tipe, selain pencarian model dan filter kategori.

## SA-MP custom assets

Folder aset disiapkan di `DamzMods/MapEditor/SA-MP/{models,textures,collision}`. Loader runtime untuk mendaftarkan DFF/TXD/COL custom ke streaming dan RenderWare Android masih memerlukan integrasi ABI game 2.10 yang tervalidasi; keberadaan folder saja tidak berarti aset sudah dapat di-spawn. Jangan menaruh file mod custom di folder stock game.
