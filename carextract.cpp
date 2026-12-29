// carextract.cpp
//
// Extracts images, raw data and records from an Apple compiled asset catalog
// (Assets.car): a big-endian BOM container holding little-endian CAR content.
//
// Behaviour is based on Apple's Bom, CoreUI and vImage libraries (x86_64).
// Comments name the function a part was checked against; "Unverified" marks
// what has not been checked against Apple's code.
//
// Not implemented: HEVC/ASTC decoding (saved as files), byte-swapped
// catalogs, BOM trees with inline keys, and layouts without a handler below.
//
// Third-party code: LZFSE/LZVN (github.com/lzfse/lzfse), miniz
// (github.com/richgel999/miniz), stb_image and stb_image_write
// (github.com/nothings/stb). See deepmap2_decode.cpp for its notice.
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
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#include "extra_src/stb_image.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <vector>
#include <cmath>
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

// Key attribute numbers. Names follow CoreUI's _CUIThemeAttributeNameToString
// table for 1-25; the enumerator spellings themselves are ours.

enum class RenditionAttributeType : uint32_t {
    ThemeLook = 0, Element = 1, Part = 2, Size = 3, Direction = 4,
    Placeholder = 5, Value = 6, ThemeAppearance = 7, Dimension1 = 8,
    Dimension2 = 9, State = 10, Layer = 11, Scale = 12, Unknown13 = 13,
    PresentationState = 14, Idiom = 15, Subtype = 16, Identifier = 17,
    PreviousValue = 18, PreviousState = 19, HorizontalSizeClass = 20,
    VerticalSizeClass = 21, MemoryLevelClass = 22, GraphicsFeatureSetClass = 23,
    DisplayGamut = 24, DeploymentTarget = 25,
};

// Layout values. 6, 7, 9 and 1000-1021 follow the classes picked by CoreUI's
// +[CUIThemeRendition renditionClassForRenditionType:andPixelFormat:].
// Unverified: the names of 10-34, and of 1004 (CoreUI uses its default pixel
// class for it). 1003 is followed through its TLV 1010 record.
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
    MultisizeImageSet = 1010, ModelAsset = 1011,
    ModelMesh = 1012, RecognitionObject = 1014, TextStyle = 1015,
    ModelSubmesh = 1016, SVG = 1017, LayerGroup = 1020,
    NamedGradient = 1021,
    Gradient = 6, Effect = 7, Vector = 9,
};

static std::string layoutName(uint16_t v) {
    // Names by the class CoreUI picks for each value.
    switch (v) {
        case 1002: case 1018: case 1019: return "LayerStack";
        case 1006: return "ThinningPlaceholder";
        default: break;
    }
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
        case RenditionLayoutType::ModelAsset: return "ModelAsset";
        case RenditionLayoutType::ModelMesh: return "ModelMesh";
        case RenditionLayoutType::RecognitionObject: return "RecognitionObject";
        case RenditionLayoutType::TextStyle: return "TextStyle";
        case RenditionLayoutType::ModelSubmesh: return "ModelSubmesh";
        case RenditionLayoutType::SVG: return "SVG";
        case RenditionLayoutType::LayerGroup: return "LayerGroup";
        case RenditionLayoutType::NamedGradient: return "NamedGradient";
        case RenditionLayoutType::Gradient: return "Gradient";
        case RenditionLayoutType::Effect: return "Effect";
        case RenditionLayoutType::Vector: return "Vector";
        default: { char buf[32]; snprintf(buf, sizeof(buf), "Unknown(0x%x)", v); return buf; }
    }
}

// Values and names from CoreUI's _CUIConvertCompressionTypeToString.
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
    if (w == 0 || h == 0 || pixels.size() < (size_t)w * h * channels) return false;
    // Stored pixels are premultiplied (alpha is the last channel); PNG
    // requires straight alpha.
    std::vector<uint8_t> straight(pixels.begin(), pixels.begin() + (size_t)w * h * channels);
    for (size_t i = 0; i < straight.size(); i += channels) {
        const uint32_t a = straight[i + channels - 1];
        if (a == 255) continue;
        for (int ch = 0; ch < channels - 1; ch++) {
            const uint32_t v = straight[i + ch];
            straight[i + ch] = (uint8_t)(a ? std::min<uint32_t>(255, (v * 255 + a / 2) / a) : 0);
        }
    }
    return stbi_write_png(path.c_str(), (int)w, (int)h, (int)channels,
                           straight.data(), (int)(w * channels)) != 0;
}

static void putBE32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back((uint8_t)(x >> 24)); v.push_back((uint8_t)(x >> 16));
    v.push_back((uint8_t)(x >> 8));  v.push_back((uint8_t)x);
}

static void putChunk(std::vector<uint8_t>& png, const char* type, const uint8_t* data, size_t len) {
    putBE32(png, (uint32_t)len);
    const size_t start = png.size();
    png.insert(png.end(), type, type + 4);
    if (len) png.insert(png.end(), data, data + len);
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = start; i < png.size(); i++) {
        crc ^= png[i];
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1)));
    }
    putBE32(png, ~crc);
}

// 16-bit PNG (stb_image_write only does 8-bit, but its zlib compressor is
// reused). Input is premultiplied; PNG requires straight alpha.
static bool writePNG16(const std::string& path, uint32_t w, uint32_t h, int bytesPerPixel,
                       const std::vector<uint8_t>& pixels) {
    const int channels = bytesPerPixel / 2; // 4 = RGBA, 2 = gray+alpha
    const size_t rowBytes = (size_t)w * bytesPerPixel;
    if (w == 0 || h == 0 || pixels.size() < rowBytes * h || (rowBytes + 1) * h > 0x7FFFFFFF) return false;

    std::vector<uint8_t> filtered, prev(rowBytes, 0), cur(rowBytes);
    filtered.reserve((rowBytes + 1) * h);
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t* in = pixels.data() + rowBytes * y;
        for (size_t x = 0; x < w; x++) {
            const uint8_t* p = in + x * bytesPerPixel;
            const uint32_t a = le16(p + bytesPerPixel - 2);
            for (int ch = 0; ch < channels; ch++) {
                uint32_t v = le16(p + ch * 2);
                if (ch != channels - 1) v = a ? (uint32_t)std::min<uint64_t>(65535, ((uint64_t)v * 65535 + a / 2) / a) : 0;
                cur[x * bytesPerPixel + ch * 2] = (uint8_t)(v >> 8);
                cur[x * bytesPerPixel + ch * 2 + 1] = (uint8_t)v;
            }
        }
        filtered.push_back(2); // "Up" filter
        for (size_t i = 0; i < rowBytes; i++) filtered.push_back((uint8_t)(cur[i] - prev[i]));
        prev = cur;
    }

    int zlen = 0;
    unsigned char* z = stbi_zlib_compress(filtered.data(), (int)filtered.size(), &zlen, 8);
    if (!z) return false;

    std::vector<uint8_t> png = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    std::vector<uint8_t> ihdr;
    putBE32(ihdr, w); putBE32(ihdr, h);
    ihdr.insert(ihdr.end(), {16, (uint8_t)(channels == 4 ? 6 : 4), 0, 0, 0});
    putChunk(png, "IHDR", ihdr.data(), ihdr.size());
    putChunk(png, "IDAT", z, (size_t)zlen);
    putChunk(png, "IEND", nullptr, 0);
    free(z);

    std::ofstream out(path, std::ios::binary);
    out.write((const char*)png.data(), (std::streamsize)png.size());
    return (bool)out;
}

// IEEE half float -> 0..65535, clamped to 0..1.
static uint16_t halfToU16(uint32_t h) {
    if (h & 0x8000) return 0;
    const int exp = (h >> 10) & 31;
    const int man = h & 1023;
    if (exp == 31) return man ? 0 : 65535;
    const float f = exp ? std::ldexp((float)(man + 1024), exp - 25) : std::ldexp((float)man, -24);
    return f >= 1.0f ? 65535 : (uint16_t)(f * 65535.0f + 0.5f);
}

// ---------- non-image records -> JSON -------------------------------------
// Colors, named gradients and multisize image sets carry no pixels. The
// layouts follow CoreUI's _initWithCSIHeader for each class.
static std::string jsonString(const std::string& in) {
    std::string o = "\"";
    for (unsigned char ch : in) {
        if (ch == '"' || ch == '\\') { o += '\\'; o += (char)ch; }
        else if (ch < 0x20) { char b[8]; snprintf(b, sizeof(b), "\\u%04x", ch); o += b; }
        else o += (char)ch;
    }
    return o + "\"";
}

static std::string jsonNumber(double v, int digits) {
    if (!std::isfinite(v)) return "null";
    char b[40];
    snprintf(b, sizeof(b), "%.*g", digits, v);
    return b;
}

static float leFloat(const uint8_t* p) { float f; memcpy(&f, p, 4); return f; }

