// carextract.cpp
//
// Extracts images, raw data (PDF/text/binary), and JPEG/HEIF assets from
// an Apple compiled asset catalog (Assets.car). Two format layers are
// involved: the outer BOM container (proven big-endian) holds named,
// tree-indexed blocks; the CAR-specific content inside those blocks
// (KEYFORMAT, FACETKEYS, csiheader, rendition data) is a separate,
// little-endian layer built on top. Struct layouts and enum values are
// cross-checked against blog.timac.org's CAR format writeup and the
// iineva/bom Go reference implementation.
//
// Supported:
//   - Raw Data / JPEG / HEIF renditions: dumped verbatim
//   - Uncompressed, LZFSE-, LZVN-, and zip-compressed ARGB/GA8 pixel
//     renditions (both the simple and row-sliced CUIThemePixelRendition
//     layouts), decoded to PNG via stb_image_write (public domain,
//     single header, vendored from https://github.com/nothings/stb)
//   - LZFSE decoding uses Apple's own unmodified open-source decoder,
//     vendored from https://github.com/lzfse/lzfse. LZVN decoding uses a
//     thin wrapper (lzvn_decode_buffer.c) around the low-level lzvn_decode()
//     from that same repo -- Apple's public API only exposes one-shot LZFSE
//     decoding, not standalone LZVN, so this wrapper calls the internal
//     function using the exact calling convention found in LZFSE's own
//     LZVN sub-block handling code. Zip decoding uses miniz's standalone
//     tinfl (inflate-only) module, vendored from
//     https://github.com/richgel999/miniz
//
// Not implemented (reported per-entry with a reason, never guessed at):
//   - rle, palette-img (extracts broken, distorted) , astc, deepmap-lzfse,
//     and Apple's own "unknow(10)" compression?
//     -- no known public reference exists for any of these
//
// Build (MinGW64/MSYS2). IMPORTANT: compile the LZFSE/LZVN/miniz .c files
// with gcc, not g++ -- g++ applies C++ rules even to .c files by default,
// and this code uses `goto` patterns that are legal C but not legal C++:
//
//   gcc -c lzfse_src/lzfse_decode.c -o lzfse_decode.o
//   gcc -c lzfse_src/lzfse_decode_base.c -o lzfse_decode_base.o
//   gcc -c lzfse_src/lzfse_fse.c -o lzfse_fse.o
//   gcc -c lzfse_src/lzvn_decode_base.c -o lzvn_decode_base.o
//   gcc -c lzfse_src/lzvn_decode_buffer.c -o lzvn_decode_buffer.o
//   gcc -c miniz_src/miniz_tinfl.c -o miniz_tinfl.o
//   gcc -c miniz_src/zip_decode_buffer.c -o zip_decode_buffer.o
//   g++ -std=c++17 -O2 -c carextract.cpp -Ilzfse_src -Iminiz_src -Iextra_src -o carextract.o
//   g++ -std=c++17 -O2 -static-libgcc -static-libstdc++ -o carextract.exe carextract.o lzfse_decode.o lzfse_decode_base.o lzfse_fse.o lzvn_decode_base.o lzvn_decode_buffer.o miniz_tinfl.o zip_decode_buffer.o
//
//   -static-libgcc -static-libstdc++ statically links only those two
//   runtime libraries (the ones actually missing outside an MSYS2 shell's
//   PATH), unlike a blanket -static which also pulls in winpthread and
//   inflates the binary by several MB for no benefit here. If
//   libwinpthread-1.dll also turns out to be missing (check with `ldd`
//   from an MSYS2 shell), add just that one statically too:
//   -Wl,-Bstatic,--whole-archive -lwinpthread -Wl,--no-whole-archive -Wl,-Bdynamic
//
// Usage:
//   carextract.exe Assets.car output_folder

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "extra_src/stb_image_write.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <vector>
#include <map>
#include <string>
#include <iostream>
#include <algorithm>
#include <filesystem>
extern "C" {
#include "lzfse_src/lzfse.h"
#include "lzfse_src/lzvn_decode_buffer.h"
#include "miniz_src/zip_decode_buffer.h"
}
#include "deepmap2_decode.h"

namespace fs = std::filesystem;

// ---------- CAR/asset-layer enums --------------------------------------
// Names and values from Apple's CoreUI private framework, as documented
// publicly by blog.timac.org and the iineva/bom reference implementation.

enum class RenditionAttributeType : uint32_t {
    ThemeLook = 0, Element = 1, Part = 2, Size = 3, Direction = 4,
    Placeholder = 5, Value = 6, ThemeAppearance = 7, Dimension1 = 8,
    Dimension2 = 9, State = 10, Layer = 11, Scale = 12, Unknown13 = 13,
    PresentationState = 14, Idiom = 15, Subtype = 16, Identifier = 17,
    PreviousValue = 18, PreviousState = 19, HorizontalSizeClass = 20,
    VerticalSizeClass = 21, MemoryLevelClass = 22, GraphicsFeatureSetClass = 23,
    DisplayGamut = 24, DeploymentTarget = 25,
};

// Layout type values and names verified against real CoreUI disassembly
// (dbg.re's "A Deep Dive into Apple's .car File Format", Jan 2026).
// Layout 1003 (InternalReference) isn't in CoreUI's own gRenditionTypes
// dispatch table by that dbg.re's account, but it's real and meaningful in
// files regardless -- always paired with a TLV type-1010 InternalLink
// entry and zero rendition-data bytes; see findInternalLinkTLV below.
enum class RenditionLayoutType : uint16_t {
    OnePartFixedSize = 10, OnePartTile = 11, OnePartScale = 12,
    ThreePartHTile = 20, ThreePartHScale = 21, ThreePartHUniform = 22,
    ThreePartVTile = 23, ThreePartVScale = 24, ThreePartVUniform = 25,
    NinePartTile = 30, NinePartScale = 31, NinePartHT_VT = 32,
    NinePartHT_VS = 33, NinePartHS_VT = 34,
    Data = 1000, ExternalLink = 1001, LayerStack = 1002,
    InternalReference = 1003,
    PackedImage = 1004, NamedContent = 1005, ThinningPlaceholder = 1006,
    Texture = 1007, TextureImage = 1008, Color = 1009,
    MultisizeImageSet = 1010, LayerReference = 1011,
    ContentRendition = 1012, RecognitionObject = 1013,
};

static std::string layoutName(uint16_t v) {
    switch ((RenditionLayoutType)v) {
        case RenditionLayoutType::OnePartFixedSize:   return "OnePartFixedSize";
        case RenditionLayoutType::OnePartTile:        return "OnePartTile";
        case RenditionLayoutType::OnePartScale:       return "OnePartScale";
        case RenditionLayoutType::ThreePartHTile:     return "ThreePartHTile";
        case RenditionLayoutType::ThreePartHScale:    return "ThreePartHScale";
        case RenditionLayoutType::ThreePartHUniform:  return "ThreePartHUniform";
        case RenditionLayoutType::ThreePartVTile:     return "ThreePartVTile";
        case RenditionLayoutType::ThreePartVScale:    return "ThreePartVScale";
        case RenditionLayoutType::ThreePartVUniform:  return "ThreePartVUniform";
        case RenditionLayoutType::NinePartTile:       return "NinePartTile";
        case RenditionLayoutType::NinePartScale:      return "NinePartScale";
        case RenditionLayoutType::NinePartHT_VT:      return "NinePartHT_VT";
        case RenditionLayoutType::NinePartHT_VS:      return "NinePartHT_VS";
        case RenditionLayoutType::NinePartHS_VT:      return "NinePartHS_VT";
        case RenditionLayoutType::Data:               return "Data";
        case RenditionLayoutType::ExternalLink:       return "ExternalLink";
        case RenditionLayoutType::LayerStack:         return "LayerStack";
        case RenditionLayoutType::InternalReference:  return "InternalReference";
        case RenditionLayoutType::PackedImage:        return "PackedImage";
        case RenditionLayoutType::NamedContent:       return "NamedContent";
        case RenditionLayoutType::ThinningPlaceholder:return "ThinningPlaceholder";
        case RenditionLayoutType::Texture:            return "Texture";
        case RenditionLayoutType::TextureImage:       return "TextureImage";
        case RenditionLayoutType::Color:              return "Color";
        case RenditionLayoutType::MultisizeImageSet:  return "MultisizeImageSet";
        case RenditionLayoutType::LayerReference:     return "LayerReference";
        case RenditionLayoutType::ContentRendition:   return "ContentRendition";
        case RenditionLayoutType::RecognitionObject:  return "RecognitionObject";
        default: { char buf[32]; snprintf(buf, sizeof(buf), "Unknown(0x%x)", v); return buf; }
    }
}

// Compression type values verified against real CoreUI disassembly
// (dbg.re's "A Deep Dive into Apple's .car File Format", Jan 2026).
enum class RenditionCompressionType : uint32_t {
    Uncompressed = 0, RLE = 1, Zip = 2, LZVN = 3, LZFSE = 4,
    JPEGLZFSE = 5, Blurred = 6, ASTC = 7, PaletteImg = 8,
    HEVC = 9, DeepMapLZFSE = 10, DeepMap2 = 11, DXTC = 12,
};

