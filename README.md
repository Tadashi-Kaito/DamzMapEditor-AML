# DamzMapEditor-AML (`libDamzMapEditor64.so`)

Plugin **Android Mod Loader (AML) 64-bit (`arm64-v8a`)** untuk GTA San Andreas Android (2.10 ARM64) dengan antarmuka **Tall Right Rail** berbasis Dear ImGui `v1.91.8`.

## Fitur Utama
- **Tall Right Rail (slide-in):** Mode `Hidden`, `Chip`, `Rail` (`Maps` | `Catalog` | `Edit`), dan `Gizmo` (`TransformOnly`).
- **OK / Cancel Atomic:** `OK` menyimpan perubahan secara atomic (`.tmp` → `rename`), `Cancel` mengembalikan transform dari backup awal, lalu otomatis kembali ke tab `Catalog`.
- **Multi-Slot JSON Storage:** `mapping_X.json` dengan `coord_space: "world"` dan kunci unik `(owner_slot, uid)` menggunakan custom JSON parser ringan tanpa dependency eksternal.
- **Entitas:** `Objects` (`sa_stock`, siap dikembangkan ke `samp_local`), `Actors` (metadata animasi `dict`, `name`, `loop`), dan `Vehicles` (khusus kendaraan darat; `Boat`, `Plane`, dan `Heli` otomatis difilter).

## Struktur Data Perangkat
`/storage/emulated/0/Android/data/com.rockstargames.gtasa/files/DamzMods/MapEditor/`
- `maps/` — File slot `mapping_X.json`
- `catalog/` — Daftar entitas tambahan (opsional)
- `icons/` — Ikon kategori/entitas (opsional)

## Build
Dikonfigurasi dengan **CMake + Android NDK `r26d`** dan GitHub Actions (`.github/workflows/build.yml`).