// 'RLOC', u32 version, u32 flags (low byte: colour space), u32 count,
// f64 components[count], then optionally a system colour name.
static bool colorToJson(const uint8_t* d, size_t len, std::string& out) {
    if (len < 16 || memcmp(d, "RLOC", 4) != 0) return false;
    const uint32_t flags = le32(d + 8), count = le32(d + 12);
    if (count > 16 || (len - 16) / 8 < count) return false;
    const uint32_t id = flags & 0xFF;
    static const char* const spaces[] = {"sRGB", "sRGB", "GrayGamma2_2", "DisplayP3",
                                         "ExtendedRangeSRGB", "ExtendedLinearSRGB", "ExtendedGray"};
    // As in CoreUI, IDs outside the table fall back to sRGB.
    out = "\"colorSpace\": " + jsonString(spaces[id < 7 ? id : 0]) + ", \"colorSpaceID\": " + std::to_string(id) + ", \"components\": [";
    for (uint32_t i = 0; i < count; i++) {
        double v; memcpy(&v, d + 16 + i * 8, 8);
        out += (i ? ", " : "") + jsonNumber(v, 17);
    }
    out += "]";
    if ((flags & 0x700) == 0x100) { // 'RLOC', u32 1, u32 nameLen, name
        const size_t at = 16 + (size_t)count * 8;
        if (len >= at + 12 && memcmp(d + at, "RLOC", 4) == 0 && le32(d + at + 4) == 1) {
            const size_t n = std::min<size_t>(le32(d + at + 8), len - at - 12);
            out += ", \"systemColor\": " + jsonString(std::string((const char*)d + at + 12, strnlen((const char*)d + at + 12, n)));
        }
    }
    return true;
}

// magic ('ARGA', 'ARGG' or 'ARGN' as stored), u32 stopCount, u32 type, more
// header depending on the magic, then stops: f32 location, u32 len, name.
static bool gradientToJson(const uint8_t* d, size_t len, std::string& out) {
    if (len < 16) return false;
    size_t pos;
    std::string extra;
    if (memcmp(d, "ARGG", 4) == 0) {
        if (len < 32) return false;
        pos = 32;
        extra = ", \"start\": [" + jsonNumber(leFloat(d + 16), 9) + ", " + jsonNumber(leFloat(d + 20), 9) +
                "], \"end\": [" + jsonNumber(leFloat(d + 24), 9) + ", " + jsonNumber(leFloat(d + 28), 9) + "]";
    } else if (memcmp(d, "ARGA", 4) == 0) {
        if (len < 20) return false;
        pos = 20; // CoreUI's loader does not read this value
        extra = ", \"field0x10\": " + jsonNumber(leFloat(d + 16), 9);
    } else if (memcmp(d, "ARGN", 4) == 0) {
        pos = 16;
    } else {
        return false;
    }
    const uint32_t count = le32(d + 4);
    out = "\"format\": " + jsonString(std::string((const char*)d, 4)) + ", \"type\": " + std::to_string(le32(d + 8)) + extra + ", \"stops\": [";
    for (uint32_t i = 0; i < count; i++) {
        if (len - pos < 8) return false;
        const float location = leFloat(d + pos);
        const size_t n = le32(d + pos + 4);
        if (n > len - pos - 8) return false;
        out += std::string(i ? ", " : "") + "{\"location\": " + jsonNumber(location, 9) + ", \"color\": " +
               jsonString(std::string((const char*)d + pos + 8, strnlen((const char*)d + pos + 8, n))) + "}";
        pos += 8 + n;
    }
    out += "]";
    return true;
}

// 'SISM', u32 version, u32 count, then {u32 width, u32 height[, u32 index]}.
// Version 0 has no index field; the position is the index.
static bool multisizeToJson(const uint8_t* d, size_t len, std::string& out) {
    if (len < 12 || memcmp(d, "SISM", 4) != 0) return false;
    const bool hasIndex = le32(d + 4) != 0;
    const uint32_t count = le32(d + 8);
    const size_t stride = hasIndex ? 12 : 8;
    if ((len - 12) / stride < count) return false;
    out = "\"sizes\": [";
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t* e = d + 12 + i * stride;
        out += std::string(i ? ", " : "") + "{\"width\": " + std::to_string(le32(e)) + ", \"height\": " + std::to_string(le32(e + 4)) +
               ", \"index\": " + std::to_string(hasIndex ? le32(e + 8) : i) + "}";
    }
    out += "]";
    return true;
}

static uint32_t g_coreuiVersion = 0; // from CARHEADER

// Offset of the TLV list in a CSI value of at least 184 bytes.
static size_t csiTlvStart(const uint8_t* v) { return 180 + 4 * (size_t)le32(v + 172); }

// ---------- TLV-based records -> JSON ------------------------------------
using NameMap = std::map<uint16_t, std::string>; // identifier -> asset name

// Payload of the first TLV of a type, or nullptr. Same walk and type-1019
// quirk as findInternalLinkTLV. The caller has bounds-checked the TLV list.
static const uint8_t* findTlv(const uint8_t* v, uint32_t tvlLength, uint32_t type, size_t& length) {
    const uint8_t* base = v + csiTlvStart(v);
    for (size_t pos = 0; pos + 8 <= tvlLength; ) {
        const uint32_t typ = le32(base + pos);
        uint32_t len = le32(base + pos + 4);
        if (typ == 1019 && g_coreuiVersion <= 846) len = 12;
        if (len > tvlLength - pos - 8) break;
        if (typ == type) { length = len; return base + pos + 8; }
        pos += 8 + (size_t)len;
    }
    length = 0;
    return nullptr;
}

// Rendition key stored as u16 (attribute, value) pairs, ended by attribute 0.
static std::string keyToJson(const uint8_t* p, size_t len, const NameMap& names) {
    static const char* const attr[] = {nullptr, "element", "part", "size", "direction", nullptr, "value",
        "appearance", "dimension1", "dimension2", "state", "layer", "scale", "localization", "presentationState",
        "idiom", "subtype", "identifier", "previousValue", "previousState", "horizontalSizeClass",
        "verticalSizeClass", "memoryClass", "graphicsClass", "displayGamut", "deploymentTarget"};
    std::string out = "{";
    for (size_t i = 0; i + 4 <= len; i += 4) {
        const uint16_t a = le16(p + i), value = le16(p + i + 2);
        if (a == 0) break;
        if (out.size() > 1) out += ", ";
        out += jsonString(a < 26 && attr[a] ? std::string(attr[a]) : "attribute" + std::to_string(a)) + ": " + std::to_string(value);
        if (a == 17) {
            auto it = names.find(value);
            if (it != names.end()) out += ", \"asset\": " + jsonString(it->second);
        }
    }
    return out + "}";
}

static std::string boundedString(const uint8_t* p, size_t len) {
    return std::string((const char*)p, strnlen((const char*)p, len));
}

// LayerStack and LayerGroup, after -[_CUILayerStackRendition
// _initWithCSIHeader:version:]. Each TLV payload is u32 count, u32, records.
// Field names follow CUIRenditionLayerReference where the type leaves one
// choice; others are named by their offset.
static bool layerStackToJson(const uint8_t* v, uint32_t tvl, const NameMap& names, std::string& out) {
    size_t len = 0;
    const uint8_t* p = findTlv(v, tvl, 1012, len);
    const bool legacy = !p; // 1009 is used only when there is no 1012
    if (legacy) p = findTlv(v, tvl, 1009, len);
    out = "\"layers\": [";
    if (p) {
        if (len < 4) return false;
        const uint32_t count = le32(p);
        const size_t head = legacy ? 0x1c : 0x20;
        size_t pos = 8;
        for (uint32_t i = 0; i < count; i++) {
            if (pos > len || len - pos < head) return false;
            const uint8_t* r = p + pos;
            const uint32_t keyLen = le32(r + head - 4);
            if (keyLen > len - pos - head) return false;
            out += i ? ", {" : "{";
            if (legacy) {
                out += "\"frame\": [" + std::to_string(le32(r)) + ", " + std::to_string(le32(r + 4)) + ", " +
                       std::to_string(le32(r + 8)) + ", " + std::to_string(le32(r + 12)) + "], \"blendMode\": " +
                       std::to_string(le32(r + 0x10)) + ", \"opacity\": " + jsonNumber(leFloat(r + 0x14), 9);
            } else {
                out += "\"fixedFrame\": " + std::string((le32(r) & 1) ? "true" : "false") + ", \"frame\": [" +
                       std::to_string((int32_t)le32(r + 4)) + ", " + std::to_string((int32_t)le32(r + 8)) + ", " +
                       std::to_string(le32(r + 12)) + ", " + std::to_string(le32(r + 16)) + "], \"blendMode\": " +
                       std::to_string(le32(r + 0x14)) + ", \"opacity\": " + jsonNumber(leFloat(r + 0x18), 9);
            }
            out += ", \"reference\": " + keyToJson(r + head, keyLen, names) + "}";
            pos += head + keyLen;
        }
    }
    out += "]";

    if ((p = findTlv(v, tvl, 1020, len)) != nullptr) { // {u32 flags, f32, u32 nameLen, name}
        if (len < 4) return false;
        const uint32_t count = le32(p);
        size_t pos = 8;
        out += ", \"effects\": [";
        for (uint32_t i = 0; i < count; i++) {
            if (pos > len || len - pos < 12) return false;
            const size_t n = le32(p + pos + 8);
            if (n > len - pos - 12) return false;
            out += std::string(i ? ", " : "") + "{\"flags\": " + std::to_string(le32(p + pos)) + ", \"blurStrength\": " +
                   jsonNumber(leFloat(p + pos + 4), 9) + ", \"gradientOrColorName\": " + jsonString(boundedString(p + pos + 12, n)) + "}";
            pos += 12 + n;
        }
        out += "]";
    }
    if ((p = findTlv(v, tvl, 1021, len)) != nullptr) { // 20-byte records
        if (len < 4) return false;
        const uint32_t count = le32(p);
        if (len < 8 || (len - 8) / 20 < count) return false;
        out += ", \"lighting\": [";
        for (uint32_t i = 0; i < count; i++) {
            const uint8_t* r = p + 8 + (size_t)i * 20;
            out += std::string(i ? ", " : "") + "{\"flags\": " + std::to_string(le32(r)) + ", \"value0x04\": " +
                   jsonNumber(leFloat(r + 4), 9) + ", \"shadowStyle\": " + std::to_string(le32(r + 8)) +
                   ", \"value0x0C\": " + jsonNumber(leFloat(r + 12), 9) + "}";
        }
        out += "]";
    }
    return true;
}