static std::string compressionName(uint32_t v) {
    switch ((RenditionCompressionType)v) {
        case RenditionCompressionType::Uncompressed:  return "uncompressed";
        case RenditionCompressionType::RLE:           return "rle";
        case RenditionCompressionType::Zip:           return "zip";
        case RenditionCompressionType::LZVN:          return "lzvn";
        case RenditionCompressionType::LZFSE:         return "lzfse";
        case RenditionCompressionType::JPEGLZFSE:     return "jpeg_lzfse";
        case RenditionCompressionType::Blurred:       return "blurred";
        case RenditionCompressionType::ASTC:          return "astc";
        case RenditionCompressionType::PaletteImg:    return "palette_img";
        case RenditionCompressionType::HEVC:          return "hevc";
        case RenditionCompressionType::DeepMapLZFSE:  return "deepmap-lzfse";
        case RenditionCompressionType::DeepMap2:      return "deepmap2";
        case RenditionCompressionType::DXTC:          return "dxtc";
        default: { char buf[32]; snprintf(buf, sizeof(buf), "unrecognized(%u)", v); return buf; }
    }
}

#pragma pack(push, 1)
struct BOMHeader {
    char     magic[8];
    uint32_t version;
    uint32_t numberOfBlocks;
    uint32_t indexOffset;
    uint32_t indexLength;
    uint32_t varsOffset;
    uint32_t varsLength;
};
struct BOMPointer { uint32_t address; uint32_t length; };
struct BOMTreeHdr {
    char     tag[4];
    uint32_t version;
    uint32_t child;
    uint32_t blockSize;
    uint32_t pathCount;
    uint8_t  unknown3;
};
struct BOMPathsHdr {
    uint16_t isLeaf;
    uint16_t count;
    uint32_t forward;
    uint32_t backward;
};
struct BOMPathIndicesRaw { uint32_t index0; uint32_t index1; };
#pragma pack(pop)

static uint32_t be32(uint32_t v) {
    return ((v & 0x000000FFu) << 24) | ((v & 0x0000FF00u) << 8) |
           ((v & 0x00FF0000u) >> 8)  | ((v & 0xFF000000u) >> 24);
}
static uint16_t be16(uint16_t v) { return (uint16_t)((v << 8) | (v >> 8)); }

static std::vector<uint8_t> g_data;
static std::vector<BOMPointer> g_blocks;

static uint32_t rd32(size_t off) {
    if (off + 4 > g_data.size()) {
        std::cerr << "\nFATAL: read past end of file at offset " << off
                   << " (file size: " << g_data.size() << ")\n";
        exit(1);
    }
    uint32_t v;
    memcpy(&v, g_data.data() + off, 4);
    return be32(v);
}
static uint16_t rd16(size_t off) {
    uint16_t v;
    memcpy(&v, g_data.data() + off, 2);
    return be16(v);
}

// Container-level fields (above) are big-endian. CAR-specific content
// fields (KEYFORMAT, FACETKEYS, csiheader, rendition keys) are a separate,
// little-endian layer -- use these for content fields only.
static uint32_t le32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint16_t le16(const uint8_t* p) {
    return (uint16_t)(p[0] | (p[1] << 8));
}

struct KV { std::vector<uint8_t> key, value; };

static BOMPathsHdr readPathsHdr(uint32_t blockIndex) {
    BOMPathsHdr h;
    size_t addr = g_blocks[blockIndex].address;
    memcpy(&h, g_data.data() + addr, sizeof(h));
    h.isLeaf  = be16(h.isLeaf);
    h.count   = be16(h.count);
    h.forward = be32(h.forward);
    h.backward= be32(h.backward);
    return h;
}

static std::vector<KV> walkTree(uint32_t treeBlockIndex) {
    std::vector<KV> result;
    BOMTreeHdr th;
    memcpy(&th, g_data.data() + g_blocks[treeBlockIndex].address, sizeof(th));
    if (memcmp(th.tag, "tree", 4) != 0) {
        std::cerr << "  WARNING: block " << treeBlockIndex << " is not a tree block\n";
        return result;
    }
    uint32_t node = be32(th.child);

    // descend to leftmost leaf via the first child pointer each time
    while (true) {
        BOMPathsHdr h = readPathsHdr(node);
        if (h.isLeaf) break;
        size_t addr = g_blocks[node].address + sizeof(BOMPathsHdr);
        BOMPathIndicesRaw first;
        memcpy(&first, g_data.data() + addr, sizeof(first));
        node = be32(first.index0);
    }

    // walk the leaf chain to the end
    while (node != 0) {
        BOMPathsHdr h = readPathsHdr(node);
        size_t addr = g_blocks[node].address + sizeof(BOMPathsHdr);
        for (uint16_t i = 0; i < h.count; i++) {
            BOMPathIndicesRaw e;
            memcpy(&e, g_data.data() + addr + i * sizeof(BOMPathIndicesRaw), sizeof(e));
            uint32_t idxA = be32(e.index0);
            uint32_t idxB = be32(e.index1);

            std::vector<uint8_t> dataA, dataB;
            if (idxA < g_blocks.size() && g_blocks[idxA].length > 0) {
                auto& p = g_blocks[idxA];
                dataA.assign(g_data.begin() + p.address, g_data.begin() + p.address + p.length);
            }
            if (idxB < g_blocks.size() && g_blocks[idxB].length > 0) {
                auto& p = g_blocks[idxB];
                dataB.assign(g_data.begin() + p.address, g_data.begin() + p.address + p.length);
            }

            // A key is always small (fixed-size token array or a short
            // name string); a value is always at least a 184-byte
            // csiheader plus data. The smaller block is the key.
            KV kv;
            if (dataA.size() <= dataB.size()) { kv.key = std::move(dataA); kv.value = std::move(dataB); }
            else                               { kv.key = std::move(dataB); kv.value = std::move(dataA); }

            result.push_back(std::move(kv));
        }
        node = h.forward;
    }
    return result;
}

// colorType 6 = RGBA (channels=4), colorType 4 = Gray+Alpha (channels=2)
// -- kept as stb_image_write only knows "N channels", not PNG color types,
// so channels alone is enough to pick RGBA vs gray+alpha.
static bool writePNG(const std::string& path, uint32_t w, uint32_t h,
                      uint8_t /*colorType*/, uint8_t channels, const std::vector<uint8_t>& pixels) {
    if (w == 0 || h == 0) return false;
    return stbi_write_png(path.c_str(), (int)w, (int)h, (int)channels,
                           pixels.data(), (int)(w * channels)) != 0;
}

static std::string sanitize(std::string s) {
    for (auto& c : s) if (strchr("\\/:*?\"<>|", c)) c = '_';
    if (s.empty()) s = "unnamed";
    return s;
}

// Dispatches to the right decoder based on compressionType. Only
// Dispatches to the right decoder based on compressionType. Only
// uncompressed (handled by the caller directly) plus LZFSE, LZVN, and zip
// are implemented -- callers should already have rejected anything else.
static size_t decodeCompressed(uint32_t compressionType, uint8_t* dst, size_t dstSize,
                                const uint8_t* src, size_t srcSize) {
    if (compressionType == (uint32_t)RenditionCompressionType::LZFSE)
        return lzfse_decode_buffer(dst, dstSize, src, srcSize, nullptr);
    if (compressionType == (uint32_t)RenditionCompressionType::LZVN)
        return car_lzvn_decode_buffer(dst, dstSize, src, srcSize);
    if (compressionType == (uint32_t)RenditionCompressionType::Zip)
        return car_zip_decode_buffer(dst, dstSize, src, srcSize);
    return 0;
}

