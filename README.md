# DamzMapEditor-AML (libDamzMapEditor64.so)

Plugin Android Mod Loader 64-bit (arm64-v8a) untuk GTA San Andreas Android 2.10 dengan UI Tall Right Rail berbasis Dear ImGui v1.91.8.

## Fitur dan alur UI

- Tall Right Rail: panel vertikal slide-in dari sisi kanan dengan mode Hidden, Chip, Rail, dan Gizmo.
- Tiga tab utama: Maps untuk slot, Catalog untuk mencari/memilih entitas, dan Edit untuk pengaturan UI serta kecepatan transform.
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
- SA-MP custom assets: folder `SA-MP/models`, `SA-MP/textures`, dan `SA-MP/collision` sudah dibuat otomatis, tetapi loader runtime DFF/TXD/COL belum tersedia. File custom belum bisa dijanjikan dapat di-spawn sampai registrasi model, TXD, collision, dan lifetime streaming diimplementasikan dan diuji.


## World Editor (Model ID + exact instance selection)

The **Dunia** tab accepts a stock GTA model ID and uses the active camera raycast
to preview only the `CBuilding` instance currently under the crosshair. A Model ID
identifies an asset type, not a unique placement: many trees, fences, lamps, or
building pieces can share the same model ID. A requested ID must match the actual
raycast hit before the marker is shown.

- **Tampilkan Objek ID Ini** marks one exact instance, not every placement using
  that ID. The selected identity includes model ID, world position, and the
  entity's random seed.
- **Tambahkan Instance ke Grup** stages the exact raycast instance. To remove a
  multi-part structure, aim at each component, enter that component's model ID,
  preview it, and explicitly add it to the same group. The UI shows the staged
  instance count before deletion. Duplicate staging of the same instance is blocked.
- **Hapus Grup** removes only the staged pointers after re-validating their model
  IDs, positions, random seeds, and building-pool validity on the game thread.
  It never expands a deletion to every world instance with the same model ID.
- Removed placements are stored in `world_removals.csv` as a group transaction
  (`group ID + model ID + random seed + world position`). New files use version 3;
  version 1 and 2 files remain readable. The `CWorld::Add` filter checks the same
  per-instance identity when placements are streamed back into the world.
- **Kosongkan Grup** discards staged selections without deleting anything.
  **Urungkan Grup Terakhir** clears the last saved group; after a restart the
  affected entities return as the area streams again.
- The World Editor targets stock static `CBuilding` entities. Dynamic `CObject`
  instances, mission objects, vehicles, and editor mapping entities remain
  outside this first implementation.

This design intentionally avoids relying on the `GetBuildingPool` and
`CEntity::GetColModel` exports because they are not resolved in the tested game
environment. It also avoids treating the model ID as a unique instance identifier.
Host tests and ARM64 CI do not replace validation inside GTA SA 2.10 on a device.