// ExternalLink: 'EXLK' (stored "KLXE"), u32, u32 tagCount, then tagCount + 1
// entries {u32 type, u32 len, string}; the first is the asset pack.
static bool externalLinkToJson(const uint8_t* d, size_t len, std::string& out) {
    if (len < 12 || memcmp(d, "KLXE", 4) != 0) return false;
    const uint32_t tags = le32(d + 8);
    const uint64_t total = tags == 0xFFFFFFFFu ? 0 : (uint64_t)tags + 1;
    size_t pos = 12;
    std::string pack, list;
    for (uint64_t i = 0; i < total; i++) {
        if (len - pos < 8) return false;
        const size_t n = le32(d + pos + 4);
        if (n > len - pos - 8) return false;
        const std::string text = jsonString(boundedString(d + pos + 8, n));
        if (i == 0) pack = text;
        else list += (list.empty() ? "" : ", ") + text;
        pos += 8 + n;
    }
    out = "\"assetPackIdentifier\": " + (pack.empty() ? std::string("null") : pack) + ", \"tags\": [" + list + "]";
    return true;
}

// NameContent: TLV 1013 = u32 count, {u32 len, bytes}.
static bool nameContentToJson(const uint8_t* v, uint32_t tvl, std::string& out) {
    size_t len = 0;
    const uint8_t* p = findTlv(v, tvl, 1013, len);
    if (!p || len < 4) return false;
    const uint32_t count = le32(p);
    size_t pos = 4;
    out = "\"names\": [";
    for (uint32_t i = 0; i < count; i++) {
        if (len - pos < 4) return false;
        const size_t n = le32(p + pos);
        if (n > len - pos - 4) return false;
        out += std::string(i ? ", " : "") + jsonString(boundedString(p + pos + 4, n));
        pos += 4 + n;
    }
    out += "]";
    return true;
}

// Texture: 'TXTR', ..., u16 type at 0x14, u16 level count at 0x16, then per
// level {u32 keyLen, u32, key}.
static bool textureToJson(const uint8_t* d, size_t len, const NameMap& names, std::string& out) {
    if (len < 24 || memcmp(d, "RTXT", 4) != 0) return false;
    const uint16_t count = le16(d + 0x16);
    out = "\"value0x08\": " + std::to_string(le32(d + 8)) + ", \"value0x0C\": " + std::to_string(le32(d + 12)) +
          ", \"value0x10\": " + std::to_string(le32(d + 16)) + ", \"type\": " + std::to_string(le16(d + 0x14)) + ", \"levels\": [";
    size_t pos = 24;
    for (uint32_t i = 0; i < count; i++) {
        if (len - pos < 8) return false;
        const size_t n = le32(d + pos);
        if (n > len - pos - 8) return false;
        out += std::string(i ? ", " : "") + keyToJson(d + pos + 8, n, names);
        pos += 8 + n;
    }
    out += "]";
    return true;
}

// ModelAsset: 'MODA' (stored "ADOM"), u32, u64 count, {u32 keyLen, key}.
static bool modelAssetToJson(const uint8_t* d, size_t len, const NameMap& names, std::string& out) {
    if (len < 16 || memcmp(d, "ADOM", 4) != 0) return false;
    const uint32_t count = le32(d + 8);
    if (le32(d + 12) != 0) return false;
    size_t pos = 16;
    out = "\"meshes\": [";
    for (uint32_t i = 0; i < count; i++) {
        if (len - pos < 4) return false;
        const size_t n = le32(d + pos);
        if (n > len - pos - 4) return false;
        out += std::string(i ? ", " : "") + keyToJson(d + pos + 4, n, names);
        pos += 4 + n;
    }
    out += "]";
    return true;
}

// What CoreUI's -[CSIGenerator formatCSIHeader:] stores when it has no name.
static const char* const kNoName = "CoreStructuredImage";

// File extension for the type identifier in TLV 1005. This table is the
// tool's own: the identifier comes from the catalog, the mapping does not come
// from Bom or CoreUI. Unlisted types are saved as .dat.
static const char* extensionForUti(const std::string& uti) {
    static const char* const table[][2] = {
        {"public.json", "json"}, {"com.adobe.pdf", "pdf"}, {"org.webmproject.webp", "webp"},
        {"public.png", "png"}, {"public.jpeg", "jpg"}, {"public.heic", "heic"}, {"public.tiff", "tiff"},
        {"com.compuserve.gif", "gif"}, {"public.svg-image", "svg"}, {"public.xml", "xml"},
        {"public.html", "html"}, {"public.plain-text", "txt"}, {"public.utf8-plain-text", "txt"},
        {"public.comma-separated-values-text", "csv"}, {"com.apple.property-list", "plist"},
        {"com.apple.binary-property-list", "plist"}, {"public.zip-archive", "zip"},
        {"com.pkware.zip-archive", "zip"}, {"public.mp3", "mp3"}, {"com.microsoft.waveform-audio", "wav"},
        {"public.mpeg-4", "mp4"}, {"com.apple.quicktime-movie", "mov"},
        {"public.truetype-ttf-font", "ttf"}, {"public.opentype-font", "otf"},
    };
    for (auto& row : table)
        if (uti == row[0]) return row[1];
    return "dat";
}

static std::string sanitize(std::string s) {
    for (auto& c : s) if (strchr("\\/:*?\"<>|", c)) c = '_';
    if (s.empty()) s = "unnamed";
    return s;
}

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
// Follows CoreUI's CUIUncompressQuantizedImageData. The whole payload is one
// LZFSE stream:
//   u32 magic 0xCAFEF00D, u32 version (0 or 1), u16 colorCount (max 4096),
//   colorCount * 4-byte entries stored [A,R,G,B], then the index rows.
// Indices are 1/2/4/8/16 bits wide and fill each little-endian 16-bit word
// from its MSB down. Every row is padded to a whole number of those words.
// RGBW (wide) uses 8-byte entries and outputs 16-bit R,G,B,A instead.
// Otherwise output is this tool's internal B,G,R,A-per-pixel convention.
static bool decodePaletteImg(const uint8_t* src, size_t srcLen, uint32_t width, uint32_t height,
                             std::vector<uint8_t>& outBGRA, std::string& err, bool wide = false) {
    if (width == 0 || height == 0) { err = "bad dimensions"; return false; }

    // lzfse_decode_buffer returns the buffer size when the output does not
    // fit, so grow and retry until the real end of the stream is reached.
    size_t headroom = (size_t)width * height * 2 + 4096 * 8 + 4096;
    const size_t maxHeadroom = headroom * 8 + (16ull << 20);
    std::vector<uint8_t> decoded;
    size_t got = 0;
    for (; headroom <= maxHeadroom; headroom *= 2) {
        decoded.assign(headroom, 0);
        got = lzfse_decode_buffer(decoded.data(), headroom, src, srcLen, nullptr);
        if (got < headroom) break;
    }
    if (got < 10 || got >= decoded.size()) { err = "lzfse decode failed"; return false; }

    const uint8_t* d = decoded.data();
    if (le32(d) != 0xCAFEF00Du) { err = "bad QuantizedImage magic"; return false; }
    if (le32(d + 4) >= 2) { err = "unknown QuantizedImage version"; return false; }
    const uint32_t colorCount = le16(d + 8);
    if (colorCount == 0 || colorCount > 0x1000) { err = "bad color count"; return false; }

    uint32_t bits = 1;
    while ((1u << bits) < colorCount) bits *= 2;

    const size_t rowBytes = (((size_t)width * bits + 15) / 16) * 2;
    const size_t entryBytes = wide ? 8 : 4;
    const size_t dataStart = 10 + (size_t)colorCount * entryBytes;
    if (got < dataStart || (got - dataStart) / rowBytes < height) { err = "index data truncated"; return false; }

    const uint32_t mask = (1u << bits) - 1;
    outBGRA.resize((size_t)width * height * entryBytes);
    uint8_t* out = outBGRA.data();
    for (uint32_t y = 0; y < height; y++) {
        const uint8_t* row = d + dataStart + (size_t)y * rowBytes;
        for (uint32_t x = 0; x < width; x++, out += entryBytes) {
            const size_t bit = (size_t)x * bits;
            const uint32_t word = le16(row + (bit / 16) * 2);
            const uint32_t idx = (word >> (16 - bit % 16 - bits)) & mask;
            if (idx >= colorCount) { err = "palette index out of range"; return false; }
            const uint8_t* c = d + 10 + (size_t)idx * entryBytes;
            if (wide) { // four u16 B,G,R,A in 1/10000 -> R,G,B,A 0..65535
                const int order[4] = {2, 1, 0, 3};
                for (int i = 0; i < 4; i++) {
                    const uint32_t v = std::min<uint32_t>(10000, le16(c + order[i] * 2));
                    const uint32_t s16 = (v * 65535 + 5000) / 10000;
                    out[i * 2] = (uint8_t)s16; out[i * 2 + 1] = (uint8_t)(s16 >> 8);
                }
                continue;
            }
            // [A,R,G,B]
            out[0] = c[3]; out[1] = c[2]; out[2] = c[1]; out[3] = c[0];
        }
    }
    return true;
}

