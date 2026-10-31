# SHADERS — where Silent Hill: The Short Message keeps its shaders (counts and sizes only)

Point-in-time survey (2026-10-14) of a local copy of the title. The helper scripts named below (`mac/*.py`, `mac/*.sh`) are not part of this repository. Read-only parsing of container
**metadata** (table of contents, directory indexes, shader-archive TOC). No shader bytecode was decoded, decompressed
or executed; the game folder was not modified.
Scripts: `mac/ue_index.py` (UE4 .utoc + .pak v11 indexes), `mac/ue_shaderlib.py` (FSerializedShaderArchive TOC).
Raw output: `mac/data/shaders_v2.json`, `mac/data/shaderlib.json` (`shaders_v1.json` is the round-1 parser's output
and mislabels chunk types, see the correction below).

## Engine generation (correction to round 1)
The containers are **UE4.26/4.27 IoStore** (utoc version 3, UE4 `EIoChunkType` numbering), not UE5:
`global.utoc` holds exactly LoaderInitialLoadMeta + LoaderGlobalNames + LoaderGlobalNameHashes (the UE4 zen-loader
global container), and `pakchunk0-ps5.utoc` holds ExportBundleData/BulkData/ContainerHeader. Round 1's
`ue_containers.py` applied UE5 numbering and reported "ShaderCodeLibrary/ShaderCode" in global.utoc — that was wrong.
Shader archive version is 2 (`GShaderCodeArchiveVersion` of UE4.26/4.27).

## Containers (shpc/content/paks)
| File | Size | Content |
|---|---:|---|
| pakchunk0-ps5.ucas/.utoc | 14,078,185,984 / 4,142,628 | 14,461 chunks, uncompressed, unencrypted: 11,082 .uasset (5.69 GB) + 277 .umap (28.6 MB) + 3,101 .ubulk (8.36 GB). **No shader files** in the IoStore directory index |
| pakchunk0-ps5.pak (v11) | 2,999,654,705 | 5,996 files, index unencrypted, no compression: Wwise audio (1,967 .wem 2.63 GB + 12 .bnk 219 MB), fonts, localisation, config, **and the shaders** |
| global.ucas/.utoc | 1,213,856 / 549 | UE4 loader globals (name map, initial-load meta) |

## Shader files (all in pakchunk0-ps5.pak, stored uncompressed in the pak)
| File | Bytes | Shader maps | Shaders | By stage (UE4 EShaderFrequency) | Code bytes (stored → uncompressed) | Largest |
|---|---:|---:|---:|---|---|---:|
| Shpc/Content/ShaderArchive-Shpc_Chunk0-SF_PS5.ushaderbytecode | 32,734,600 | 284 | **9,620** | Pixel 6,407 · Vertex 2,891 · Geometry 242 · Compute 80 | 32,324,264 → 39,959,144 | 12,893 |
| Shpc/Content/ShaderArchive-Global-SF_PS5.ushaderbytecode | 6,922,368 | 187 | **2,230** | Compute 1,075 · Pixel 1,043 · Vertex 101 · Geometry 4 · RayGen 2 · RayMiss 2 · RayHitGroup 3 | 6,821,186 → 9,155,231 | 24,363 |
| Engine/GlobalShaderCache-SF_PS5.bin | 902,370 | — | — | format not parsed (size only) | — | — |

**Total: 11,850 unique shader entries, 39.1 MB stored / 49.1 MB uncompressed bytecode** (+0.9 MB global cache).
TOC + code = file size exactly for both archives (101,182 + 6,821,186 = 6,922,368; 410,336 + 32,324,264 = 32,734,600),
so the parse is consistent.

## What this means for the graphics workstream (SH-SCAN / GFX)
- Every shader entry has `UncompressedSize > Size`: the per-shader code is compressed (UE4 shader-library
  compression, typically Oodle or LZ4 on console). Walking real PS5 AGC binaries for SH-SCAN needs that decompressor
  first; the method byte is not stored per entry in v2 archives (it is a project setting) — **open: identify the codec**
  (tracked as item MAC-SHADERS-CODEC).
- Stage mix to plan for: ~7,450 pixel, ~3,000 vertex, ~1,155 compute, **246 "Geometry"** (UE4 SF_Geometry; on PS5
  these are likely the primitive/NGG path — Metal has no geometry stage, so these hit the GM-SPIRV-TARGET "no
  geometry" rule and need mesh-shader or vertex-amplification emulation: item GFX-SH-GEOMETRY), and **7 ray-tracing
  shaders** in the global archive (RayGen 2, RayMiss 2, RayHitGroup 3; Metal ray tracing exists but nothing in the
  backend handles them yet: item GFX-SH-RAYTRACING). Whether the game ever binds the RT/geometry shaders at runtime
  is unknown from static metadata.
- At runtime the guest uploads AGC binaries to GPU memory; AnyPS5's recompiler sees them there, so the archive is
  mainly useful for an **offline** pre-translation/cache (SH-CACHE) and for counting the shader corpus.
