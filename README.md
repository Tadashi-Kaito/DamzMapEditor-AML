# DamzMapEditor-AML (libDamzMapEditor64.so)

Plugin Android Mod Loader 64-bit (arm64-v8a) untuk GTA San Andreas Android 2.10 dengan UI Tall Right Rail berbasis Dear ImGui v1.91.8.

## Fitur dan alur UI

- Tall Right Rail: panel vertikal slide-in dari sisi kanan dengan mode Hidden, Chip, Rail, dan Gizmo.
- Lima tab utama: Maps, Catalog (khusus objek dan kendaraan bawaan GTA SA), SA-MP (khusus objek custom dengan kategori dari `objects.csv`), Dunia, dan Setelan.
- Transform focus: setelah entitas dipilih, rail disembunyikan dan kontrol posisi/rotasi/skala tampil. Skala hanya tersedia untuk objek. OK menyimpan perubahan; bila penyimpanan gagal, mode edit dan backup tetap aktif. Cancel mengembalikan model, nama, sumber, posisi, rotasi, dan skala ke kondisi awal.
- Named mapping JSON: saat membuat mapping, pengguna mengisi nama. File memakai nama tersebut (mis. `Kota_Bandung.json`); nama ganda memunculkan peringatan dengan saran otomatis `(1)`, `(2)`, dan seterusnya. File lama tidak ditimpa. File legacy `mapping_X.json` tetap didukung.
- Atomic save: tulis ke `.tmp`, flush dan fsync, lalu rename ke file tujuan. Pembuatan mapping baru memakai pemeriksaan eksklusif agar file bernama sama tidak tertimpa.
- Parser JSON ringan tanpa library eksternal, dengan validasi field wajib, tipe data, angka, escape, Unicode, UID, dan koordinat world. File rusak ditolak tanpa mengubah entitas yang sedang dimuat.
- Perlindungan slot: spawn dan save hanya aktif untuk mapping yang sudah di-Load. Slot ditandai [L] jika dimuat dan * jika memiliki perubahan belum disimpan. Load ulang/Unload ditolak ketika ada perubahan yang belum disimpan, agar data tidak hilang.
- Performa: daftar katalog dan entitas mapping memakai clipping/cache; antrean spawn/transform/penghapusan dibatasi dua perintah per game tick. Posisi mapping yang dimuat dipertahankan persis; snap ke tanah hanya diterapkan pada spawn baru dari katalog.
- Lifecycle UI: status GL dipulihkan setelah render dan renderer ImGui dibuat ulang ketika EGL context game berubah.
- Entitas: 14.309 objek stock dan 212 kendaraan stock (ID 400-611, termasuk mobil, motor, sepeda, boat, heli, pesawat, kereta, dan trailer). Hanya objek dan kendaraan yang didukung; fitur aktor/ped telah dihapus.

Data perangkat utama: `/storage/emulated/0/Android_unprotected/data/com.rockstargames.gtasa/files/DamzMods/MapEditor/` (fallback: `/storage/emulated/0/Android/data/com.rockstargames.gtasa/files/DamzMods/MapEditor/`).
- `maps/` — file JSON hasil mapping, memakai nama yang diberikan saat membuat mapping (contoh `Kota_Bandung.json`).
- `SA-MP/objects.csv` — daftar objek custom SA-MP; kolom kategori menjadi filter di tab SA-MP.
- `SA-MP/models/` — aset model SA-MP (.dff).
- `SA-MP/textures/` — aset tekstur SA-MP (.txd).
- `SA-MP/collision/` — aset collision SA-MP (.col).

Plugin membuat folder SA-MP beserta subfoldernya secara otomatis. Salin seluruh aset SA-MP ke folder yang sesuai di dalam `MapEditor/SA-MP/`. Folder `MapEditor` tidak digunakan untuk menyimpan katalog atau ikon bawaan; katalog standar sudah ditanam ke dalam plugin. Catatan: pembuatan folder belum berarti semua DFF/TXD/COL sudah dapat dimuat langsung. Loader aset custom SA-MP masih belum terintegrasi.

Build: Android NDK r26d, CMake, Dear ImGui v1.91.8, header AML. Workflow menjalankan tes host penyimpanan sebelum build arm64-v8a.

## Katalog objek GTA SA