// ---------- RLE (compressionType 1) --------------------------------------
// Follows CoreUI's pk_decompressData / __decompressRLE8/16/32.
//   u32 type, u32 width, u32 height, u32 rowOffset[height] (from the start)
// Each row is a series of runs: u32 word, low 24 bits = count in units. Top
// byte 0x80 = one unit repeated, otherwise `count` literal units. The unit is
// 1, 2 or 4 bytes (type < 3, 3, > 3); types 5 and 6 use 2 and 4 units per pixel.
static bool decodeRLE(const uint8_t* src, size_t srcLen, uint32_t width, uint32_t height, size_t bytesPerPixel,
                      std::vector<uint8_t>& out, std::string& err) {
    if (srcLen < 12 || width == 0 || height == 0) { err = "RLE: bad header"; return false; }
    const uint32_t type = le32(src);
    const size_t unit = type < 3 ? 1 : type == 3 ? 2 : 4;
    const size_t unitsPerPixel = type == 5 ? 2 : type == 6 ? 4 : 1;
    if (unit * unitsPerPixel != bytesPerPixel) { err = "RLE: type " + std::to_string(type) + " does not match pixelFormat"; return false; }
    if ((srcLen - 12) / 4 < height) { err = "RLE: row table truncated"; return false; }

    const size_t rowUnits = (size_t)width * unitsPerPixel;
    out.assign(rowUnits * unit * height, 0);
    for (uint32_t y = 0; y < height; y++) {
        size_t pos = le32(src + 12 + (size_t)y * 4);
        uint8_t* dst = out.data() + (size_t)y * rowUnits * unit;
        for (size_t x = 0; x < rowUnits; ) {
            if (pos > srcLen || srcLen - pos < 4) { err = "RLE: row truncated"; return false; }
            const uint32_t word = le32(src + pos);
            pos += 4;
            const size_t count = word & 0xFFFFFF;
            const bool repeat = (word >> 24) == 0x80;
            const size_t bytes = repeat ? unit : count * unit;
            if (count == 0 || bytes > srcLen - pos) { err = "RLE: bad run"; return false; }
            const size_t n = std::min(count, rowUnits - x);
            for (size_t i = 0; i < n; i++) memcpy(dst + (x + i) * unit, src + pos + (repeat ? 0 : i * unit), unit);
            pos += bytes;
            x += count;
        }
    }
    return true;
}

// Entries with no data of their own carry a TLV 1010 record: a rectangle and
// the key of a shared atlas. Record layout from CoreUI's
// -[_CUIInternalLinkRendition _initWithCSIHeader:version:].

struct DecodedPixels {
    uint32_t width = 0, height = 0;
    int components = 0; // bytes per pixel: 4 = B,G,R,A; 2 = gray,alpha
    // 16-bit premultiplied little-endian samples: 8 = R,G,B,A; 4 = gray,alpha
    bool deep = false;
    std::vector<uint8_t> pixels; // tightly packed, no row padding
};

// Decodes any rendition's raw value blob (csiheader+TLV+rendition data)
// into a flat pixel buffer. Self-contained (re-parses the csiheader itself)
// so it can be called for an arbitrary rendition looked up by index, not
// just whichever entry the main loop is currently on.
// Deepmap (10) and Deepmap2 (11). As in CoreUI, when CELM flags bit 0 is set
// the length field is the number of KCBC chunks, not a byte count.
static bool decodeDeepmapCELM(const uint8_t* rdata, size_t renditionLen, uint32_t width, uint32_t height,
                              DeepMap2Bitmap& out, std::string& err) {
    if (renditionLen < 16) { err = "short CELM"; return false; }
    size_t len = (le32(rdata + 4) & 1) ? renditionLen - 16 : (size_t)le32(rdata + 12);
    if (len > renditionLen - 16) { err = "bad pixel data"; return false; }
    if (le32(rdata + 8) == (uint32_t)RenditionCompressionType::DeepMapLZFSE)
        return deepmapDecode(rdata + 16, len, width, height, out, err);
    return deepmap2Decode(rdata + 16, len, out, err);
}

// ---------- JPEG + LZFSE alpha (compressionType 5) -----------------------
// Follows CoreUI's CUIUncompressJPEGandLZFSEInfoData:
//   u32 ?, u32 flags (must be 0), u32 alphaLen, u32 alphaRowBytes, u32 jpegLen,
//   LZFSE alpha plane, JPEG. The JPEG colour is premultiplied.
struct JpegWithAlpha {
    const uint8_t* jpeg = nullptr;
    size_t jpegLen = 0, stride = 0;
    std::vector<uint8_t> alpha; // empty when the image is fully opaque
};

static bool parseJpegAlpha(const uint8_t* d, size_t len, uint32_t width, uint32_t height,
                           JpegWithAlpha& out, std::string& err) {
    if (len < 20 || le32(d + 4) != 0) { err = "JPEG: bad header"; return false; }
    const size_t alphaLen = le32(d + 8), jpegLen = le32(d + 16);
    out.stride = le32(d + 12);
    if (alphaLen > len - 20 || jpegLen > len - 20 - alphaLen || jpegLen == 0) { err = "JPEG: truncated"; return false; }
    out.jpeg = d + 20 + alphaLen;
    out.jpegLen = jpegLen;
    if (alphaLen == 0) return true;

    const size_t need = out.stride * (size_t)height;
    if (width == 0 || height == 0 || out.stride < width || need > (1u << 30)) { err = "JPEG: bad alpha geometry"; return false; }
    std::vector<uint8_t> plane(need + 1);
    if (lzfse_decode_buffer(plane.data(), plane.size(), d + 20, alphaLen, nullptr) != need) { err = "JPEG: alpha decode failed"; return false; }
    for (uint32_t y = 0; y < height; y++)
        for (uint32_t x = 0; x < width; x++)
            if (plane[(size_t)y * out.stride + x] != 255) { out.alpha = std::move(plane); return true; }
    return true;
}

// ---------- Blurred / radiosity (compressionType 6) ----------------------
// Follows CoreUI's decodeRadiosity:
//   u16 width, u16 height, u16 factor, u16 ?, f32 sharpness,
//   low-resolution grid of 4 x s16 (1/64 units) per cell.
// The grid is upscaled by `factor` with a 3-tap filter, rows then columns.
static bool decodeRadiosity(const uint8_t* d, size_t len, uint32_t width, uint32_t height,
                            std::vector<uint8_t>& out, std::string& err) {
    if (len < 12) { err = "blurred: short header"; return false; }
    const uint32_t w = le16(d), h = le16(d + 2), factor = le16(d + 4);
    if (w != width || h != height || w == 0 || h == 0) { err = "blurred: size mismatch"; return false; }
    if (factor == 0 || factor > 4096 || (factor & (factor - 1))) { err = "blurred: bad factor"; return false; }
    uint32_t shift = 0;
    while ((1u << shift) < factor) shift++;
    const size_t lw = (w + factor - 1) >> shift, lh = (h + factor - 1) >> shift;
    if ((len - 12) / 8 < lw * lh) { err = "blurred: grid truncated"; return false; }
    float sharp;
    memcpy(&sharp, d + 8, 4);

    std::vector<float> weight(factor * 3);
    const double half = factor * 0.5, s0 = sharp;
    for (uint32_t i = 0; i < factor; i++) {
        const double t = (i + 0.5 - half) / half, t2 = t * t, t3 = t2 * t;
        weight[i * 3 + 0] = (float)(s0 * ((t2 - t3 + t - 1.0) * 0.5) + (3 * t3 - 2 * t2 - 5 * t + 4.0) * 0.125);
        weight[i * 3 + 1] = (float)(s0 * (1.0 - t2) + t2 * 0.5);
        weight[i * 3 + 2] = (float)((t3 + t2 - t - 1.0) * 0.5 * s0 + (-3 * t3 - 2 * t2 + 5 * t + 4.0) * 0.125);
    }

    const size_t rowValues = (size_t)w * 4;
    std::vector<float> rows(rowValues * lh, 0.0f), acc(rowValues);
    for (size_t y = 0; y < lh; y++) {
        for (size_t x = 0; x < w; x++) {
            const size_t cell = x >> shift;
            const float* k = &weight[(x & (factor - 1)) * 3];
            float* dst = &rows[y * rowValues + x * 4];
            for (int tap = -1; tap <= 1; tap++) {
                if ((tap < 0 && cell == 0) || (tap > 0 && cell + 1 >= lw)) continue;
                const uint8_t* src = d + 12 + (y * lw + cell + tap) * 8;
                for (int ch = 0; ch < 4; ch++) dst[ch] += (int16_t)le16(src + ch * 2) * 0.015625f * k[tap + 1];
            }
        }
    }
    out.resize(rowValues * h);
    for (size_t y = 0; y < h; y++) {
        const size_t cell = y >> shift;
        const float* k = &weight[(y & (factor - 1)) * 3];
        std::fill(acc.begin(), acc.end(), 0.0f);
        for (int tap = -1; tap <= 1; tap++) {
            if ((tap < 0 && cell == 0) || (tap > 0 && cell + 1 >= lh)) continue;
            const float* src = &rows[(cell + tap) * rowValues];
            for (size_t i = 0; i < rowValues; i++) acc[i] += src[i] * k[tap + 1];
        }
        for (size_t i = 0; i < rowValues; i++) {
            const int v = (int)(acc[i] + 0.5f);
            out[y * rowValues + i] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
        }
    }
    return true;
}

