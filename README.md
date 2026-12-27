# CAR Extractor

A standalone C++ command-line extractor for Apple's compiled asset catalogs (`Assets.car`). It reads the BOM container and the CAR-specific rendition tables directly, then exports supported raster renditions as PNG and raw-data renditions as their original file formats where possible.

The project does **not** link against Apple's private `CoreUI.framework` or `Bom.framework`. It implements the read-only parsing and decoding paths itself, so it can be built and run on Windows.

## Features implemented

### BOM and CAR parsing

- Validates the `BOMStore` file magic and reads the BOM header, block-pointer table, and named-block table.
- Handles the BOM container's big-endian fields and the CAR-specific little-endian data separately.
- Traverses the BOM tree leaf chain to read named CAR tables.
- Reads `KEYFORMAT` and `RENDITIONS`; reads `FACETKEYS` when present to map rendition identifiers to asset names.
- Parses rendition keys and selected `csiheader` metadata, including dimensions, scale information, pixel format, layout, original source filename, and rendition-data length.
- Recognizes and labels known rendition-layout and compression-type values. A layout name being recognized does not mean that layout's rendering semantics are implemented.

The parser currently expects the catalog to contain the named `KEYFORMAT` and `RENDITIONS` blocks. `FACETKEYS` is optional; when it is absent or an identifier has no name, the manifest uses an `asset_<id>` fallback.

### Extraction and output

- Writes supported pixel renditions as PNG using `stb_image_write`.
- Extracts raw-data renditions to files rather than attempting to render them. The raw-data path can preserve formats such as JPEG, HEIF, PDF, and SVG when their rendition metadata identifies them; other payloads use a `.dat` fallback or a usable source-file extension.
- Uses the original source filename from the rendition metadata when available. Otherwise, it falls back to the asset name and scale/idiom information.
- Sanitizes filesystem-invalid filename characters and adds a numeric suffix when output names collide.
- Writes `manifest.txt` in the output directory with one row per rendition, including the asset name, original filename, dimensions, scale, pixel format, layout, compression, and extraction/skip status.
- Reports totals and grouped skip reasons on the console. Unsupported entries are recorded in the manifest instead of being silently discarded.

### Raster pixel formats

For ordinary pixel renditions, the current PNG path supports:

- `ARGB`: four bytes per pixel. The stored byte order is handled as BGRA and converted to RGBA for PNG output.
- `GA8`: grayscale plus alpha, two bytes per pixel.

The decoder also accounts for row padding in ordinary pixel buffers. Deepmap decoders can produce either two- or four-component output. Palette-image decoding currently supports the four-byte BGRA palette form, not CoreUI's RGBW palette variant.

### Compression and special rendition data

The current code handles these pixel compression types:

| Compression value | Name in the code | Current support |
|---:|---|---|
| 0 | Uncompressed | Supported |
| 2 | Zip | Supported through an inflate wrapper (GZIP is detected first, with zlib/raw-DEFLATE fallbacks) |
| 3 | LZVN | Supported, including KCBC chunked pixel data |
| 4 | LZFSE | Supported, including KCBC chunked pixel data |
| 8 | PaletteImg | Supported for the BGRA/`ARGB` path |
| 10 | DeepMapLZFSE | Supported by the legacy `dmap` decoder, including KCBC-wrapped data |
| 11 | DeepMap2 | Supported for the implemented `dmp2` methods and KCBC-wrapped segments |

Additional implemented paths:

- The LZFSE decoder is vendored from Apple's open-source LZFSE project.
- The standalone LZVN wrapper calls the low-level LZVN decoder included in that LZFSE source.
- `DeepMap2` currently handles the `Default`, `Lossless`, and `Palette` encoding methods. Other methods or versions are rejected with a reason.
- Legacy `DeepMap` (`dmap`) currently handles its raw, default, lossless, and palette methods for its supported two- and four-component pixel formats.
- Internal-reference renditions (`InternalReference`, layout value 1003) are resolved through the type-1010 TLV link. The extractor finds the target rendition by its full key, decodes the target atlas, crops the requested rectangle, and accounts for the coordinate-system Y flip. Decoded target renditions are cached during extraction.
- Raw-Data Renditions. The raw-data wrapper is recognized by the on-disk `DWAR` tag. A nonzero raw-data flag is treated as LZFSE-compressed content.

## Not implemented yet

The executable explicitly skips unsupported entries and includes the reason in `manifest.txt`. Current gaps visible in the source include:

### Compression formats

- RLE (compression value 1).
- JPEG-LZFSE (5).
- Blurred (6).
- ASTC (7).
- HEVC (9).
- DXTC (12).
- Unknown or future compression values.

### Pixel formats and palette variants

- Pixel formats other than `ARGB` and `GA8` in the ordinary bitmap path. (like `GA16`)
- The RGBW palette-image variant.
- Additional Deepmap/Deepmap2 component formats, methods, or versions not handled by the current decoders.

### Rendition types and layout semantics

- External-link resolution.
- Layer stacks, layer groups, and other multi-layer content.
- Packed-image and atlas formats beyond the implemented internal-reference crop path.
- Named-content, texture, texture-image, recognition-object, and other specialized rendition payloads.
- Color renditions are identified but currently skipped rather than exported as color data.
- Three-part, nine-part, and other slice/tile layout semantics are named in the layout table, but the tool does not reconstruct or render those layouts as CoreUI does.
- Vector/SVG/PDF rendition interpretation or rasterization. Raw SVG/PDF files may be extracted through the raw-data path, but they are not rendered by this program.
- Animation and other higher-level CoreUI rendering behavior.
- Unsusual KCBC chunk data.

### Parser and application improvements

- More exhaustive validation of BOM block indices, tree-node links, table sizes, and rendition-specific lengths before dereferencing data. The current parser has basic file and length checks, but it is not yet a hardened parser for hostile or deliberately malformed catalogs.
- Replace or further validate the current tree key/value size heuristic against more catalog samples and BOM variants.
- Support additional named catalog blocks and metadata beyond the tables currently consumed.
- Reduce peak memory use. The current implementation loads the complete `.car` file into memory and copies tree keys/values while walking the trees.
- Add command-line options such as list-only mode, filtering, verbose/debug control, and selective extraction.
- Add automated regression tests and a collection of small test catalogs covering multiple macOS/CAR versions and every supported compression path.
- Improve `build.bat` error handling so a failed compile/link stops the script instead of continuing to its success message.


## Relationship to Apple's frameworks

This project is an independent, read-only implementation of selected parts of the asset-catalog pipeline; it is not a replacement for CoreUI's renderer.

- `CoreUI.framework` provides the higher-level catalog and rendition machinery. Relevant class names visible in the supplied x86-64 CoreUI image include `CUICatalog`, `CUICommonAssetStorage`, `CUIRenditionKey`, and `CUIThemeRendition`. CoreUI also has distinct raw-data, raw-pixel, internal-link, external-link, layer-stack, texture, and other rendition implementations. This extractor covers only a subset of those paths.
- `Bom.framework` exposes general BOM storage and tree APIs such as `BOMStorageOpen`, `BOMStorageGetNamedBlock`, `BOMTreeOpenWithName`, and BOM tree iterators. This project does not call those APIs; it reads the relevant BOM structures directly from the file and traverses the tables it needs.
- The supplied CoreUI image contains decoder-related symbols and strings for quantized images, Deepmap/Deepmap2, JPEG-LZFSE, and HEVC. Those references help identify where the remaining format gaps are, but they do not mean those formats are implemented here.