- Katalog bawaan disimpan pada `catalog/gta_sa_objects.csv`: **14.309 object model ID unik** dan **212 vehicle stock**. Data objek menggabungkan 9.930 ID dari MTA Map Editor object browser dengan 4.379 ID tambahan dari definisi IDE retail GTA SA.
- Data IDE mencakup section `objs` dan `tobj` dari file IDE; kategori dikelompokkan menurut area dunia, interior, props, infrastruktur, detail level, dan bagian kendaraan.
- Total katalog terbagi ke **63 kategori**. Kategori bersarang ditampilkan sebagai jalur, misalnya `Buildings / Houses & Apartments`, `World / Los Santos`, dan `Interiors`.
- Pencarian mencocokkan ID, nama tampilan, nama model/DFF, alias, kata kunci, dan kategori. Daftar menggunakan clipping agar hanya baris yang terlihat yang digambar setiap frame.
- Sumber data: MTA Map Editor object browser `objects.xml`, retail GTA SA IDE definitions (branch `2.01` dari `Google61/gta3sa.app`), `vehicles.ide`. Katalog mempertahankan satu entri per ID untuk setiap jenis.
- Katalog sudah di-embed saat build; tidak perlu menyalin CSV katalog ke perangkat.


## Katalog stock

- Object: 14.309 model unik dari browser objek MTA dan definisi IDE retail GTA SA.
- DamzMapEditor hanya menampilkan dan memunculkan objek serta kendaraan. Data aktor dari katalog lama diabaikan.
- Vehicle: 212 baris model dari retail `vehicles.ide` (ID 400–611), termasuk tiga entri yang sebelumnya belum ada: Emperor (585), Wayfarer (586), dan Dodo (593).
- Tes host memeriksa jumlah dan keunikan model, pencarian, kategori, serta kompatibilitas mapping lama.

## Status runtime yang perlu diuji

- Object stock: memakai hook streaming dan `CObject::Create`.
- Vehicle stock: memakai `CCarCtrl::CreateCarForScript`.
- Entri aktor dari JSON mapping lama dilewati saat pemuatan; objek/kendaraan dalam file yang sama tetap dipertahankan.
- SA-MP custom objects: local manifest `SA-MP/objects.csv` accepts virtual IDs `-1000..-30000` and positive SA-MP database IDs `18632..19999`, along with their stock `baseModelId`, DFF and TXD basenames.
- At spawn, MapEditor streams and creates a normal GTA `CObject` using the positive stock `baseModelId` (so collision stays with the stock base model), then replaces only its visible RenderWare atomic with a cloned DFF atomic. The custom TXD is loaded into a dedicated TXD slot. Positive IDs from an external catalog must still be paired with a verified stock collision base; standalone COL loading is not implemented yet.
- The install ZIP now includes one ready-to-test, MIT-licensed SA-MP 0.3.DL sample object (`tde.dff` + `tde.txd`) registered as virtual ID `-2000` with base model `19379`; its source is `dockfries/nte` and its MIT license is included as `SA-MP/ASSET-LICENSE-MIT.txt`. This is a sample asset, not a broad object collection.
- Put DFF files in `SA-MP/models` and TXD files in `SA-MP/textures`. The manifest accepts only safe filenames (no directories or path traversal) and only exposes entries when both files exist and are non-empty.
- The app creates `SA-MP/objects.csv` with a commented example on first launch. Example row: `object,-2000,Custom Wall,SA-MP Custom,samp_local,land,wallzzz,wall,19379,wallzzz.dff,wallzzz.txd`.
- Pick the SA-MP object from the regular **Objek** catalog; it previews, transforms, saves and reloads through the existing mapping lifecycle. The screen marker displays the virtual negative ID; the hidden live engine entity keeps its positive base model ID.
- Runtime cache is capped at 24 custom models per GTA process to keep memory bounded. Restart GTA after changing a manifest row or replacing its DFF/TXD so the cached asset is loaded again.
- `SA-MP/collision` is created for future compatibility, but AddSimpleModel-style simple objects use the selected stock `baseModelId` for collision; standalone custom COL replacement is not implemented in this phase.
- ARM64 CI verifies parser, mapping round-trip, protected Object/Vehicle lifecycle and native compilation. In-game rendering/collision checks still require GTA SA Android 2.10 device testing.


## World Editor (stock static map buildings)

The **Dunia** tab can raycast from the active game camera and select a stock static `CBuilding` entity from the GTA world. The selected target is marked in-world before the user confirms **Hapus Objek**.

- Removal calls `CWorld::Remove` only. It does not destroy the pool-owned building, free its pool slot, or touch mapping objects and vehicles.
- Removed placements are stored in `world_removals.csv` under the MapEditor data directory. Records use the stock model ID and world position, with a small floating-point tolerance.
- The `CWorld::Add` filter skips matching buildings when they are streamed into the world again. The deletion list is written through a temporary file and atomically renamed.
- **Urungkan Hapus Terakhir** removes the most recent record and re-adds the building when its current pool instance is still available. After a game restart, undo clears the persistent record; the building may return after its area is streamed again.
- Dynamic `CObject` instances, mission objects, vehicles, and editor mapping entities are deliberately not targeted by this first implementation.

The World Editor engine callbacks run on the GTA game thread. Host tests and the ARM64 CI build do not replace validation inside GTA SA 2.10 on a device.