// ---------- palette-img decoding ----------------------------------------
// Ported from carutil's real, working Rust implementation
// (github.com/vaguilar/carutil, src/coreui/rendition.rs QuantizedImage +
// src/coreui/csi.rs's PaletteImg case) rather than derived from a format
// description. Two details that would have been easy to get wrong by
// guessing: the palette color byte order is [A,R,G,B] in the file (NOT
// [B,G,R,A] like the rest of this tool's pixel data), and each index pair
// is byte-swapped -- the second file byte is the FIRST pixel's palette
// index, not the first.
//
// Output is written in this tool's usual internal B,G,R,A-per-pixel
// convention (matching everything else that flows through the shared
// R/G/B swap at the final PNG-write call site), not carutil's literal
// R,G,B,A -- so this plugs into the existing pipeline without needing any
// special-casing downstream.
static uint32_t g_dumpW = 0, g_dumpH = 0; // optional palette-img raw-byte dump filter (by dimensions), set from CLI args in main()
static bool g_dumpNextPaletteDecode = false; // forces the dump below regardless of dimensions, for internal-link targets
static std::vector<uint8_t> g_lastPaletteIndices; // full atlas index grid, captured whenever the dump condition fires
static uint32_t g_lastPaletteW = 0, g_lastPaletteH = 0;
static std::vector<uint8_t> g_lastPaletteRawIndexBytes; // raw packed index bytes (pre-unpack), same trigger
static size_t g_lastPaletteBytesPerRow = 0;
static int g_lastPaletteBitsPerIndex = 0;
static bool decodePaletteImg(const uint8_t* src, size_t srcLen, uint32_t width, uint32_t height,
                              std::vector<uint8_t>& outBGRA, std::string& err,
                              std::vector<uint8_t>* outIndices = nullptr) {
    if (width == 0 || height == 0) { err = "bad dimensions"; return false; }

    // A single fixed headroom guess came in too close to the real
    // requirement for larger images (same class of bug as the CELM
    // pixel-decode truncation fixed earlier) -- lzfse_decode_buffer can
    // silently stop at "buffer full" rather than the true end of the
    // stream, which looks identical to a short/corrupt input unless you
    // know to suspect the buffer size itself. Grow and retry instead of
    // trusting one estimate.
    size_t minNeeded = (size_t)width * height + 65536ull * 4 + 4096; // data + max color table + header
    std::vector<uint8_t> decoded;
    size_t got = 0;
    size_t lastHeadroomTried = 0;
    for (size_t headroom = minNeeded; headroom <= minNeeded * 8 + (16ull << 20); headroom *= 2) {
        lastHeadroomTried = headroom;
        decoded.assign(headroom, 0);
        got = lzfse_decode_buffer(decoded.data(), headroom, src, srcLen, nullptr);
        if (got > 0 && got < headroom) break; // real end of stream reached, not just buffer-full
        if (got == 0) break; // genuine decode failure, more headroom won't help
    }
    if (got < 10) {
        char buf[160];
        snprintf(buf, sizeof(buf), "lzfse decode failed or too small (width=%u height=%u srcLen=%zu minNeeded=%zu lastHeadroomTried=%zu got=%zu)",
                 width, height, srcLen, minNeeded, lastHeadroomTried, got);
        err = buf;
        return false;
    }
    decoded.resize(got);

    if (!(decoded[0]==0x0D && decoded[1]==0xF0 && decoded[2]==0xFE && decoded[3]==0xCA)) {
        char buf[160];
        snprintf(buf, sizeof(buf), "bad QuantizedImage magic (got %02x %02x %02x %02x, decoded.size()=%zu, lastHeadroomTried=%zu)",
                 decoded[0], decoded[1], decoded[2], decoded[3], decoded.size(), lastHeadroomTried);
        err = buf;
        return false;
    }
    // decoded[4..7] = version, unused (matches carutil's `_version: u32`)
    uint16_t colorCount = (uint16_t)(decoded[8] | (decoded[9] << 8));
    size_t colorTableStart = 10;
    size_t colorTableBytes = (size_t)colorCount * 4;
    if (colorTableStart + colorTableBytes > decoded.size()) {
        char buf[160];
        snprintf(buf, sizeof(buf), "color table truncated (colorCount=%u need=%zu have=%zu lastHeadroomTried=%zu)",
                 colorCount, colorTableStart + colorTableBytes, decoded.size(), lastHeadroomTried);
        err = buf;
        return false;
    }
    size_t dataStart = colorTableStart + colorTableBytes;
    size_t totalPixels = (size_t)width * height;

    // carutil assumes a fixed 8 bits per index (2 pixels per u16), which
    // matched none of our real data: every failing entry's actual
    // decompressed size was almost exactly 1/4 (colorCount <= 4) or 1/2
    // (colorCount 5-16) of what an 8-bit encoding would need -- the
    // unmistakable signature of standard variable-bit-depth indexed
    // encoding (the same technique PNG's own indexed color type uses):
    // pack multiple low-bit-count indices per byte instead of wasting a
    // full byte for a palette that doesn't need one.
    //
    // Each ROW's packed bits are padded to a byte boundary rather than
    // treating the whole image as one continuous bitstream -- confirmed
    // necessary by real output: without this, images showed diagonal
    // shifting and ghosting/doubling, the signature of progressive
    // misalignment when a row's bit width doesn't divide evenly and the
    // next row's data starts mid-byte instead of at a fresh byte. Same
    // convention PNG's own indexed color type uses per scanline.
    //
    // NOTE ON CONFIDENCE: the bit-depth tiers and per-row byte padding are
    // both forced by real measured data (size ratios, then visual
    // artifacts). The bit ORDER within each byte (MSB-first, sequential
    // pixel order, no swap) is still the standard PNG/BMP/TIFF convention
    // and the best-supported default, but unlike the rest, isn't
    // independently confirmed against real bytes -- if colors still look
    // wrong (not just position), that's the next thing to revisit.
    int bitsPerIndex = colorCount <= 2 ? 1 : colorCount <= 4 ? 2 : colorCount <= 16 ? 4 : 8;
    size_t bytesPerRow = ((size_t)width * bitsPerIndex + 7) / 8;
    size_t dataBytes = bytesPerRow * height;
    if (dataStart + dataBytes > decoded.size()) {
        char buf[220];
        snprintf(buf, sizeof(buf), "index data truncated (width=%u height=%u colorCount=%u bitsPerIndex=%d need=%zu have=%zu lastHeadroomTried=%zu got=%zu)",
                 width, height, colorCount, bitsPerIndex, dataStart + dataBytes, decoded.size(), lastHeadroomTried, got);
        err = buf;
        return false;
    }

    bool doDump = (g_dumpW == width && g_dumpH == height) || g_dumpNextPaletteDecode;
    if (doDump) {
        g_dumpNextPaletteDecode = false;
        std::cout << "\n=== PALETTE DUMP width=" << width << " height=" << height
                   << " colorCount=" << colorCount << " bitsPerIndex=" << bitsPerIndex
                   << " bytesPerRow=" << bytesPerRow << " ===\n";
        std::cout << "Color table (as stored, [A,R,G,B] per entry):\n";
        for (uint16_t i = 0; i < colorCount; i++) {
            const uint8_t* c = &decoded[colorTableStart + (size_t)i * 4];
            char buf[64];
            snprintf(buf, sizeof(buf), "  [%2u] A=%02x R=%02x G=%02x B=%02x  raw: %02x %02x %02x %02x",
                     i, c[0], c[1], c[2], c[3], c[0], c[1], c[2], c[3]);
            std::cout << buf << "\n";
        }
        std::cout << "Raw index-data bytes (" << dataBytes << " total, " << bytesPerRow << "/row):\n";
        for (size_t i = 0; i < dataBytes; i++) {
            char buf[8];
            snprintf(buf, sizeof(buf), "%02x ", decoded[dataStart + i]);
            std::cout << buf;
            if ((i + 1) % bytesPerRow == 0) std::cout << "\n";
        }
        std::cout << "\n=== END PALETTE DUMP ===\n\n";
    }

    auto colorAt = [&](uint32_t idx, uint8_t& b, uint8_t& g, uint8_t& r, uint8_t& a) -> bool {
        if (idx >= colorCount) return false;
        const uint8_t* c = &decoded[colorTableStart + (size_t)idx * 4];
        a = c[0]; r = c[1]; g = c[2]; b = c[3]; // file byte order [A,R,G,B]
        return true;
    };

    outBGRA.assign(totalPixels * 4, 0);
    if (outIndices) outIndices->assign(totalPixels, 0);
    if (doDump) {
        g_lastPaletteIndices.assign(totalPixels, 0);
        g_lastPaletteW = width; g_lastPaletteH = height;
        g_lastPaletteRawIndexBytes.assign(decoded.begin() + dataStart, decoded.begin() + dataStart + dataBytes);
        g_lastPaletteBytesPerRow = bytesPerRow;
        g_lastPaletteBitsPerIndex = bitsPerIndex;
    }
    int pixelsPerByte = 8 / bitsPerIndex;
    uint32_t indexMask = (1u << bitsPerIndex) - 1;
    for (uint32_t y = 0; y < height; y++) {
        size_t rowStart = dataStart + (size_t)y * bytesPerRow;
        for (uint32_t x = 0; x < width; x++) {
            size_t byteIdx = rowStart + x / pixelsPerByte;
            int slot = (int)(x % pixelsPerByte); // 0 = MSB-most slot in the byte
            int shift = 8 - bitsPerIndex * (slot + 1);
            uint32_t idx = (decoded[byteIdx] >> shift) & indexMask;
            uint8_t b, g, r, a;
            if (!colorAt(idx, b, g, r, a)) { err = "palette index out of range"; return false; }
            size_t p = (size_t)y * width + x;
            outBGRA[p*4+0]=b; outBGRA[p*4+1]=g; outBGRA[p*4+2]=r; outBGRA[p*4+3]=a;
            if (outIndices) (*outIndices)[p] = (uint8_t)idx;
            if (doDump) g_lastPaletteIndices[p] = (uint8_t)idx;
        }
    }
    return true;
}

// ---------- Internal-link resolution (layout=InternalReference) ---------
// Support for entries whose own rendition data is empty but which carry a
// TLV type-1010 entry pointing at a shared "packed atlas" rendition to
// crop a sub-image out of. Structures and algorithm (including the
// lower-left-to-upper-left Y-axis flip, which is easy to get backwards)
// ported from carfile-go's car.go (parseTLVs/parseRenditionKeyTokens) and
// recover_export.go (decodeInternalReference/findLinkedRendition/
// keyMatchesTokens/cropPixelRect) -- not derived from prose description.

struct DecodedPixels {
    uint32_t width = 0, height = 0;
    int components = 0; // 4 = B,G,R,A per pixel; 2 = gray,alpha per pixel
    std::vector<uint8_t> pixels; // tightly packed, no row padding
};

