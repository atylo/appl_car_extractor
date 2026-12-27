# CAR Extractor

A standalone C++17 command-line extractor for Apple's compiled asset catalogs (`Assets.car`). It reads the BOM container and the CAR-specific tables directly, enumerates renditions, and extracts supported assets without linking against Apple's private `CoreUI.framework` or `Bom.framework`.

The project is a reverse-engineered, read-only implementation of selected parts of Apple's asset-catalog pipeline. It can decode several raster formats to PNG, preserve other payloads as files, and record entries it cannot process in a manifest. It is not a replacement for CoreUI's full rendition-selection and rendering system.


## Features implemented

### BOM and CAR parsing

- Checks the `BOMStore` magic and reads the BOM header, block-pointer table, and named-block table.
- Handles the BOM container's big-endian fields separately from the little-endian CAR-specific structures.
- Reads named blocks and traverses the BOM tree structure by descending to the leftmost leaf and following the leaf-node forward links.
- Requires the `KEYFORMAT` and `RENDITIONS` named blocks. `FACETKEYS` is optional and is used to map rendition identifiers to human-readable asset names.
- Builds the full rendition-key attributes needed for internal-reference matching. It also reads the identifier, idiom, and other selected key values used during extraction and naming.
- Reads selected `csiheader` metadata: width, height, scale factor, pixel format, layout, source filename, TLV length, and rendition-data length.
- Recognizes and names a range of known rendition-layout and compression-type values. A recognized layout name does not imply that its rendering semantics are implemented.

The current tree walker decides which of each leaf entry's two referenced blocks is the key and which is the value using their relative sizes. This works for the catalog structures used during development, but remains a heuristic that should be validated against more BOM/CAR variants.

### Asset naming and manifest

- Prefers the original source filename stored in rendition metadata. For image output, its extension is replaced with `.png`; for raw file renditions, the original extension is retained when it looks usable.
- Falls back to an asset name derived from `FACETKEYS` or `asset_<identifier>`, with scale/idiom information where available.
- Replaces filesystem-invalid filename characters and adds numeric suffixes when output names collide.
- Writes `manifest.txt` with one row per rendition, including index, asset name, original filename, dimensions, scale factor, pixel format, layout, compression, and extraction/skip status.
- Records skipped entries with a reason rather than silently omitting them.
- Prints extraction totals and counts grouped by skip reason.

### Raster output

Supported raster output paths include:

- 8-bit RGBA PNG.
- 8-bit grayscale-plus-alpha PNG.
- 16-bit RGBA PNG for supported wide/RGBW paths.
- 16-bit grayscale-plus-alpha PNG for supported GA16 paths.

`stb_image_write` is used for 8-bit PNG output. The 16-bit PNG writer is implemented in the project and reuses stb's zlib compressor. The stored pixel buffers are treated as premultiplied-alpha data and converted to straight alpha for PNG output.

### Pixel formats

| Pixel format | Current handling |
|---|---|
| `ARGB` | Supported. The stored byte order is treated as BGRA and reordered for RGBA PNG output. |
| `GA8` | Supported as grayscale plus alpha. |
| `RGB5` | The packed 16-bit x1R5G5B5-style data is expanded to 8-bit RGBA. |
| `GA16` | Supported by the extended pixel decoder and 16-bit PNG writer for applicable rendition paths. |
| `RGBW` | Supported by extended/wide paths, including 16-bit output and the wide PaletteImg path. |
| Other formats | Not generally decoded as raster images; unsupported formats are recorded in the manifest. Some texture/compressed payloads are preserved as files instead. |

The ordinary ARGB and GA8 paths reconstruct row stride when the decoded pixel buffer contains row padding. The extended decoder also handles the pixel formats and deep/wide sample paths listed above, subject to each compression decoder's constraints.

## Compression and payload support

The table describes what this program currently does with the known compression values in its enum. “Extracted” means the payload is written in a usable or partially interpreted container format; it does **not** mean the texture/video content is decoded to PNG.

| Value | Name | Current handling |
|---:|---|---|
| 0 | Uncompressed | Decodes supported pixel formats to PNG. |
| 1 | RLE | Decodes row-based RLE data when the encoded unit size matches the pixel format. |
| 2 | Zip | Inflates pixel data using the vendored miniz `tinfl` implementation. The wrapper tries GZIP first, then zlib-wrapped and raw DEFLATE. |
| 3 | LZVN | Decodes pixel data using a small wrapper around Apple's low-level LZVN decoder from the vendored LZFSE source. |
| 4 | LZFSE | Decodes pixel data using Apple's open-source LZFSE decoder. |
| 5 | JPEG-LZFSE | Decodes the JPEG colour plane and the LZFSE-compressed alpha plane. Writes PNG when non-opaque alpha is present; writes the JPEG directly when the image is opaque. |
| 6 | Blurred | Decodes the radiosity/blurred pixel representation using the embedded low-resolution grid and reconstruction filter. The current path is for four-byte pixels. |
| 7 | ASTC | Unwraps the packed payload and writes ASTC data when recognized; ATEC or other payloads are preserved as `.atec` / `.bin` as appropriate. It does not decode ASTC blocks to PNG. |
| 8 | PaletteImg | Decodes quantized palette-image data, including the ARGB palette path and the wide RGBW path, to PNG. |
| 9 | HEVC | Extracts the image payload from the HEVC rendition wrapper as `.heic`; it does not decode the image to PNG. |
| 10 | DeepMapLZFSE | Decodes legacy `dmap` data using the raw, default, lossless, and palette methods implemented in `deepmap2_decode.cpp`, including 256×256 tile handling. |
| 11 | DeepMap2 | Decodes the `dmp2` raw, default, lossless, and palette methods implemented in `deepmap2_decode.cpp`. The wide RGBW path is supported for non-palette methods. |
| 12 | DXTC | Unwraps the packed payload. A recognized ATEC format-42 BC7 payload is converted to a DDS file; other payloads are preserved rather than decoded to PNG. |

