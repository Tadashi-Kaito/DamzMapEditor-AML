# Aturan Pengembangan DamzMapEditor

Dokumen ini menetapkan alur kerja Protected Core + UI Development. Tujuannya menjaga perilaku yang sudah terbukti sambil tetap memungkinkan pengembangan fitur dan tampilan.

## Titik pemulihan yang sudah terbukti

- Build acuan: Build #299.
- Commit acuan: da6b763c5dfefd6bfada2e8306f55b1c678d754f.
- Cabang pemulihan: stable/build-299. Cabang ini menunjuk langsung ke commit Build #299 dan tidak boleh dipakai untuk pekerjaan fitur.
- Log uji pengguna pada Build #299 mengonfirmasi alur preview objek, ganti model, pilih, batal, simpan, dan muat ulang berjalan pada perangkat pengguna. Build ini menjadi baseline perilaku, bukan jaminan bahwa semua kombinasi runtime sudah teruji.

## Area inti yang harus dijaga

Area berikut adalah protected core:

- src/main.cpp: pembuatan entitas, preview hidup, callback konfirmasi/pembatalan, transform, antrean perintah dunia, lifecycle spawn/hapus, dan pengelolaan slot.
- src/map_storage.cpp dan src/map_storage.h: baca/tulis mapping, validasi, atomic save, load/unload, serta kompatibilitas format.
- src/editor_state.h: state entitas, selection, backup, slot, serta penanda placement.
- src/catalog.cpp, src/catalog.h, dan catalog/gta_sa_objects.csv: data dan aturan katalog stock.

Nama callback/lifecycle yang harus tetap diperiksa:
onSpawnEntity, onCycleCatalog, onConfirmCatalogSelection, onCancelCatalogSelection, onTransformOk, onTransformCancel, FlushWorldCommands, dan EnqueueWorldCommand.

Jangan mengubah area inti hanya untuk merapikan UI. Jika perubahan fitur memang memerlukan perubahan di area inti, lakukan perubahan sekecil mungkin dan jelaskan invariant apa yang dijaga.

## Batas pemisahan UI

- Perubahan tampilan, ukuran, warna, label, tata letak, navigasi tab, dan interaksi panel sebaiknya dibatasi pada src/editor_ui.cpp dan src/editor_ui.h.
- UI mengirim niat melalui callback; UI tidak boleh mengambil alih pembuatan, penghancuran, atau lifetime objek game.
- Jangan menyalin logika spawn/delete ke layer UI.
- Bila UI membutuhkan data tambahan, tambahkan antarmuka/state yang jelas; hindari mengubah urutan lifecycle entitas hanya demi tampilan.

## Alur Git yang disarankan

1. Mulai setiap pekerjaan dari main terbaru dan buat branch fitur sendiri, misalnya feature/search-keyboard atau ui/catalog-layout.
2. Buat commit kecil yang fokus pada satu perubahan.
3. Jangan mengembangkan fitur langsung di branch stable/build-299.
4. Gabungkan perubahan setelah tes PR dan build berhasil. Jika perubahan menyentuh protected core, review diff fungsi terkait dan hasil regression check sebelum merge.
5. Setelah satu versi berhasil dibangun dan dinyatakan stabil melalui uji runtime yang relevan, buat branch/titik pemulihan stabil baru dengan nama versi/build yang sesuai.

## Pemeriksaan wajib sebelum build dibagikan

GitHub Actions harus lulus seluruh tahapan berikut:
- tes host map_storage_tests;
- tes katalog stock catalog_tests;
- pemeriksaan invariant protected core pada tests/protected_core_checks.py;
- kompilasi Android NDK r26d untuk arm64-v8a;
- pemeriksaan ELF AArch64 dan arsip ZIP hasil build.