// Decodes any rendition's raw value blob (csiheader+TLV+rendition data)
// into a flat pixel buffer. Self-contained (re-parses the csiheader itself)
// so it can be called for an arbitrary rendition looked up by index, not
// just whichever entry the main loop is currently on.
static bool decodeCELMPixels(const std::vector<uint8_t>& value, DecodedPixels& out, std::string& err) {
    if (value.size() < 184) { err = "short value"; return false; }
    const uint8_t* v = value.data();
    uint32_t width = le32(v + 12);
    uint32_t height = le32(v + 16);
    char pixFmt[5] = {0, 0, 0, 0, 0};
    pixFmt[0] = v[27]; pixFmt[1] = v[26]; pixFmt[2] = v[25]; pixFmt[3] = v[24];
    bool zeroFmt = (v[24]==0 && v[25]==0 && v[26]==0 && v[27]==0);
    uint32_t tvlLength = le32(v + 168);
    uint32_t renditionLen = le32(v + 180);
    size_t renditionStart = 184 + tvlLength;
    if (renditionStart + renditionLen > value.size()) { err = "truncated rendition data"; return false; }
    const uint8_t* rdata = v + renditionStart;

    if (strcmp(pixFmt, "DATA") == 0 || strcmp(pixFmt, "JPEG") == 0 || strcmp(pixFmt, "HEIF") == 0 || zeroFmt) {
        err = "not a pixel rendition"; return false;
    }
    if (renditionLen < 16) { err = "short CELM"; return false; }

    int bpp = 0;
    if (strcmp(pixFmt, "ARGB") == 0) bpp = 4;
    else if (strcmp(pixFmt, "GA8 ") == 0 || strcmp(pixFmt, "GA8") == 0) bpp = 2;

    uint32_t compressionType = le32(rdata + 8);
    uint32_t rawLenField = le32(rdata + 12);

    if (compressionType == (uint32_t)RenditionCompressionType::DeepMap2) {
        if (16 + (size_t)rawLenField > renditionLen) { err = "bad pixel data"; return false; }
        DeepMap2Bitmap dm2; std::string dm2Err;
        if (!deepmap2Decode(rdata + 16, rawLenField, dm2, dm2Err)) { err = "deepmap2: " + dm2Err; return false; }
        size_t need = (size_t)dm2.width * dm2.height * dm2.components;
        if (dm2.width == 0 || dm2.height == 0 || dm2.pixels.size() < need) { err = "deepmap2 size mismatch"; return false; }
        out.width = dm2.width; out.height = dm2.height; out.components = dm2.components;
        out.pixels.assign(dm2.pixels.begin(), dm2.pixels.begin() + need);
        return true;
    }

    if (compressionType == (uint32_t)RenditionCompressionType::PaletteImg) {
        if (16 + (size_t)rawLenField > renditionLen) { err = "bad pixel data"; return false; }
        if (width == 0 || height == 0) { err = "bad pixel data"; return false; }
        std::vector<uint8_t> palPixels;
        if (!decodePaletteImg(rdata + 16, rawLenField, width, height, palPixels, err)) return false;
        out.width = width; out.height = height; out.components = 4;
        out.pixels = std::move(palPixels);
        return true;
    }

    if (compressionType != (uint32_t)RenditionCompressionType::Uncompressed &&
        compressionType != (uint32_t)RenditionCompressionType::LZFSE &&
        compressionType != (uint32_t)RenditionCompressionType::LZVN &&
        compressionType != (uint32_t)RenditionCompressionType::Zip) {
        err = "compressed(" + compressionName(compressionType) + ") not implemented"; return false;
    }
    if (bpp == 0) { err = "unsupported pixelFormat"; return false; }
    if (16 + (size_t)rawLenField > renditionLen) { err = "bad pixel data"; return false; }

    std::vector<uint8_t> pixbuf;
    const uint8_t* px = nullptr;
    size_t pxLen = 0;

    if (compressionType == (uint32_t)RenditionCompressionType::LZFSE ||
        compressionType == (uint32_t)RenditionCompressionType::LZVN) {
        if (width == 0 || height == 0) { err = "bad pixel data"; return false; }
        size_t cursor = 16;
        for (uint32_t r = 0; r < rawLenField; r++) {
            if (cursor + 20 > renditionLen) { err = "bad KCBC chunk data"; return false; }
            uint32_t chunkHeight = (uint32_t)rdata[cursor+12] | ((uint32_t)rdata[cursor+13]<<8) | ((uint32_t)rdata[cursor+14]<<16) | ((uint32_t)rdata[cursor+15]<<24);
            uint32_t compressedSize = (uint32_t)rdata[cursor+16] | ((uint32_t)rdata[cursor+17]<<8) | ((uint32_t)rdata[cursor+18]<<16) | ((uint32_t)rdata[cursor+19]<<24);
            cursor += 20;
            if (cursor + compressedSize > renditionLen) { err = "bad KCBC chunk data"; return false; }
            size_t chunkTight = (size_t)width * chunkHeight * bpp;
            size_t chunkHeadroom = chunkTight + (size_t)chunkHeight * 64 + 4096;
            std::vector<uint8_t> chunkBuf(chunkHeadroom);
            size_t got = decodeCompressed(compressionType, chunkBuf.data(), chunkHeadroom, rdata + cursor, compressedSize);
            if (got == 0 || got < chunkTight) { err = "bad KCBC chunk data"; return false; }
            pixbuf.insert(pixbuf.end(), chunkBuf.begin(), chunkBuf.begin() + got);
            cursor += compressedSize;
        }
        px = pixbuf.data(); pxLen = pixbuf.size();
    } else if (compressionType == (uint32_t)RenditionCompressionType::Uncompressed) {
        px = rdata + 16; pxLen = rawLenField;
    } else { // Zip
        if (width == 0 || height == 0) { err = "bad pixel data"; return false; }
        size_t tight = (size_t)width * height * bpp;
        size_t headroom = tight + (size_t)height * 64 + 4096;
        pixbuf.resize(headroom);
        size_t got = decodeCompressed(compressionType, pixbuf.data(), headroom, rdata + 16, rawLenField);
        if (got == 0 || got < tight) { err = "decode failed or too small"; return false; }
        pixbuf.resize(got);
        px = pixbuf.data(); pxLen = pixbuf.size();
    }

    if (width == 0 || height == 0) { err = "bad pixel data"; return false; }
    size_t tight = (size_t)width * height * bpp;
    size_t stride;
    if (pxLen > tight) {
        size_t extra = pxLen - tight;
        stride = ((size_t)width + extra / ((size_t)height * bpp)) * bpp;
    } else if (pxLen == tight) {
        stride = (size_t)width * bpp;
    } else {
        err = "pixel size mismatch"; return false;
    }
    if ((size_t)(height - 1) * stride + (size_t)width * bpp > pxLen) { err = "pixel size mismatch"; return false; }

    out.pixels.assign((size_t)width * height * bpp, 0);
    for (uint32_t y = 0; y < height; y++) {
        memcpy(out.pixels.data() + (size_t)y * width * bpp, px + (size_t)y * stride, (size_t)width * bpp);
    }
    out.width = width; out.height = height; out.components = bpp;
    return true;
}

struct InternalLinkInfo {
    bool found = false;
    uint32_t x = 0, y = 0, w = 0, h = 0;
    std::vector<std::pair<uint16_t,uint16_t>> linkedKey;
};

// Walks the TLV section (immediately after the 184-byte csiheader,
// tvlLength bytes long) looking for a type-1010 (InternalLink) entry.
// TLVEntry = {type:u32, length:u32, data[length bytes]}, byte-indexed --
// confirmed against carfile-go's real, working parseTLVs, not assumed.
static InternalLinkInfo findInternalLinkTLV(const uint8_t* v, uint32_t tvlLength) {
    InternalLinkInfo info;
    const uint8_t* tlvBase = v + 184;
    size_t pos = 0;
    while (pos + 8 <= tvlLength) {
        uint32_t typ = le32(tlvBase + pos);
        uint32_t length = le32(tlvBase + pos + 4);
        size_t valueStart = pos + 8;
        if (valueStart + length > tvlLength) break;
        if (typ == 1010 && length >= 30) {
            const uint8_t* val = tlvBase + valueStart;
            info.found = true;
            info.x = le32(val + 8);
            info.y = le32(val + 12);
            info.w = le32(val + 16);
            info.h = le32(val + 20);
            uint32_t keyLength = le32(val + 26);
            if (keyLength <= length - 30) {
                for (size_t p = 0; p + 4 <= keyLength; p += 4) {
                    uint16_t at = le16(val + 30 + p);
                    uint16_t av = le16(val + 30 + p + 2);
                    if (at == 0 && av == 0) break; // null-terminated
                    info.linkedKey.push_back({at, av});
                }
            }
            return info;
        }
        pos = valueStart + length;
    }
    return info;
}

// Every attribute in a candidate's full key must match what the linked-key
// tokens want; an attribute the tokens don't mention is implicitly wanted
// as 0. Ported from carfile-go's keyMatchesTokens.
static bool keyMatchesTokens(const std::vector<std::pair<uint16_t,uint16_t>>& key,
                              const std::vector<std::pair<uint16_t,uint16_t>>& wantTokens) {
    std::map<uint16_t,uint16_t> want;
    for (auto& t : wantTokens) want[t.first] = t.second;
    for (auto& a : key) {
        uint16_t w = want.count(a.first) ? want[a.first] : 0;
        if (a.second != w) return false;
        want.erase(a.first);
    }
    return want.empty();
}