### Chunked pixel streams

The CELM stream reader checks the rendition flags for the chunked-data bit. When set, the length field is treated as a chunk count and the code reads per-chunk row counts and compressed sizes from the KCBC-style chunk records. The stream path is used for LZFSE, LZVN, and Zip data. The DeepMap and DeepMap2 decoders also contain their own KCBC segment handling.

### Special rendition data

- **Raw-data renditions:** Recognizes the raw-data wrapper, copies its payload to a file, and LZFSE-decompresses it when the wrapper flags are nonzero. The extension is inferred from the pixel-format tag where known (`JPEG`, `HEIF`, `PDF`, `SVG`) and is overridden by a usable original filename extension. Otherwise it uses `.dat`.
- **Internal references:** Handles layout value `1003` when a type-`1010` TLV link is present. It matches the link's attribute tokens against the full keys of other renditions, decodes the target rendition once, crops the requested rectangle, and accounts for the coordinate-origin Y flip. Decoded targets are cached during the run. Missing or ambiguous targets are reported as skipped.
- **ATEC to DDS:** Converts the recognized ATEC format-42 BC7 block payload to a DX10-style DDS container. Other ATEC variants are retained as `.atec` rather than interpreted.

## Not implemented or incomplete

The tool is deliberately conservative: it skips unsupported entries and explains why in `manifest.txt`. Current limitations visible in the source include:

### Compression and image decoding

- ASTC block decoding to PNG. The current code extracts the compressed payload; it does not decompress ASTC texture blocks.
- General DXTC/texture decoding. Only the recognized ATEC BC7 format-42 case is wrapped as DDS; other payloads are preserved.
- HEVC/HEIF image decoding to PNG. HEVC renditions are extracted as `.heic` files only.
- Compression values not explicitly handled by the current dispatch, including unknown or future values.
- Additional variants of JPEG-LZFSE, Blurred, RLE, PaletteImg, DeepMap, and DeepMap2 that do not match the structures, component counts, or methods currently implemented.

### Rendition types and CoreUI layout behavior

- External-link resolution (layout value `1001`).
- Layer-stack and layered-icon assembly (including layout value `1002`).
- Packed-image interpretation beyond the internal-reference cropping path.
- Named-content, thinning-placeholder, texture, texture-image, color, multisize-image-set, layer-reference, content-rendition, and recognition-object semantics.
- Color renditions are recognized by layout and skipped; they are not exported as color values or serialized color profiles.
- Three-part, nine-part, tile, scale, and other slice-layout semantics are named but not reconstructed or rendered as CoreUI would render them.
- Vector, PDF, and SVG rasterization. Raw SVG/PDF payloads can be extracted, but the program does not render them.
- Higher-level asset selection behavior: trait matching, appearance selection, scale/idiom fallback, localization, and CoreUI's rendition-selection rules.

### Parser and application improvements

- More exhaustive bounds checking for every BOM block index, block offset/length, tree-node pointer, and rendition-specific structure. The parser has basic checks, but should not yet be treated as hardened against maliciously malformed catalogs.
- Replace or further validate the key/value size heuristic in `walkTree` against more catalog samples and BOM variants.
- Support additional named catalog blocks and metadata beyond `KEYFORMAT`, `FACETKEYS`, and `RENDITIONS`.
- Reduce peak memory use. The full CAR file is loaded into memory, and tree entries are copied into vectors.
- Add list-only mode, filtering, selective extraction, and configurable verbosity/debug output.
- Add automated regression tests and small test catalogs covering supported paths and multiple CAR/macOS generations.
- Improve `build.bat` error handling: it currently continues to its success message even if an earlier compiler or linker command fails.


## Relationship to Apple's frameworks

This project is an independent, read-only implementation of selected parts of the asset-catalog pipeline; it is not a replacement for CoreUI's renderer.

- `CoreUI.framework` provides the higher-level catalog and rendition machinery. Relevant class names visible in the supplied x86-64 CoreUI image include `CUICatalog`, `CUICommonAssetStorage`, `CUIRenditionKey`, and `CUIThemeRendition`. CoreUI also has distinct raw-data, raw-pixel, internal-link, external-link, layer-stack, texture, and other rendition implementations. This extractor covers only a subset of those paths.
- `Bom.framework` exposes general BOM storage and tree APIs such as `BOMStorageOpen`, `BOMStorageGetNamedBlock`, `BOMTreeOpenWithName`, and BOM tree iterators. This project does not call those APIs; it reads the relevant BOM structures directly from the file and traverses the tables it needs.
- The supplied CoreUI image contains decoder-related symbols and strings for quantized images, Deepmap/Deepmap2, JPEG-LZFSE, and HEVC. Those references help identify where the remaining format gaps are, but they do not mean those formats are implemented here.