Untuk perubahan yang menyentuh lifecycle inti, tinjau juga alur berikut:
1. Spawn model awal menghasilkan satu preview.
2. Sebelumnya/Berikutnya mengganti preview pada key entitas yang sama, tanpa menumpuk objek lama atau menjalankan perintah preview usang.
3. PILIH mengonfirmasi model dan membuka transform.
4. CANCEL pada pemilih menghapus preview sementara.
5. SIMPAN hanya menandai placement baru sebagai tersimpan setelah atomic save berhasil.
6. Batal sebelum penyimpanan menghapus placement baru; Batal pada entitas lama memulihkan transform tanpa menghapus entitas.
7. Load/Unload slot tidak meninggalkan entitas dunia atau menghapus data mapping yang sudah tersimpan.
8. Spawn kendaraan dan aktor tetap diperiksa ketika perubahan menyentuh jalur spawn umum.

Tes statis dan host tidak dapat mensimulasikan seluruh engine GTA. Perubahan yang memengaruhi runtime tetap membutuhkan pemeriksaan log/perangkat sebelum perilakunya dinyatakan terverifikasi.

## Jika pemeriksaan gagal

- Jangan membagikan artifact dari build yang gagal.
- Hentikan perubahan lanjutan yang bergantung pada bagian gagal.
- Bandingkan diff dengan commit/branch stabil terakhir.
- Perbaiki penyebabnya atau revert commit bermasalah, lalu ulangi pemeriksaan penuh.
- Jangan menghapus tes hanya untuk membuat workflow hijau.

Aturan ini mengurangi risiko regresi dan membantu pemulihan; tidak ada proses yang dapat menjamin bug tidak akan pernah muncul.


## Penanda pilihan dan animasi aktor

- Penanda pilihan dirender melalui marker dunia GTA dengan satu identifier stabil. Marker hanya diperbarui pada game thread dan disembunyikan ketika tidak ada entitas terpilih yang hidup.
- Jangan membuat marker dengan identifier baru setiap frame; marker harus memakai identifier yang sama agar tidak memenuhi pool marker.
- `CEntity::UpdateRwMatrix()` bersifat inline pada build Android 2.10, bukan simbol ekspor untuk `GetSym`. Setelah mengubah rotasi aktor, salin basis dan posisi `CMatrix` ke `RwFrame::modelling`, invalidasi flag identitas/orthonormal RenderWare, lalu panggil `CEntity::UpdateRwFrame()`.
- Saat rotasi pertama mengubah aktor dari simple transform ke full matrix, pertahankan posisi dari root `RwFrame::modelling` yang sedang dirender (gunakan simple transform hanya sebagai fallback). Setelah API orientasi dipanggil, pulihkan koordinat posisi sebelum sinkronisasi RenderWare; rotasi tidak boleh menggeser aktor, termasuk sumbu Z.
- Animasi aktor disimpan sebagai metadata pada entitas mapping. UI hanya mengubah pilihan; penerapan animasi dilakukan pada game thread setelah actor memiliki RenderWare clump yang valid.
- Daftar animasi menggunakan pasangan animation group dan animation ID stock yang sudah diverifikasi dari definisi GTA SA Android. Jangan memasukkan ID animasi tebakan.
- Jika menambah animasi atau kategori, pastikan group/ID cocok dan periksa perilaku pada beberapa model aktor. Tidak semua animasi cocok untuk semua rig.
- Penghapusan entitas harus membersihkan cache animasi runtime. Jangan memanggil fungsi animasi GTA langsung dari thread render/UI.


## Pemeriksaan katalog dan streaming model

- Sebelum memanggil CStreaming::RequestModel untuk model biasa, periksa entri streaming model yang bersangkutan.
- Jika status model sudah loaded, jangan kirim RequestModel ulang; lanjutkan ke jalur resident yang sudah ada.
- Model non-resident dengan CD size nol harus ditolak sebelum masuk ke CStreaming, dan alasan penolakan harus dicatat di log.
- Log sebelum dan sesudah RequestModel harus membedakan apakah crash terjadi di dalam panggilan engine atau pada pemeriksaan status setelahnya. Jangan menganggap log "before-RequestModel" saja membuktikan bahwa seluruh request telah diproses.
- Saat mengubah pemeriksaan ini, pertahankan generasi preview, antrean perintah, dan lifecycle spawn/replace yang sudah dilindungi.