static int findLinkedRendition(const std::vector<std::vector<std::pair<uint16_t,uint16_t>>>& fullKeys,
                                const std::vector<std::pair<uint16_t,uint16_t>>& wantTokens) {
    int match = -1;
    for (size_t i = 0; i < fullKeys.size(); i++) {
        if (keyMatchesTokens(fullKeys[i], wantTokens)) {
            if (match >= 0) return -2; // ambiguous, matches more than one
            match = (int)i;
        }
    }
    return match;
}

// Internal-link coordinates use Core Graphics' lower-left origin; our
// pixel buffers use an upper-left origin, so the Y coordinate needs
// flipping -- easy to get backwards, so this is copied exactly from
// carfile-go's cropPixelRect rather than re-derived.
static bool cropPixelRect(const DecodedPixels& source, const InternalLinkInfo& rect, DecodedPixels& out, std::string& err) {
    if (rect.w == 0 || rect.h == 0) { err = "empty linked rectangle"; return false; }
    if (rect.x + rect.w > source.width) { err = "rectangle exceeds source width"; return false; }
    int64_t y0 = (int64_t)source.height - (int64_t)rect.y - (int64_t)rect.h;
    if (y0 < 0 || (uint64_t)y0 + rect.h > source.height) { err = "rectangle exceeds source height"; return false; }
    out.width = rect.w; out.height = rect.h; out.components = source.components;
    out.pixels.assign((size_t)rect.w * rect.h * source.components, 0);
    for (uint32_t row = 0; row < rect.h; row++) {
        const uint8_t* srcRow = source.pixels.data() + ((size_t)(y0 + row) * source.width + rect.x) * source.components;
        uint8_t* dstRow = out.pixels.data() + (size_t)row * rect.w * source.components;
        memcpy(dstRow, srcRow, (size_t)rect.w * source.components);
    }
    return true;
}

