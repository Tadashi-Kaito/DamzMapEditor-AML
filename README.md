# DamzMapEditor-AML (libDamzMapEditor64.so)

Plugin Android Mod Loader 64-bit (arm64-v8a) untuk GTA San Andreas Android 2.10 dengan UI Tall Right Rail berbasis Dear ImGui v1.91.8.

## Fitur dan alur UI

- Tall Right Rail: panel vertikal slide-in dari sisi kanan dengan mode Hidden, Chip, Rail, dan Gizmo.
- Tiga tab utama: Maps untuk slot, Catalog untuk mencari/memilih entitas, dan Edit untuk pengaturan UI serta kecepatan transform.
- Transform focus: setelah entitas dipilih, rail disembunyikan dan kontrol posisi/rotasi/skala tampil. OK menyimpan perubahan; bila penyimpanan gagal, mode edit dan backup tetap aktif. Cancel mengembalikan transform awal.
- Multi-slot JSON: file mapping_X.json, koordinat world, dan key lengkap (owner_slot, uid 64-bit) tanpa pemotongan UID.
- Atomic save: tulis ke .tmp, flush dan fsync, lalu rename ke file tujuan.
- Parser JSON ringan tanpa library eksternal, dengan validasi data world dan slot.
- Entitas: objek GTA SA (sa_stock; katalog dapat diperluas dengan samp_local), Actors/ped dengan metadata animasi (dict, name, loop), dan kendaraan darat saja. Boat, Plane, dan Heli otomatis difilter.

Data perangkat: /storage/emulated/0/Android/data/com.rockstargames.gtasa/files/DamzMods/MapEditor/
- maps/ — file mapping_X.json
- catalog/ — katalog tambahan custom.csv
- icons/ — ikon kategori opsional

Build: Android NDK r26d, CMake, Dear ImGui v1.91.8, header AML. Workflow menjalankan tes host penyimpanan sebelum build arm64-v8a.