// ---------- ATEC -> DDS --------------------------------------------------
// ATEC header (16 bytes): magic, block x/y/z, u24 width, u24 height,
// u24 format. Format 42 holds BC7 blocks; they are copied unchanged into a
// DX10-style DDS marked sRGB with premultiplied alpha. Returns false for
// anything else, which is then saved as .atec.
static bool atecToDds(const std::vector<uint8_t>& in, std::vector<uint8_t>& dds) {
    if (in.size() < 16 || memcmp(in.data(), "ATEC", 4) != 0) return false;
    auto u24 = [&](size_t at) { return (uint32_t)(in[at] | (in[at + 1] << 8) | (in[at + 2] << 16)); };
    const uint32_t width = u24(7), height = u24(10);
    if (in[4] != 4 || in[5] != 4 || u24(13) != 42 || width == 0 || height == 0) return false;
    const uint64_t size = (uint64_t)((width + 3) / 4) * ((height + 3) / 4) * 16;
    if (size != in.size() - 16) return false;

    uint32_t head[37] = {0}; // "DDS ", DDS_HEADER (31), DDS_HEADER_DXT10 (5)
    head[0] = 0x20534444;
    head[1] = 124;
    head[2] = 0x81007;          // caps, height, width, pixel format, linear size
    head[3] = height;
    head[4] = width;
    head[5] = (uint32_t)size;
    head[19] = 32;              // DDS_PIXELFORMAT size
    head[20] = 0x4;             // FourCC
    head[21] = 0x30315844;      // "DX10"
    head[27] = 0x1000;          // texture
    head[32] = 99;              // DXGI_FORMAT_BC7_UNORM_SRGB
    head[33] = 3;               // 2D texture
    head[35] = 1;               // array size
    head[36] = 2;               // premultiplied alpha
    dds.clear();
    for (uint32_t v : head)
        for (int i = 0; i < 4; i++) dds.push_back((uint8_t)(v >> (i * 8)));
    dds.insert(dds.end(), in.begin() + 16, in.end());
    return true;
}

// LZFSE, LZVN and zip payloads. As in CoreUI, they are split into KCBC chunks
// only when CELM flags bit 0 is set (the length field is then the chunk
// count); otherwise the payload is a single stream of that many bytes.
static bool readCelmStream(uint32_t type, const uint8_t* rdata, size_t renditionLen, uint32_t width,
                           uint32_t height, size_t bpp, std::vector<uint8_t>& out, std::string& err) {
    const bool chunked = (le32(rdata + 4) & 1) != 0;
    const uint32_t lengthField = le32(rdata + 12);
    const uint32_t chunks = chunked ? lengthField : 1;
    size_t cursor = 16;
    out.clear();
    for (uint32_t i = 0; i < chunks; i++) {
        uint32_t rows = height;
        size_t size = lengthField;
        if (chunked) { // "KCBC", 8 bytes, u32 rows, u32 compressed size
            if (renditionLen - cursor < 20) { err = "bad KCBC chunk data"; return false; }
            rows = le32(rdata + cursor + 12);
            size = le32(rdata + cursor + 16);
            cursor += 20;
        }
        if (size > renditionLen - cursor || rows > height) { err = "bad pixel data"; return false; }

        const size_t tight = (size_t)width * rows * bpp;
        size_t got = 0, cap = tight + (size_t)rows * 64 + 4096;
        std::vector<uint8_t> buf;
        for (int attempt = 0; attempt < 5; attempt++, cap *= 2) { // rows may be padded
            buf.resize(cap);
            got = decodeCompressed(type, buf.data(), cap, rdata + cursor, size);
            if (got != 0 && got < cap) break;
        }
        if (got == 0 || got >= cap || got < tight) { err = "decompression failed"; return false; }
        out.insert(out.end(), buf.begin(), buf.begin() + got);
        cursor += size;
    }
    return true;
}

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
    size_t renditionStart = csiTlvStart(v) + tvlLength;
    if (renditionStart + renditionLen > value.size()) { err = "truncated rendition data"; return false; }
    const uint8_t* rdata = v + renditionStart;

    if (strcmp(pixFmt, "DATA") == 0 || strcmp(pixFmt, "JPEG") == 0 || strcmp(pixFmt, "HEIF") == 0 || zeroFmt) {
        err = "not a pixel rendition"; return false;
    }
    if (renditionLen < 16) { err = "short CELM"; return false; }

    int bpp = 0;
    if (strcmp(pixFmt, "ARGB") == 0) bpp = 4;
    else if (strcmp(pixFmt, "GA8 ") == 0 || strcmp(pixFmt, "GA8") == 0) bpp = 2;
    else if (strcmp(pixFmt, "RGBW") == 0) bpp = 8;
    else if (strcmp(pixFmt, "GA16") == 0) bpp = 4;
    else if (strcmp(pixFmt, "RGB5") == 0) bpp = 2; // x1R5G5B5, expanded below
    const bool deep = strcmp(pixFmt, "RGBW") == 0 || strcmp(pixFmt, "GA16") == 0;
    // As in CoreUI, the csiheader colour space ID decides whether the
    // samples are half floats.
    const uint32_t colorSpace = le32(v + 28) & 0xF;

    uint32_t compressionType = le32(rdata + 8);
    uint32_t rawLenField = le32(rdata + 12);

    if (compressionType == (uint32_t)RenditionCompressionType::DeepMap2 ||
        compressionType == (uint32_t)RenditionCompressionType::DeepMapLZFSE) {
        DeepMap2Bitmap dm2; std::string dm2Err;
        if (!decodeDeepmapCELM(rdata, renditionLen, width, height, dm2, dm2Err)) { err = compressionName(compressionType) + ": " + dm2Err; return false; }
        const int wideChannels = strcmp(pixFmt, "RGBW") == 0 ? 4 : strcmp(pixFmt, "GA16") == 0 ? 2 : 0;
        if (dm2.wide != (wideChannels != 0) || (wideChannels != 0 && dm2.components != wideChannels)) { err = "deepmap: unsupported pixelFormat"; return false; }
        const int pixelBytes = dm2.components * (dm2.wide ? 2 : 1);
        size_t need = (size_t)dm2.width * dm2.height * pixelBytes;
        if (dm2.width == 0 || dm2.height == 0 || dm2.pixels.size() < need) { err = "deepmap2 size mismatch"; return false; }
        out.width = dm2.width; out.height = dm2.height; out.components = pixelBytes;
        out.deep = dm2.wide;
        out.pixels.assign(dm2.pixels.begin(), dm2.pixels.begin() + need);
        return true;
    }

    if (compressionType == (uint32_t)RenditionCompressionType::JPEGLZFSE) {
        JpegWithAlpha parts;
        if (bpp != 4) { err = std::string("JPEG: unsupported pixelFormat(") + pixFmt + ")"; return false; }
        if (!parseJpegAlpha(rdata + 16, renditionLen - 16, width, height, parts, err)) return false;
        int w = 0, h = 0, comp = 0;
        unsigned char* rgb = stbi_load_from_memory(parts.jpeg, (int)parts.jpegLen, &w, &h, &comp, 3);
        if (!rgb || (uint32_t)w != width || (uint32_t)h != height) { stbi_image_free(rgb); err = "JPEG: image decode failed or size mismatch"; return false; }
        out.width = width; out.height = height; out.components = 4;
        out.pixels.resize((size_t)width * height * 4);
        for (size_t y = 0; y < height; y++) {
            for (size_t x = 0; x < width; x++) {
                const unsigned char* in = rgb + (y * width + x) * 3;
                uint8_t* px = out.pixels.data() + (y * width + x) * 4;
                const uint8_t a = parts.alpha.empty() ? 255 : parts.alpha[y * parts.stride + x];
                // Colour is clipped to alpha, as vImageClipToAlpha does.
                px[0] = std::min<uint8_t>(in[2], a); px[1] = std::min<uint8_t>(in[1], a);
                px[2] = std::min<uint8_t>(in[0], a); px[3] = a;
            }
        }
        stbi_image_free(rgb);
        return true;
    }

    if (compressionType == (uint32_t)RenditionCompressionType::Blurred) {
        if (bpp != 4) { err = std::string("blurred: unsupported pixelFormat(") + pixFmt + ")"; return false; }
        if (!decodeRadiosity(rdata + 16, renditionLen - 16, width, height, out.pixels, err)) return false;
        out.width = width; out.height = height; out.components = 4;
        return true;
    }

    if (compressionType == (uint32_t)RenditionCompressionType::PaletteImg) {
        if (16 + (size_t)rawLenField > renditionLen) { err = "bad pixel data"; return false; }
        if (width == 0 || height == 0) { err = "bad pixel data"; return false; }
        const bool widePalette = strcmp(pixFmt, "RGBW") == 0;
        if (bpp != 4 && !widePalette) { err = std::string("palette_img: unsupported pixelFormat(") + pixFmt + ")"; return false; }
        std::vector<uint8_t> palPixels;
        if (!decodePaletteImg(rdata + 16, rawLenField, width, height, palPixels, err, widePalette)) return false;
        out.width = width; out.height = height; out.components = widePalette ? 8 : 4;
        out.deep = widePalette;
        out.pixels = std::move(palPixels);
        return true;
    }

    if (compressionType != (uint32_t)RenditionCompressionType::Uncompressed &&
        compressionType != (uint32_t)RenditionCompressionType::LZFSE &&
        compressionType != (uint32_t)RenditionCompressionType::LZVN &&
        compressionType != (uint32_t)RenditionCompressionType::Zip &&
        compressionType != (uint32_t)RenditionCompressionType::RLE) {
        err = "compressed(" + compressionName(compressionType) + ") not implemented"; return false;
    }
    if (bpp == 0) { err = "unsupported pixelFormat"; return false; }
    if (16 + (size_t)rawLenField > renditionLen) { err = "bad pixel data"; return false; }

    std::vector<uint8_t> pixbuf;
    const uint8_t* px = nullptr;
    size_t pxLen = 0;

    if (compressionType == (uint32_t)RenditionCompressionType::LZFSE ||
        compressionType == (uint32_t)RenditionCompressionType::LZVN ||
        compressionType == (uint32_t)RenditionCompressionType::Zip) {
        if (width == 0 || height == 0) { err = "bad pixel data"; return false; }
        if (!readCelmStream(compressionType, rdata, renditionLen, width, height, (size_t)bpp, pixbuf, err)) return false;
        px = pixbuf.data(); pxLen = pixbuf.size();
    } else if (compressionType == (uint32_t)RenditionCompressionType::Uncompressed) {
        px = rdata + 16; pxLen = rawLenField;
    } else if (compressionType == (uint32_t)RenditionCompressionType::RLE) {
        if (!decodeRLE(rdata + 16, renditionLen - 16, width, height, (size_t)bpp, pixbuf, err)) return false;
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
    if (strcmp(pixFmt, "RGB5") == 0) {
        std::vector<uint8_t> bgra((size_t)width * height * 4);
        for (size_t i = 0; i < (size_t)width * height; i++) {
            const uint32_t v16 = le16(out.pixels.data() + i * 2);
            for (int ch = 0; ch < 3; ch++) bgra[i * 4 + ch] = (uint8_t)((((v16 >> (ch * 5)) & 31) * 255 + 15) / 31);
            bgra[i * 4 + 3] = 255;
        }
        out.pixels.swap(bgra);
        out.components = 4;
    }
    if (deep) {
        bool isFloat = false;
        if (bpp == 8) {
            if (colorSpace != 4) { err = "RGBW: unsupported colour space " + std::to_string(colorSpace); return false; }
            isFloat = true;
        } else {
            isFloat = colorSpace == 6;
        }
        if (isFloat) {
            for (size_t i = 0; i + 1 < out.pixels.size(); i += 2) {
                const uint16_t s = halfToU16(le16(out.pixels.data() + i));
                out.pixels[i] = (uint8_t)s; out.pixels[i + 1] = (uint8_t)(s >> 8);
            }
        }
        out.deep = true;
    }
    out.width = width; out.height = height; out.components = strcmp(pixFmt, "RGB5") == 0 ? 4 : bpp;
    return true;
}