int main(int argc, char** argv) {
    std::cout << "BUILD MARKER: palette-img-raw-bytes-v7\n";
    if (argc < 3) {
        std::cerr << "usage: " << argv[0] << " <Assets.car> <output_dir> [dumpWidth dumpHeight]\n";
        return 1;
    }
    if (argc >= 5) {
        g_dumpW = (uint32_t)atoi(argv[3]);
        g_dumpH = (uint32_t)atoi(argv[4]);
        std::cout << "DEBUG: will dump raw palette-img bytes for any " << g_dumpW << "x" << g_dumpH << " entry\n";
    }

    std::string outDir = argv[2];

    try {
        fs::create_directories(outDir);
    } catch (const std::exception& e) {
        std::cerr << "Failed to create directory: " << e.what() << "\n";
        return 1;
    }

    std::ifstream f(argv[1], std::ios::binary);
    if (!f) { std::cerr << "cannot open " << argv[1] << "\n"; return 1; }
    f.seekg(0, std::ios::end);
    std::streamsize rawSize = f.tellg();
    if (rawSize < 0) { std::cerr << "error reading file\n"; return 1; }

    size_t fileSize = (size_t)rawSize;
    if (fileSize < sizeof(BOMHeader)) {
        std::cerr << "file is too small to be a BOMStore\n";
        return 1;
    }

    f.seekg(0);
    g_data.resize(fileSize);
    f.read((char*)g_data.data(), (std::streamsize)fileSize);

    BOMHeader hdr;
    memcpy(&hdr, g_data.data(), sizeof(hdr));
    if (memcmp(hdr.magic, "BOMStore", 8) != 0) { std::cerr << "not a BOM file\n"; return 1; }

    uint32_t indexOffset = be32(hdr.indexOffset);
    uint32_t varsOffset  = be32(hdr.varsOffset);
    uint32_t varsLength  = be32(hdr.varsLength);

    uint32_t numBlocks = rd32(indexOffset);
    std::cout << "DEBUG: numberOfBlockTablePointers=" << numBlocks << "\n";

    try {
        g_blocks.resize(numBlocks);
    } catch (...) {
        std::cerr << "\nFATAL: implausible block count (" << numBlocks
                   << "). File is likely malformed.\n";
        return 1;
    }

    size_t ptrOff = indexOffset + 4;
    for (uint32_t i = 0; i < numBlocks; i++) {
        if (ptrOff + i * sizeof(BOMPointer) + sizeof(BOMPointer) > g_data.size()) {
            std::cerr << "\nFATAL: block pointer table exceeds file size.\n";
            return 1;
        }
        BOMPointer p;
        memcpy(&p, g_data.data() + ptrOff + i * sizeof(BOMPointer), sizeof(p));
        p.address = be32(p.address); p.length = be32(p.length);
        g_blocks[i] = p;
    }

    std::map<std::string, uint32_t> named;
    uint32_t varsCount = rd32(varsOffset);
    std::cout << "DEBUG: varsCount=" << varsCount << "\n";

    size_t pos = varsOffset + 4;
    for (uint32_t i = 0; i < varsCount; i++) {
        if (pos >= (size_t)varsOffset + varsLength) break;
        if (pos + 5 > g_data.size()) { std::cerr << "WARNING: vars table truncated\n"; break; }
        uint32_t idx = rd32(pos);
        uint8_t len = g_data[pos + 4];
        if (pos + 5 + len > g_data.size()) { std::cerr << "WARNING: var name overruns file\n"; break; }
        std::string name((char*)&g_data[pos + 5], len);
        named[name] = idx;
        pos += 5 + len;
    }
    std::cout << "DEBUG: loaded " << named.size() << " named blocks: ";
    for (auto& kvp : named) std::cout << kvp.first << " ";
    std::cout << "\n";

    if (!named.count("KEYFORMAT") || !named.count("RENDITIONS")) {
        std::cerr << "missing KEYFORMAT or RENDITIONS block\n";
        return 1;
    }

    using RAT = RenditionAttributeType;

    // KEYFORMAT: tag(4) version(4) maxTokenCount(4) tokens[maxTokenCount](4 each)
    size_t kfAddr = g_blocks[named["KEYFORMAT"]].address;
    uint32_t maxTokens = le32(g_data.data() + kfAddr + 8);
    std::cout << "DEBUG: KEYFORMAT maxTokens=" << maxTokens
              << "  -> expected RENDITIONS key size = " << (maxTokens * 2) << " bytes\n";
    std::vector<uint32_t> tokens(maxTokens);
    for (uint32_t i = 0; i < maxTokens; i++) tokens[i] = le32(g_data.data() + kfAddr + 12 + i * 4);

    // FACETKEYS -> identifier -> asset name
    std::map<uint16_t, std::string> facetNames;
    if (named.count("FACETKEYS")) {
        auto kvs = walkTree(named["FACETKEYS"]);
        std::cout << "DEBUG: FACETKEYS tree returned " << kvs.size() << " entries\n";
        for (auto& kv : kvs) {
            if (kv.value.size() < 6) continue;
            std::string name((char*)kv.key.data(), kv.key.size());
            uint16_t numAttrs = le16(kv.value.data() + 4);
            size_t off = 6;
            uint16_t identifier = 0;
            for (uint16_t a = 0; a < numAttrs && off + 4 <= kv.value.size(); a++) {
                uint16_t aname = le16(kv.value.data() + off);
                uint16_t aval  = le16(kv.value.data() + off + 2);
                if (aname == (uint16_t)RAT::Identifier) identifier = aval;
                off += 4;
            }
            facetNames[identifier] = name;
        }
    }
    std::cout << "FACETKEYS: " << facetNames.size() << " names loaded\n";

    auto renditions = walkTree(named["RENDITIONS"]);
    std::cout << "RENDITIONS: " << renditions.size() << " entries\n";
    if (!renditions.empty()) {
        std::cout << "DEBUG: first entry key size=" << renditions[0].key.size()
                  << " value size=" << renditions[0].value.size() << "\n";
    }

    // Full per-attribute key for every rendition (not just the
    // identifier/scale/idiom we decode below) -- needed to resolve
    // internal-link TLV entries (type 1010), which specify their target by
    // a set of {attributeType, value} pairs that must match the target
    // rendition's own full key. Structure and matching logic (including
    // the "unmentioned attribute defaults to wanting 0" rule) ported from
    // carfile-go's keyMatchesTokens/findLinkedRendition.
    std::vector<std::vector<std::pair<uint16_t,uint16_t>>> fullKeys(renditions.size());
    for (size_t i = 0; i < renditions.size(); i++) {
        auto& kv = renditions[i];
        if (kv.key.size() < tokens.size() * 2) continue;
        for (size_t t = 0; t < tokens.size(); t++) {
            uint16_t val = le16(kv.key.data() + t * 2);
            fullKeys[i].push_back({(uint16_t)tokens[t], val});
        }
    }

    std::ofstream manifest(outDir + "/manifest.txt");
    manifest << "Index\tName\tOriginalFilename\tWidth\tHeight\tScale\tPixelFormat\tLayout\tCompression\tStatus\n";

    int extracted = 0, skipped = 0;
    std::map<std::string, int> skipReasons;
    std::map<std::string, int> nameCounts;
    int debugCount = 0;
    int entryIndex = 0;
    std::map<int, DecodedPixels> targetCache; // internal-link target atlases, decoded once each

    for (auto& kv : renditions) {
        entryIndex++;
        uint16_t identifier = 0, scale = 100, idiom = 0;
        uint32_t width = 0, height = 0, scaleFactor = 0;
        uint16_t layout = 0;
        char pixFmt[5] = {0, 0, 0, 0, 0};
        std::string csimetaName, compressionStr = "-";

        size_t need = tokens.size() * 2;
        if (kv.key.size() < need) {
            skipped++; skipReasons["short key"]++;
            manifest << entryIndex << "\t?\t?\t0\t0\t0\t?\t?\t-\tSKIPPED: short key\n";
            continue;
        }
        for (size_t i = 0; i < tokens.size(); i++) {
            uint16_t val = le16(kv.key.data() + i * 2);
            if (tokens[i] == (uint32_t)RAT::Identifier) identifier = val;
            else if (tokens[i] == (uint32_t)RAT::Scale) scale = val;
            else if (tokens[i] == (uint32_t)RAT::Idiom) idiom = val;
        }
        std::string baseName = facetNames.count(identifier) ? facetNames[identifier]
                                                              : ("asset_" + std::to_string(identifier));
        baseName = sanitize(baseName);

        // Logs one manifest.txt line per entry regardless of outcome, so
        // the full catalog contents are visible even for entries we can't
        // decode -- name, dimensions, format, and compression are all
        // known from the header alone, independent of whether the pixel
        // data itself is something we can unpack.
        auto skipEntry = [&](const std::string& reason) {
            skipped++; skipReasons[reason]++;
            manifest << entryIndex << "\t" << baseName << "\t" << csimetaName << "\t"
                      << width << "\t" << height << "\t" << scaleFactor << "\t"
                      << pixFmt << "\t" << layoutName(layout) << "\t" << compressionStr
                      << "\tSKIPPED: " << reason << "\n";
        };
        auto extractEntry = [&](const std::string& path) {
            extracted++;
            manifest << entryIndex << "\t" << baseName << "\t" << csimetaName << "\t"
                      << width << "\t" << height << "\t" << scaleFactor << "\t"
                      << pixFmt << "\t" << layoutName(layout) << "\t" << compressionStr
                      << "\tEXTRACTED: " << path << "\n";
        };

        if (kv.value.size() < 184) { skipEntry("short value"); continue; }
        const uint8_t* v = kv.value.data();

        width       = le32(v + 12);
        height      = le32(v + 16);
        scaleFactor = le32(v + 20);
        pixFmt[0] = v[27]; pixFmt[1] = v[26]; pixFmt[2] = v[25]; pixFmt[3] = v[24]; // stored byte-reversed
        bool zeroFmt = (v[24]==0 && v[25]==0 && v[26]==0 && v[27]==0);
        layout = le16(v + 36);
        uint32_t tvlLength    = le32(v + 168);
        // dbg.re names offset 172 "bitmapCount" and its Color-rendition
        // offset formula implies it can affect layout, but our
        // 184+tvlLength offset holds exactly (184+tvl+renditionLen ==
        // valueSize) for every entry examined -- kept for visibility only,
        // not used in the offset math below.
        uint32_t bitmapCount  = le32(v + 172);
        uint32_t renditionLen = le32(v + 180);

        // csimetadata.Name: 128 bytes at offset 40 (csiheader's 32-byte
        // fixed prefix + modtime[4] + layout[2] + zero[2]) -- the original
        // source filename, preserved regardless of how the pixel data
        // ends up compressed. Confirmed against a real hex dump: a
        // "label_args.png" entry decoded exactly at this offset.
        csimetaName = std::string((const char*)(v + 40), strnlen((const char*)(v + 40), 128));

        size_t renditionStart = 184 + tvlLength;

        if (debugCount < 5) {
            std::cout << "DEBUG entry " << debugCount
                      << ": valueSize=" << kv.value.size()
                      << " width=" << width << " height=" << height
                      << " scaleFactor=" << scaleFactor
                      << " pixFmt='" << pixFmt << "'"
                      << " layout=0x" << std::hex << layout << std::dec
                      << " (" << layoutName(layout) << ")"
                      << " name='" << csimetaName << "'"
                      << " tvlLength=" << tvlLength
                      << " renditionLen=" << renditionLen
                      << " renditionStart=" << renditionStart
                      << " (184+tvl+renditionLen=" << (184 + tvlLength + renditionLen) << ")\n";
            debugCount++;
        }

        if (renditionStart + renditionLen > kv.value.size()) {
            skipEntry("truncated rendition data"); continue;
        }
        const uint8_t* rdata = v + renditionStart;

        std::string suffix = "_" + std::to_string(scaleFactor / 100) + "x";
        if (idiom != 0) suffix += "_idiom" + std::to_string(idiom);

        // Prefer the real original filename (already includes things like
        // "@2x" baked in by Xcode/actool) over our own computed
        // baseName+suffix scheme, which is only a fallback for entries
        // that don't carry a usable original name.
        auto stripExt = [](const std::string& s) -> std::string {
            size_t dot = s.find_last_of('.');
            if (dot != std::string::npos && dot > 0 && s.size() - dot <= 5) return s.substr(0, dot);
            return s;
        };
        std::string niceBase = !csimetaName.empty() ? sanitize(stripExt(csimetaName)) : (baseName + suffix);

        auto uniqueName = [&](const std::string& ext){
            std::string n = niceBase;
            int& c = nameCounts[n];
            std::string full = c == 0 ? n : (n + "_" + std::to_string(c));
            c++;
            return outDir + "/" + full + "." + ext;
        };

        if (layout == (uint16_t)RenditionLayoutType::InternalReference) {
            InternalLinkInfo link = findInternalLinkTLV(v, tvlLength);
            if (link.found) {
                bool forceDump = (link.w == g_dumpW && link.h == g_dumpH);
                if (forceDump) {
                    std::cout << "\n=== INTERNAL LINK MATCH name='" << niceBase << "' ===\n"
                              << "crop rect: x=" << link.x << " y=" << link.y << " w=" << link.w << " h=" << link.h << "\n"
                              << "linkedKey tokens: ";
                    for (auto& t : link.linkedKey) std::cout << "(" << t.first << "=" << t.second << ") ";
                    std::cout << "\n";
                    g_dumpNextPaletteDecode = true; // force-dump the target atlas's raw palette data below
                }
                int targetIdx = findLinkedRendition(fullKeys, link.linkedKey);
                if (targetIdx == -1) {
                    skipEntry("internal link: no matching target rendition found");
                    continue;
                }
                if (targetIdx == -2) {
                    skipEntry("internal link: target key matched more than one rendition (ambiguous)");
                    continue;
                }
                if (!targetCache.count(targetIdx) || forceDump) {
                    DecodedPixels decoded;
                    std::string derr;
                    if (!decodeCELMPixels(renditions[targetIdx].value, decoded, derr)) {
                        skipEntry("internal link: target rendition #" + std::to_string(targetIdx) + " decode failed: " + derr);
                        continue;
                    }
                    targetCache[targetIdx] = std::move(decoded);
                    if (forceDump) {
                        std::cout << "target rendition #" << targetIdx << " decoded atlas size: "
                                  << targetCache[targetIdx].width << "x" << targetCache[targetIdx].height
                                  << " components=" << targetCache[targetIdx].components << "\n";
                    }
                }
                DecodedPixels cropped;
                std::string cerr;
                if (!cropPixelRect(targetCache[targetIdx], link, cropped, cerr)) {
                    skipEntry("internal link: crop failed: " + cerr);
                    continue;
                }
                if (forceDump && !g_lastPaletteIndices.empty() && g_lastPaletteW == targetCache[targetIdx].width && g_lastPaletteH == targetCache[targetIdx].height) {
                    std::cout << "\n=== CROPPED INDEX GRID (from atlas " << g_lastPaletteW << "x" << g_lastPaletteH
                              << ", crop x=" << link.x << " y=" << link.y << " w=" << link.w << " h=" << link.h
                              << ", Y-flip applied) ===\n";
                    for (uint32_t row = 0; row < link.h; row++) {
                        int64_t srcY = (int64_t)g_lastPaletteH - (int64_t)link.y - (int64_t)link.h + row;
                        for (uint32_t col = 0; col < link.w; col++) {
                            uint32_t srcX = link.x + col;
                            size_t idx = (size_t)srcY * g_lastPaletteW + srcX;
                            char buf[4];
                            snprintf(buf, sizeof(buf), "%x ", (unsigned)(idx < g_lastPaletteIndices.size() ? g_lastPaletteIndices[idx] : 0xFF));
                            std::cout << buf;
                        }
                        std::cout << "\n";
                    }
                    std::cout << "=== END CROPPED INDEX GRID ===\n\n";

                    // Raw bytes for exactly this region (small margin around
                    // the crop), so we can see precisely what's stored
                    // instead of inferring it through decoded colors.
                    if (!g_lastPaletteRawIndexBytes.empty() && g_lastPaletteBitsPerIndex > 0) {
                        int pixelsPerByte = 8 / g_lastPaletteBitsPerIndex;
                        int64_t xMin = (int64_t)link.x - 4; if (xMin < 0) xMin = 0;
                        int64_t xMax = (int64_t)link.x + (int64_t)link.w - 1 + 4; if (xMax >= (int64_t)g_lastPaletteW) xMax = g_lastPaletteW - 1;
                        size_t byteStart = (size_t)xMin / pixelsPerByte;
                        size_t byteEnd = (size_t)xMax / pixelsPerByte;
                        int64_t yTop = (int64_t)g_lastPaletteH - (int64_t)link.y - (int64_t)link.h - 1;
                        int64_t yBot = (int64_t)g_lastPaletteH - (int64_t)link.y;
                        if (yTop < 0) yTop = 0;
                        if (yBot >= (int64_t)g_lastPaletteH) yBot = g_lastPaletteH - 1;
                        std::cout << "=== RAW BYTES for atlas columns x=" << (xMin) << ".." << xMax
                                  << " (byte " << byteStart << ".." << byteEnd << "), rows y=" << yTop << ".." << yBot
                                  << " (crop rows are the middle " << link.h << ") ===\n";
                        for (int64_t row = yTop; row <= yBot; row++) {
                            std::cout << "y=" << row << ": ";
                            size_t rowBase = (size_t)row * g_lastPaletteBytesPerRow;
                            for (size_t b = byteStart; b <= byteEnd; b++) {
                                char buf[8];
                                size_t idx = rowBase + b;
                                snprintf(buf, sizeof(buf), "%02x ", idx < g_lastPaletteRawIndexBytes.size() ? g_lastPaletteRawIndexBytes[idx] : 0xFF);
                                std::cout << buf;
                            }
                            std::cout << "\n";
                        }
                        std::cout << "=== END RAW BYTES ===\n\n";
                    }
                }
                std::string outPath;
                bool wrote = false;
                if (cropped.components == 4) {
                    std::vector<uint8_t> rgba(cropped.pixels.size());
                    for (size_t i = 0; i < (size_t)cropped.width * cropped.height; i++) {
                        uint8_t b = cropped.pixels[i*4+0], g = cropped.pixels[i*4+1], r = cropped.pixels[i*4+2], a = cropped.pixels[i*4+3];
                        rgba[i*4+0] = r; rgba[i*4+1] = g; rgba[i*4+2] = b; rgba[i*4+3] = a;
                    }
                    outPath = uniqueName("png");
                    wrote = writePNG(outPath, cropped.width, cropped.height, 6, 4, rgba);
                } else if (cropped.components == 2) {
                    outPath = uniqueName("png");
                    wrote = writePNG(outPath, cropped.width, cropped.height, 4, 2, cropped.pixels);
                } else {
                    skipEntry("internal link: unsupported components(" + std::to_string(cropped.components) + ")");
                    continue;
                }
                if (wrote) extractEntry(outPath);
                else skipEntry("PNG write failed");
                continue;
            }
            // No TLV link found -- fall through to the normal dispatch,
            // which will report an honest "short CELM" as before.
        }

        if (strcmp(pixFmt, "DATA") == 0) {
            if (renditionLen < 12) { skipEntry("short RAWD"); continue; }
            uint32_t rawLen = le32(rdata + 8);
            if (12 + rawLen > renditionLen) { skipEntry("RAWD length mismatch"); continue; }
            // Prefer the real original extension (from csimetaName, e.g.
            // "text.txt") over a generic ".dat" -- niceBase already had its
            // extension stripped for the base filename, so pull it back
            // out here specifically for this branch.
            std::string dataExt = "dat";
            size_t dot = csimetaName.find_last_of('.');
            if (dot != std::string::npos && dot > 0 && csimetaName.size() - dot >= 2 && csimetaName.size() - dot <= 6) {
                dataExt = csimetaName.substr(dot + 1);
            }
            std::string outPath = uniqueName(dataExt);
            std::ofstream out(outPath, std::ios::binary);
            out.write((const char*)rdata + 12, rawLen);
            extractEntry(outPath);
        }
        else if (strcmp(pixFmt, "JPEG") == 0 || strcmp(pixFmt, "HEIF") == 0) {
            if (renditionLen < 12) { skipEntry("short RAWD"); continue; }
            uint32_t rawLen = le32(rdata + 8);
            if (12 + rawLen > renditionLen) { skipEntry("RAWD length mismatch"); continue; }
            std::string ext = (strcmp(pixFmt, "JPEG") == 0) ? "jpg" : "heic";
            std::string outPath = uniqueName(ext);
            std::ofstream out(outPath, std::ios::binary);
            out.write((const char*)rdata + 12, rawLen);
            extractEntry(outPath);
        }
        else if (zeroFmt && layout == (uint16_t)RenditionLayoutType::Color) {
            skipEntry("color rendition (not extracted as image)");
        }
        else if (zeroFmt) {
            // pixelFormat==0 but layout isn't Color -- this is a genuinely
            // different struct (e.g. MultisizeImage is just an
            // idiom/scale/index reference, not pixel data at all).
            // Reading it as if it were a CUIThemePixelRendition would
            // misinterpret unrelated bytes as a fake "compressionType" --
            // confirmed on a real catalog where this produced a bogus
            // "compressed(rle)" reading for MultisizeImage entries that
            // have nothing to do with rle at all. Label honestly instead.
            skipEntry("layout=" + layoutName(layout) + " (not a pixel rendition, not implemented)");
        }
        else {
            if (renditionLen < 16) { skipEntry("short CELM"); continue; }
            // CUIThemePixelRendition per dbg.re's CoreUI disassembly:
            //   tag(4) + flags(4) + compressionType(4) + rawDataLength(4) + rawData[]
            // "flags" (offset 4) is a bitfield (bit 1 = vector-sourced
            // asset), not a version number. Whether rawData is
            // KCBC-chunked depends on compressionType, not flags: only
            // LZVN(3) and LZFSE(4) are chunked; everything else
            // (uncompressed, zip, ...) is one contiguous blob of
            // rawDataLength bytes.
            uint32_t flags = le32(rdata + 4);
            uint32_t compressionType = le32(rdata + 8);
            uint32_t rawLenField = le32(rdata + 12);
            compressionStr = compressionName(compressionType);
            (void)flags;

            // Only uncompressed, lzfse, lzvn, zip, deepmap2, and
            // palette-img are implemented (see file header for why the
            // rest aren't).
            if (compressionType != (uint32_t)RenditionCompressionType::Uncompressed &&
                compressionType != (uint32_t)RenditionCompressionType::LZFSE &&
                compressionType != (uint32_t)RenditionCompressionType::LZVN &&
                compressionType != (uint32_t)RenditionCompressionType::Zip &&
                compressionType != (uint32_t)RenditionCompressionType::DeepMap2 &&
                compressionType != (uint32_t)RenditionCompressionType::PaletteImg) {
                skipEntry("compressed(" + compressionStr + ") - not implemented");
                continue;
            }

            if (compressionType == (uint32_t)RenditionCompressionType::PaletteImg) {
                // Ported from carutil's real QuantizedImage implementation
                // (see decodePaletteImg above) -- outputs the usual
                // internal B,G,R,A-per-pixel convention, so it plugs into
                // the same swap-at-write step as everything else.
                if (16 + (size_t)rawLenField > renditionLen) { skipEntry("bad pixel data"); continue; }
                if (width == 0 || height == 0) { skipEntry("bad pixel data"); continue; }
                std::vector<uint8_t> palPixels;
                std::string palErr;
                if (!decodePaletteImg(rdata + 16, rawLenField, width, height, palPixels, palErr)) {
                    skipEntry("palette_img decode failed: " + palErr);
                    continue;
                }
                std::vector<uint8_t> rgba(palPixels.size());
                for (size_t i = 0; i < (size_t)width * height; i++) {
                    uint8_t b = palPixels[i*4+0], g = palPixels[i*4+1], r = palPixels[i*4+2], a = palPixels[i*4+3];
                    rgba[i*4+0] = r; rgba[i*4+1] = g; rgba[i*4+2] = b; rgba[i*4+3] = a;
                }
                std::string outPath = uniqueName("png");
                if (writePNG(outPath, width, height, 6, 4, rgba)) extractEntry(outPath);
                else skipEntry("PNG write failed");
                continue;
            }

            if (compressionType == (uint32_t)RenditionCompressionType::DeepMap2) {
                // Deepmap2 produces its own tightly-packed bitmap directly
                // (ported from carfile-go's codec/deepmap2 -- see
                // deepmap2_decode.cpp/.h) -- it doesn't go through the
                // stride/padding reconstruction below at all, since there's
                // no padding to reconstruct: the decoder already emits
                // exact rows.
                if (16 + (size_t)rawLenField > renditionLen) { skipEntry("bad pixel data"); continue; }
                DeepMap2Bitmap dm2;
                std::string dm2Err;
                if (!deepmap2Decode(rdata + 16, rawLenField, dm2, dm2Err)) {
                    skipEntry("deepmap2 decode failed: " + dm2Err);
                    continue;
                }
                if (dm2.width == 0 || dm2.height == 0 || dm2.pixels.empty()) {
                    skipEntry("deepmap2 decode produced empty bitmap");
                    continue;
                }
                size_t dm2Expected = (size_t)dm2.width * dm2.height * dm2.components;
                if (dm2.pixels.size() < dm2Expected) {
                    skipEntry("deepmap2 pixel buffer too small: got " + std::to_string(dm2.pixels.size()) +
                              " need " + std::to_string(dm2Expected) + " (likely a translation bug, not real data)");
                    continue;
                }
                std::string outPath;
                bool wrote = false;
                if (dm2.components == 4) {
                    // Same B,G,R,A byte order per pixel as the "ARGB" tag
                    // convention already confirmed elsewhere in this file.
                    std::vector<uint8_t> rgba((size_t)dm2.width * dm2.height * 4);
                    for (size_t i = 0; i < (size_t)dm2.width * dm2.height; i++) {
                        uint8_t b = dm2.pixels[i*4+0], g = dm2.pixels[i*4+1], r = dm2.pixels[i*4+2], a = dm2.pixels[i*4+3];
                        rgba[i*4+0] = r; rgba[i*4+1] = g; rgba[i*4+2] = b; rgba[i*4+3] = a;
                    }
                    outPath = uniqueName("png");
                    wrote = writePNG(outPath, dm2.width, dm2.height, 6, 4, rgba);
                } else if (dm2.components == 2) {
                    outPath = uniqueName("png");
                    wrote = writePNG(outPath, dm2.width, dm2.height, 4, 2, dm2.pixels);
                } else {
                    skipEntry("deepmap2 unsupported components(" + std::to_string(dm2.components) + ")");
                    continue;
                }
                if (wrote) extractEntry(outPath);
                else skipEntry("PNG write failed");
                continue;
            }

            std::vector<uint8_t> pixbuf;
            const uint8_t* px = nullptr;
            size_t pxLen = 0;

            int bpp = 0; // bytes per pixel, needed to size decode output buffers
            if (strcmp(pixFmt, "ARGB") == 0) bpp = 4;
            else if (strcmp(pixFmt, "GA8 ") == 0 || strcmp(pixFmt, "GA8") == 0) bpp = 2;

            if (compressionType == (uint32_t)RenditionCompressionType::LZFSE ||
                compressionType == (uint32_t)RenditionCompressionType::LZVN) {
                // KCBC-chunked: rawDataLength is a CHUNK COUNT (confirmed
                // empirically -- dbg.re describes it as a total byte
                // length instead, which doesn't match real results). Each
                // chunk is a 20-byte KCBCChunkHeader (magic[4] +
                // reserved[8] + chunkHeight[4] + compressedSize[4], the
                // last field 32 bits per dbg.re -- confirmed independently,
                // a 16-bit field would truncate chunks over 64KB) followed
                // by compressedSize bytes of that chunk's own LZFSE/LZVN
                // stream.
                if (bpp == 0 || width == 0 || height == 0) {
                    skipEntry(std::string("compressed(") + compressionStr + ") unsupported pixelFormat(" + pixFmt + ")");
                    continue;
                }
                size_t cursor = 16;
                bool ok = true;
                for (uint32_t r = 0; r < rawLenField; r++) {
                    if (cursor + 20 > renditionLen) { ok = false; break; }
                    uint32_t chunkHeight = (uint32_t)rdata[cursor+12] | ((uint32_t)rdata[cursor+13]<<8) | ((uint32_t)rdata[cursor+14]<<16) | ((uint32_t)rdata[cursor+15]<<24);
                    uint32_t compressedSize = (uint32_t)rdata[cursor+16] | ((uint32_t)rdata[cursor+17]<<8) | ((uint32_t)rdata[cursor+18]<<16) | ((uint32_t)rdata[cursor+19]<<24);
                    cursor += 20;
                    if (cursor + compressedSize > renditionLen) { ok = false; break; }
                    size_t chunkTight = (size_t)width * chunkHeight * bpp;
                    size_t chunkHeadroom = chunkTight + (size_t)chunkHeight * 64 + 4096;
                    std::vector<uint8_t> chunkBuf(chunkHeadroom);
                    size_t got = decodeCompressed(compressionType, chunkBuf.data(), chunkHeadroom, rdata + cursor, compressedSize);
                    if (got == 0 || got < chunkTight) { ok = false; break; }
                    pixbuf.insert(pixbuf.end(), chunkBuf.begin(), chunkBuf.begin() + got);
                    cursor += compressedSize;
                }
                if (!ok) { skipEntry("bad KCBC chunk data"); continue; }
                px = pixbuf.data();
                pxLen = pixbuf.size();
            } else if (compressionType == (uint32_t)RenditionCompressionType::Uncompressed) {
                if (16 + (size_t)rawLenField > renditionLen) { skipEntry("bad pixel data"); continue; }
                px = rdata + 16;
                pxLen = rawLenField;
            } else { // Zip -- one contiguous deflate/zlib stream, no chunking
                if (16 + (size_t)rawLenField > renditionLen) { skipEntry("bad pixel data"); continue; }
                if (bpp == 0 || width == 0 || height == 0) {
                    skipEntry(std::string("compressed(") + compressionStr + ") unsupported pixelFormat(" + pixFmt + ")");
                    continue;
                }
                size_t tight = (size_t)width * height * bpp;
                size_t headroom = tight + (size_t)height * 64 + 4096;
                pixbuf.resize(headroom);
                int statusZlib = 0, statusRaw = 0;
                size_t got = car_zip_decode_buffer_diag(pixbuf.data(), headroom, rdata + 16, rawLenField, &statusZlib, &statusRaw);
                if (got == 0 || got < tight) {
                    std::cerr << "ZIP DIAG entry '" << baseName << "': rawLenField=" << rawLenField
                              << " tight=" << tight << " got=" << got
                              << " statusZlib=" << statusZlib << " statusRaw=" << statusRaw
                              << " bitmapCount=" << bitmapCount
                              << " first16bytes=";
                    for (int i = 0; i < 16 && i < (int)rawLenField; i++) {
                        char buf[4]; snprintf(buf, sizeof(buf), "%02x ", rdata[16 + i]);
                        std::cerr << buf;
                    }
                    std::cerr << "\n";
                    skipEntry("compressed(" + compressionStr + ") decode failed or too small");
                    continue;
                }
                pixbuf.resize(got);
                px = pixbuf.data();
                pxLen = pixbuf.size();
            }

            if (width == 0 || height == 0) { skipEntry("bad pixel data"); continue; }

            // Apple's raw pixel rows aren't always tightly packed -- there
            // can be a few bytes of padding at the end of every row.
            // Derive the real stride from how much bigger the actual
            // buffer is than a tightly-packed image would be, and spread
            // that difference evenly across all rows (confirmed necessary
            // by decode_rgb.go's identical "offset" calculation).
            auto unpackRows = [&](int bppLocal) -> std::pair<size_t,bool> {
                size_t tight = (size_t)width * height * bppLocal;
                size_t stride;
                if (pxLen > tight) {
                    size_t extra = pxLen - tight;
                    size_t offsetPixels = extra / ((size_t)height * bppLocal);
                    stride = ((size_t)width + offsetPixels) * bppLocal;
                } else if (pxLen == tight) {
                    stride = (size_t)width * bppLocal;
                } else {
                    return {0, false}; // not even enough data for a tight image
                }
                if ((size_t)(height - 1) * stride + (size_t)width * bppLocal > pxLen) return {0, false};
                return {stride, true};
            };

            if (strcmp(pixFmt, "ARGB") == 0) {
                auto [stride, ok2] = unpackRows(4);
                if (!ok2) { skipEntry("ARGB size mismatch"); continue; }
                std::vector<uint8_t> rgba((size_t)width * height * 4);
                for (uint32_t y = 0; y < height; y++) {
                    const uint8_t* row = px + (size_t)y * stride;
                    uint8_t* out = rgba.data() + (size_t)y * width * 4;
                    for (uint32_t x = 0; x < width; x++) {
                        // Confirmed via reference implementation's BGRA wrapper:
                        // raw byte order per pixel is B,G,R,A despite the "ARGB" tag name.
                        uint8_t b = row[x*4+0], g = row[x*4+1], r = row[x*4+2], a = row[x*4+3];
                        out[x*4+0] = r; out[x*4+1] = g; out[x*4+2] = b; out[x*4+3] = a;
                    }
                }
                std::string outPath = uniqueName("png");
                if (writePNG(outPath, width, height, 6, 4, rgba)) extractEntry(outPath);
                else skipEntry("PNG write failed");
            } else if (strcmp(pixFmt, "GA8 ") == 0 || strcmp(pixFmt, "GA8") == 0) {
                auto [stride, ok2] = unpackRows(2);
                if (!ok2) { skipEntry("GA8 size mismatch"); continue; }
                std::vector<uint8_t> ga((size_t)width * height * 2);
                for (uint32_t y = 0; y < height; y++) {
                    const uint8_t* row = px + (size_t)y * stride;
                    memcpy(ga.data() + (size_t)y * width * 2, row, (size_t)width * 2);
                }
                std::string outPath = uniqueName("png");
                if (writePNG(outPath, width, height, 4, 2, ga)) extractEntry(outPath);
                else skipEntry("PNG write failed");
            } else {
                skipEntry(std::string("unsupported pixelFormat(") + pixFmt + ")");
            }
        }
    }

    manifest.close();
    std::cout << "\nManifest written to " << outDir << "/manifest.txt (all " << renditions.size() << " entries)\n";
    std::cout << "Extracted: " << extracted << "   Skipped: " << skipped << "\n";
    if (!skipReasons.empty()) {
        std::cout << "Skip reasons:\n";
        for (auto& kvp : skipReasons) std::cout << "  " << kvp.first << ": " << kvp.second << "\n";
    }
    return 0;
}