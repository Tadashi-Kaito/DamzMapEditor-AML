DAMZMapEditor — SA-MP asset pack

This folder accepts local SA-MP-style object assets that you are authorized to use.
The plugin ZIP does not include third-party GTA/SA-MP model binaries. A database
record or DFF/TXD filename is metadata, not the downloadable asset itself.

Folder layout:
  MapEditor/SA-MP/objects.csv       optional manifest
  MapEditor/SA-MP/models/*.dff
  MapEditor/SA-MP/textures/*.txd
  MapEditor/SA-MP/collision/*.col   reserved; custom COL is not loaded yet

Automatic discovery:
- Put a DFF in models/ and a TXD with the same basename in textures/.
  Example: models/bench.dff + textures/bench.txd appears automatically in the
  dedicated SA-MP object list after the game is restarted.
- Automatically assigned negative virtual IDs are stable for a given basename.
- An orphan DFF without a matching TXD is not exposed as a ready catalog object.
- If several DFFs share one TXD, or the TXD has a different name, add a row
  to objects.csv to explicitly connect the filenames.

Optional manifest format:
  type,modelId,name,category,source,vehicleClass,modelName,aliases,baseModelId,dffFile,txdFile

Example:
  object,-2000,Custom Wall,SA-MP Custom,samp_local,land,wall,wall,1225,wall.dff,wall.txd

Base/collision behavior:
- baseModelId must identify a stock GTA SA object. It supplies the engine object
  and approximate stock collision while the custom DFF supplies the visible mesh.
- 1225 (Barrel 4) is the fallback if the manifest base ID is blank or is not
  present in DAMZ's embedded stock object catalogue. This is a generic collision
  fallback only; choose a better matching stock object when possible.
- Custom COL replacement is not implemented in this build.

Runtime behavior:
- The plugin loads TXD first, then reads the DFF clump and clones its first Atomic.
  This supports simple/static single-Atomic object models. Multi-Atomic DFFs and
  custom COL files are not guaranteed in this phase.
- The stock GTA object ID is used for streaming and CObject creation; the negative
  SA-MP virtual ID is kept only as the DAMZ asset key and is never passed to GTA's
  stock streaming table.
- Restart GTA SA after replacing an asset because loaded model assets are cached.

Asset responsibility:
- DFF/TXD/COL files are not bundled because they may be proprietary game assets
  or third-party assets with separate redistribution terms. Only use assets you
  have permission to use and install.
