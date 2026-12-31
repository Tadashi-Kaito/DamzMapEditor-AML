DAMZMapEditor — SA-MP asset pack

This folder is prepared for model assets that you are authorized to use. The plugin ZIP
does not include third-party GTA/SA-MP model binaries. GTAStuff's model database is
a metadata/index source; a model name, preview, or DFF/TXD filename is not itself
the downloadable asset.

Folder layout (created by DAMZMapEditor):
  MapEditor/SA-MP/objects.csv
  MapEditor/SA-MP/models/*.dff
  MapEditor/SA-MP/textures/*.txd
  MapEditor/SA-MP/collision/*.col

Setup:
1. Keep the provided objects.csv.example as a reference and create objects.csv.
2. Put each matching DFF in models/ and TXD in textures/.
3. In objects.csv, set dffFile and txdFile to the exact filenames.
4. Use a verified stock GTA SA baseModelId. This phase uses the stock base model
   for the engine object/collision; standalone custom COL replacement is not yet
   supported. The collision/ folder is reserved for a future loader update.
5. Restart GTA SA after replacing an asset because loaded model assets are cached.

Important:
- An entry is READY only when both referenced DFF and TXD exist and are non-empty.
- Positive GTAStuff model IDs (18632..19999) are database identifiers accepted by
  the catalog parser. They are not guaranteed to be SA-MP runtime virtual IDs.
- Negative SA-MP virtual IDs (-1000..-30000) are supported by the manifest path.
- Do not assume a database ID is safe to spawn directly; the plugin uses baseModelId
  for the live engine object in this implementation.
- DFF/TXD/COL files are not bundled because they may be proprietary game assets or
  third-party assets with separate redistribution terms. Only add files you have
  permission to use and redistribute.
- The current runtime loader is still being validated on GTA SA Android 2.10 ARM64.