struct InternalLinkInfo {
    bool found = false;
    uint32_t x = 0, y = 0, w = 0, h = 0;
    std::vector<std::pair<uint16_t,uint16_t>> linkedKey;
};

// Walks the TLV list as CoreUI's -[CUIThemeRendition
// _initalizeMetadataFromCSIData:version:] does: entries are u32 type,
// u32 length, data. In catalogs from CoreUI 846 and earlier, type 1019 is
// always 12 bytes, whatever its length field says.
static InternalLinkInfo findInternalLinkTLV(const uint8_t* v, uint32_t tvlLength) {
    InternalLinkInfo info;
    const uint8_t* tlvBase = v + csiTlvStart(v); // caller checked the bounds
    size_t pos = 0;
    while (pos + 8 <= tvlLength) {
        uint32_t typ = le32(tlvBase + pos);
        uint32_t length = le32(tlvBase + pos + 4);
        size_t valueStart = pos + 8;
        if (typ == 1019 && g_coreuiVersion <= 846) length = 12;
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

// An attribute the link does not name must be 0 in the target. CoreUI looks up
// the exact key built in KEYFORMAT order (_CUIFillCARKeyArrayForRenditionKey2).
// Difference: CoreUI drops link attributes that KEYFORMAT lacks, while this
// finds no match for them (25 is handled by the caller).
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

// Link rectangles have a lower-left origin: the crop starts at row
// height - (y + h), as in CoreUI's -[_CUIInternalLinkRendition unslicedImage].
static bool cropPixelRect(const DecodedPixels& source, const InternalLinkInfo& rect, DecodedPixels& out, std::string& err) {
    if (rect.w == 0 || rect.h == 0) { err = "empty linked rectangle"; return false; }
    if (rect.x + rect.w > source.width) { err = "rectangle exceeds source width"; return false; }
    int64_t y0 = (int64_t)source.height - (int64_t)rect.y - (int64_t)rect.h;
    if (y0 < 0 || (uint64_t)y0 + rect.h > source.height) { err = "rectangle exceeds source height"; return false; }
    out.width = rect.w; out.height = rect.h; out.components = source.components;
    out.deep = source.deep;
    out.pixels.assign((size_t)rect.w * rect.h * source.components, 0);
    for (uint32_t row = 0; row < rect.h; row++) {
        const uint8_t* srcRow = source.pixels.data() + ((size_t)(y0 + row) * source.width + rect.x) * source.components;
        uint8_t* dstRow = out.pixels.data() + (size_t)row * rect.w * source.components;
        memcpy(dstRow, srcRow, (size_t)rect.w * source.components);
    }
    return true;
}

int main(int argc, char** argv) {
    if (argc < 3) {
        std::cerr << "usage: " << argv[0] << " <Assets.car> <output_dir>\n";
        return 1;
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

    // Full key of every rendition, used to resolve internal links.
    std::vector<std::vector<std::pair<uint16_t,uint16_t>>> fullKeys(renditions.size());
    for (size_t i = 0; i < renditions.size(); i++) {
        auto& kv = renditions[i];
        if (kv.key.size() < tokens.size() * 2) continue;
        for (size_t t = 0; t < tokens.size(); t++) {
            uint16_t val = le16(kv.key.data() + t * 2);
            fullKeys[i].push_back({(uint16_t)tokens[t], val});
        }
    }

    if (named.count("CARHEADER")) {
        const BOMPointer& hdr = g_blocks[named["CARHEADER"]];
        if (hdr.length >= 8 && (size_t)hdr.address + 8 <= g_data.size()) g_coreuiVersion = le32(g_data.data() + hdr.address + 4);
    }

    // Appearance ID -> name, so that light/dark variants are identifiable.
    std::map<uint16_t, std::string> appearanceNames;
    if (named.count("APPEARANCEKEYS")) {
        for (auto& kv : walkTree(named["APPEARANCEKEYS"])) {
            if (kv.value.size() >= 2)
                appearanceNames[le16(kv.value.data())] = std::string((const char*)kv.key.data(), strnlen((const char*)kv.key.data(), kv.key.size()));
        }
    }
    std::vector<std::string> jsonColors, jsonGradients, jsonSizes, jsonRecords;
    // Names for references in records. Layer and mesh assets may have no
    // FACETKEYS entry, so fall back to the rendition's own name.
    NameMap refNames = facetNames;
    for (size_t t = 0; t < tokens.size(); t++) {
        if (tokens[t] != 17) continue;
        for (auto& r : renditions) {
            if (r.key.size() < (t + 1) * 2 || r.value.size() < 168) continue;
            const std::string name = boundedString(r.value.data() + 40, 128);
            if (!name.empty() && name != kNoName) refNames.emplace(le16(r.key.data() + t * 2), name);
        }
    }
    const std::string jsonPath = outDir + "/records.json";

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
        // Header: 180 bytes, then u32 renditionLength[bitmapCount], tvlLength bytes of
        // TLVs, then the data (CoreUI's _initWithCSIHeader loaders).
        uint32_t bitmapCount  = le32(v + 172);
        uint32_t renditionLen = le32(v + 180);

        // Name: 128 bytes at offset 40, as read by CoreUI's -[CUIThemeRendition
        // _initWithCSIHeader:version:].
        csimetaName = std::string((const char*)(v + 40), strnlen((const char*)(v + 40), 128));
        const bool placeholderName = csimetaName == kNoName;
        if (placeholderName) csimetaName.clear(); // use the asset name

        size_t renditionStart = csiTlvStart(v) + tvlLength;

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
                      << " (tlvStart+tvl+renditionLen=" << (renditionStart + renditionLen) << ")\n";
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
        std::string niceBase = !csimetaName.empty() ? sanitize(stripExt(csimetaName)) : sanitize(placeholderName ? baseName : baseName + suffix); // no scale suffix for data

        auto uniqueName = [&](const std::string& ext){
            std::string n = niceBase;
            int& c = nameCounts[n];
            std::string full = c == 0 ? n : (n + "_" + std::to_string(c));
            c++;
            return outDir + "/" + full + "." + ext;
        };

        // Key attributes that tell variants of one name apart.
        auto variantKey = [&]() {
        std::string key;
        for (size_t t = 0; t < tokens.size(); t++) {
            const uint16_t value = le16(kv.key.data() + t * 2);
            const char* attr = tokens[t] == 7 ? "appearance" : tokens[t] == 12 ? "scale" : tokens[t] == 15 ? "idiom" :
                               tokens[t] == 16 ? "subtype" : tokens[t] == 24 ? "displayGamut" : nullptr;
            if (!attr || (value == 0 && tokens[t] != 7)) continue;
            key += std::string(", \"") + attr + "\": " + std::to_string(value);
            if (tokens[t] == 7 && appearanceNames.count(value)) key += ", \"appearanceName\": " + jsonString(appearanceNames[value]);
        }
            return key;
        };

        // The whole CSI value, for records that are not decoded.
        auto saveRecord = [&]() {
            std::string path = uniqueName("csi");
            std::ofstream out(path, std::ios::binary);
            out.write((const char*)v, (std::streamsize)kv.value.size());
            return (bool)out;
        };

        // Layouts whose content is not pixels. Each class is the one CoreUI
        // picks for the value.
        {
            std::string fields;
            bool isRecord = true, ok = false;
            switch (layout) {
                case 1001: ok = externalLinkToJson(rdata, renditionLen, fields); break;
                case 1002: case 1018: case 1019: case 1020: ok = layerStackToJson(v, tvlLength, refNames, fields); break;
                case 1005: ok = nameContentToJson(v, tvlLength, fields); break;
                case 1007: ok = textureToJson(rdata, renditionLen, refNames, fields); break;
                case 1011: ok = modelAssetToJson(rdata, renditionLen, refNames, fields); break;
                default: isRecord = false; break;
            }
            // Stubs: theme gradient and effect, thinning placeholder, model
            // mesh and submesh, text style, and values CoreUI has no class for.
            const bool stub = layout == 6 || layout == 7 || layout == 1006 || layout == 1012 ||
                              layout == 1015 || layout == 1016 || layout > 1021;
            if (ok) {
                jsonRecords.push_back("{\"name\": " + jsonString(csimetaName.empty() ? baseName : csimetaName) + variantKey() +
                                      ", \"layout\": " + jsonString(layoutName(layout)) + ", \"layoutID\": " + std::to_string(layout) + ", " + fields + "}");
                // Keep any file data the record carries besides its TLVs.
                if (renditionLen > 12 && memcmp(rdata, "DWAR", 4) == 0 && le32(rdata + 8) != 0 && !saveRecord()) skipEntry("file write failed");
                else extractEntry(jsonPath);
                continue;
            }
            if (stub || isRecord) {
                const std::string why = stub ? "not decoded" : "unrecognised record";
                if (saveRecord()) skipEntry("stub: " + layoutName(layout) + " " + why + " (saved as .csi)");
                else skipEntry("file write failed");
                continue;
            }
            // CoreUI's texture images hold one CELM block per mip level. Only
            // the first is decoded below; keep the record for the others.
            if (layout == 1008 && le32(v + 172) > 1 && !saveRecord()) skipEntry("file write failed");
        }

        if (layout == (uint16_t)RenditionLayoutType::InternalReference) {
            InternalLinkInfo link = findInternalLinkTLV(v, tvlLength);
            if (link.found) {
                // Some catalogs keep the deployment target (attribute 25) in
                // the "placeholder" slot (5) of their keys, while links still
                // name 25. CoreUI appears to drop an attribute missing from
                // KEYFORMAT; this picks the matching per-target variant.
                if (std::find(tokens.begin(), tokens.end(), 25u) == tokens.end() &&
                    std::find(tokens.begin(), tokens.end(), 5u) != tokens.end()) {
                    for (auto& attr : link.linkedKey)
                        if (attr.first == 25) attr.first = 5;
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
                if (!targetCache.count(targetIdx)) {
                    DecodedPixels decoded;
                    std::string derr;
                    if (!decodeCELMPixels(renditions[targetIdx].value, decoded, derr)) {
                        skipEntry("internal link: target rendition #" + std::to_string(targetIdx) + " decode failed: " + derr);
                        continue;
                    }
                    targetCache[targetIdx] = std::move(decoded);
                }
                DecodedPixels cropped;
                std::string cerr;
                if (!cropPixelRect(targetCache[targetIdx], link, cropped, cerr)) {
                    skipEntry("internal link: crop failed: " + cerr);
                    continue;
                }
                std::string outPath;
                bool wrote = false;
                if (cropped.deep) {
                    outPath = uniqueName("png");
                    wrote = writePNG16(outPath, cropped.width, cropped.height, cropped.components, cropped.pixels);
                } else if (cropped.components == 4) {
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

        // Raw-data renditions (DATA, JPEG, HEIF, PDF, SVG, ...), recognised by
        // their magic as in CoreUI's _CUIRawDataRendition:
        // 'RAWD' + u32 flags + u32 length + data. Non-zero flags means the
        // data is LZFSE-compressed.
        if (renditionLen >= 12 && memcmp(rdata, "DWAR", 4) == 0) {
            uint32_t rawFlags = le32(rdata + 4);
            uint32_t rawLen = le32(rdata + 8);
            if (rawLen > renditionLen - 12) { skipEntry("RAWD length mismatch"); continue; }
            const uint8_t* bytes = rdata + 12;
            size_t byteCount = rawLen;
            std::vector<uint8_t> plain;
            if (rawFlags != 0 && rawLen != 0) {
                size_t got = 0;
                for (size_t cap = (size_t)rawLen * 8 + (1u << 20); cap <= (1u << 30); cap *= 4) {
                    plain.resize(cap);
                    got = lzfse_decode_buffer(plain.data(), cap, bytes, rawLen, nullptr);
                    if (got < cap) break;
                }
                if (got == 0 || got >= plain.size()) { skipEntry("RAWD lzfse decode failed"); continue; }
                bytes = plain.data();
                byteCount = got;
            }
            // Prefer the original extension (niceBase has it stripped).
            // TLV 1005: u32 length, u32 0, identifier (read at offset 8, as
            // CoreUI's -[CUIThemeRendition _initalizeMetadataFromCSIData:version:]).
            std::string dataExt = "dat";
            size_t utiLen = 0;
            const uint8_t* uti = findTlv(v, tvlLength, 1005, utiLen);
            if (uti && utiLen > 8 && le32(uti + 4) == 0) dataExt = extensionForUti(boundedString(uti + 8, utiLen - 8));
            if (strcmp(pixFmt, "JPEG") == 0) dataExt = "jpg";
            else if (strcmp(pixFmt, "HEIF") == 0) dataExt = "heic";
            else if (strcmp(pixFmt, "PDF ") == 0) dataExt = "pdf";
            else if (strcmp(pixFmt, "SVG ") == 0) dataExt = "svg";
            size_t dot = csimetaName.find_last_of('.');
            if (dot != std::string::npos && dot > 0 && csimetaName.size() - dot >= 2 && csimetaName.size() - dot <= 6) {
                dataExt = sanitize(csimetaName.substr(dot + 1));
            }
            std::string outPath = uniqueName(dataExt);
            std::ofstream out(outPath, std::ios::binary);
            out.write((const char*)bytes, (std::streamsize)byteCount);
            if (out) extractEntry(outPath);
            else skipEntry("file write failed");
        }
        else if (zeroFmt && (layout == (uint16_t)RenditionLayoutType::Color ||
                             layout == (uint16_t)RenditionLayoutType::NamedGradient ||
                             layout == (uint16_t)RenditionLayoutType::MultisizeImageSet)) {
            std::string fields;
            std::vector<std::string>* list;
            bool ok;
            if (layout == (uint16_t)RenditionLayoutType::Color) {
                list = &jsonColors; ok = colorToJson(rdata, renditionLen, fields);
            } else if (layout == (uint16_t)RenditionLayoutType::NamedGradient) {
                list = &jsonGradients; ok = gradientToJson(rdata, renditionLen, fields);
            } else {
                list = &jsonSizes; ok = multisizeToJson(rdata, renditionLen, fields);
            }
            if (!ok) { skipEntry(layoutName(layout) + ": unrecognised record"); continue; }

            const std::string key = variantKey();
            list->push_back("{\"name\": " + jsonString(csimetaName.empty() ? baseName : csimetaName) + key + ", " + fields + "}");
            extractEntry(jsonPath);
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
            // CELM header: tag, u32 flags, u32 compressionType, u32 length, data. Flags
            // bit 0 means KCBC chunks (CoreUI's -[_CSIRenditionBlockData
            // expandCSIBitmapData:fromSlice:makeReadOnly:]).
            uint32_t flags = le32(rdata + 4);
            uint32_t compressionType = le32(rdata + 8);
            uint32_t rawLenField = le32(rdata + 12);
            compressionStr = compressionName(compressionType);
            (void)flags;

            // Payloads that are files in their own right are written as such.
            {
                const uint8_t* body = rdata + 16;
                const size_t bodyLen = renditionLen - 16;
                std::vector<uint8_t> fileBytes;
                std::string fileExt, fileErr;
                if (compressionType == (uint32_t)RenditionCompressionType::JPEGLZFSE) {
                    // An opaque image is the JPEG itself; with real alpha it
                    // is decoded and written as PNG below.
                    JpegWithAlpha parts;
                    if (!parseJpegAlpha(body, bodyLen, width, height, parts, fileErr)) { skipEntry(fileErr); continue; }
                    if (parts.alpha.empty()) { fileBytes.assign(parts.jpeg, parts.jpeg + parts.jpegLen); fileExt = "jpg"; }
                } else if (compressionType == (uint32_t)RenditionCompressionType::HEVC) {
                    // u32 ?, u32 length, image file (CoreUI hands it to ImageIO)
                    if (bodyLen < 8 || le32(body + 4) == 0 || le32(body + 4) > bodyLen - 8) { skipEntry("HEVC: truncated"); continue; }
                    fileBytes.assign(body + 8, body + 8 + le32(body + 4));
                    fileExt = "heic";
                } else if (compressionType == (uint32_t)RenditionCompressionType::ASTC ||
                           compressionType == (uint32_t)RenditionCompressionType::DXTC) {
                    // u32 lzfseFlag, u32 packedLen, u32 plainLen, data
                    if (bodyLen < 12) { skipEntry(compressionStr + ": truncated"); continue; }
                    const size_t packedLen = le32(body + 4), plainLen = le32(body + 8);
                    if (plainLen == 0 || plainLen > (1u << 30)) { skipEntry(compressionStr + ": bad length"); continue; }
                    if (le32(body) != 0) {
                        if (packedLen > bodyLen - 12) { skipEntry(compressionStr + ": truncated"); continue; }
                        fileBytes.resize(plainLen + 1);
                        if (lzfse_decode_buffer(fileBytes.data(), fileBytes.size(), body + 12, packedLen, nullptr) != plainLen) { skipEntry(compressionStr + ": lzfse decode failed"); continue; }
                        fileBytes.resize(plainLen);
                    } else {
                        if (plainLen > bodyLen - 12) { skipEntry(compressionStr + ": truncated"); continue; }
                        fileBytes.assign(body + 12, body + 12 + plainLen);
                    }
                    static const uint8_t astcMagic[4] = {0x13, 0xAB, 0xA1, 0x5C};
                    if (fileBytes.size() >= 4 && memcmp(fileBytes.data(), astcMagic, 4) == 0) fileExt = "astc";
                    else if (fileBytes.size() >= 4 && memcmp(fileBytes.data(), "ATEC", 4) == 0) {
                        std::vector<uint8_t> dds;
                        if (atecToDds(fileBytes, dds)) { fileBytes.swap(dds); fileExt = "dds"; }
                        else fileExt = "atec";
                    }
                    else fileExt = "bin";
                }
                if (!fileExt.empty()) {
                    std::string outPath = uniqueName(fileExt);
                    std::ofstream out(outPath, std::ios::binary);
                    out.write((const char*)fileBytes.data(), (std::streamsize)fileBytes.size());
                    if (out) extractEntry(outPath);
                    else skipEntry("file write failed");
                    continue;
                }
            }

            if (compressionType != (uint32_t)RenditionCompressionType::Uncompressed &&
                compressionType != (uint32_t)RenditionCompressionType::LZFSE &&
                compressionType != (uint32_t)RenditionCompressionType::LZVN &&
                compressionType != (uint32_t)RenditionCompressionType::Zip &&
                compressionType != (uint32_t)RenditionCompressionType::RLE &&
                compressionType != (uint32_t)RenditionCompressionType::JPEGLZFSE &&
                compressionType != (uint32_t)RenditionCompressionType::Blurred &&
                compressionType != (uint32_t)RenditionCompressionType::DeepMap2 &&
                compressionType != (uint32_t)RenditionCompressionType::DeepMapLZFSE &&
                compressionType != (uint32_t)RenditionCompressionType::PaletteImg) {
                skipEntry("compressed(" + compressionStr + ") - not implemented");
                continue;
            }

            if (strcmp(pixFmt, "RGBW") == 0 || strcmp(pixFmt, "GA16") == 0 || strcmp(pixFmt, "RGB5") == 0 ||
                compressionType == (uint32_t)RenditionCompressionType::Blurred ||
                compressionType == (uint32_t)RenditionCompressionType::JPEGLZFSE ||
                compressionType == (uint32_t)RenditionCompressionType::RLE) {
                DecodedPixels deepPixels;
                std::string deepErr;
                if (!decodeCELMPixels(kv.value, deepPixels, deepErr)) {
                    skipEntry(compressionStr + " " + pixFmt + ": " + deepErr);
                    continue;
                }
                std::string outPath = uniqueName("png");
                bool wroteDecoded;
                if (deepPixels.deep) {
                    wroteDecoded = writePNG16(outPath, deepPixels.width, deepPixels.height, deepPixels.components, deepPixels.pixels);
                } else {
                    if (deepPixels.components == 4) // B,G,R,A -> R,G,B,A
                        for (size_t i = 0; i < deepPixels.pixels.size(); i += 4) std::swap(deepPixels.pixels[i], deepPixels.pixels[i + 2]);
                    wroteDecoded = writePNG(outPath, deepPixels.width, deepPixels.height, deepPixels.components == 4 ? 6 : 4,
                                            (uint8_t)deepPixels.components, deepPixels.pixels);
                }
                if (wroteDecoded) extractEntry(outPath);
                else skipEntry("PNG write failed");
                continue;
            }

            if (compressionType == (uint32_t)RenditionCompressionType::PaletteImg) {
                if (16 + (size_t)rawLenField > renditionLen) { skipEntry("bad pixel data"); continue; }
                if (width == 0 || height == 0) { skipEntry("bad pixel data"); continue; }
                if (strcmp(pixFmt, "ARGB") != 0) { skipEntry(std::string("palette_img: unsupported pixelFormat(") + pixFmt + ")"); continue; }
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

            if (compressionType == (uint32_t)RenditionCompressionType::DeepMap2 ||
                compressionType == (uint32_t)RenditionCompressionType::DeepMapLZFSE) {
                // Deepmap and Deepmap2 decode to tightly packed rows (deepmap2_decode.cpp).
                DeepMap2Bitmap dm2;
                std::string dm2Err;
                if (!decodeDeepmapCELM(rdata, renditionLen, width, height, dm2, dm2Err)) {
                    skipEntry(compressionStr + " decode failed: " + dm2Err);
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

            if (compressionType == (uint32_t)RenditionCompressionType::Uncompressed) {
                if (16 + (size_t)rawLenField > renditionLen) { skipEntry("bad pixel data"); continue; }
                px = rdata + 16;
                pxLen = rawLenField;
            } else { // LZFSE, LZVN, zip
                if (bpp == 0 || width == 0 || height == 0) {
                    skipEntry(std::string("compressed(") + compressionStr + ") unsupported pixelFormat(" + pixFmt + ")");
                    continue;
                }
                std::string streamErr;
                if (!readCelmStream(compressionType, rdata, renditionLen, width, height, (size_t)bpp, pixbuf, streamErr)) {
                    skipEntry("compressed(" + compressionStr + "): " + streamErr);
                    continue;
                }
                px = pixbuf.data();
                pxLen = pixbuf.size();
            }

            if (width == 0 || height == 0) { skipEntry("bad pixel data"); continue; }

            // Rows may be padded. Unverified heuristic: the stride is inferred from how
            // much longer the data is than a tightly packed image.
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
                        // Stored byte order is B,G,R,A: CoreUI creates these images with 32-bit
                        // little-endian, alpha-first bitmap flags.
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

    if (!jsonColors.empty() || !jsonGradients.empty() || !jsonSizes.empty() || !jsonRecords.empty()) {
        std::ofstream json(jsonPath, std::ios::binary);
        auto section = [&](const char* title, const std::vector<std::string>& items, bool last) {
            json << "  \"" << title << "\": [";
            for (size_t i = 0; i < items.size(); i++) json << (i ? ",\n    " : "\n    ") << items[i];
            json << (items.empty() ? "]" : "\n  ]") << (last ? "\n" : ",\n");
        };
        json << "{\n";
        section("colors", jsonColors, false);
        section("gradients", jsonGradients, false);
        section("multisizeImageSets", jsonSizes, false);
        section("records", jsonRecords, true);
        json << "}\n";
        if (!json) { std::cerr << "failed to write " << jsonPath << "\n"; return 1; }
    }
    std::cout << "\nManifest written to " << outDir << "/manifest.txt (all " << renditions.size() << " entries)\n";
    std::cout << "Extracted: " << extracted << "   Skipped: " << skipped << "\n";
    if (!skipReasons.empty()) {
        std::cout << "Skip reasons:\n";
        for (auto& kvp : skipReasons) std::cout << "  " << kvp.first << ": " << kvp.second << "\n";
    }
    return 0;
}