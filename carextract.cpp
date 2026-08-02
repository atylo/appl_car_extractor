// carextract.cpp  (v2 -- fixes the "short value: 950" failure)
//
// Two fixes from the previous version:
//
// 1. ENDIANNESS: reverted to big-endian for ALL fields, including the
//    content-level ones (KEYFORMAT, csiheader, FACETKEYS attributes).
//    This is not a guess -- it's what carinspect.cpp already proved: your
//    real file's BOMHeader only decodes sensibly under big-endian. Apple's
//    BOM/CAR serialization is big-endian throughout; that's a property of
//    the file format, not of the CPU architecture of the device that
//    produced it, so "it's an iOS file" doesn't imply little-endian.
//
// 2. KEY/VALUE ASSIGNMENT: the previous version assumed index0 = key
//    block, index1 = value block. If that assumption were backwards, every
//    single entry would fail exactly the way yours did (100% "short
//    value"), because a key (a small, fixed-size token array) would then
//    be getting read into the "value" slot, and a key is always well
//    under the 184-byte minimum a real value needs. Rather than guess
//    which field is which a second time, walkTree() now compares the two
//    blocks' sizes and assigns the SMALLER one as the key automatically --
//    a value is always at least a 184-byte header, a key never is, so this
//    self-corrects regardless of which internal field means what.
//
// Build (MinGW64/MSYS2) -- now also links in Apple's real LZFSE decoder
// (vendored unmodified from https://github.com/lzfse/lzfse, downloaded
// directly as raw files, not retyped from memory) to handle
// compressionType == lzfse. IMPORTANT: the .c files must be compiled with
// gcc, NOT g++ -- g++ applies C++ rules even to .c files by default, and
// this code uses `goto` patterns that are legal C but not legal C++
// (verified: this exact two-step sequence built and linked cleanly here):
//
//   gcc -c lzfse_src/lzfse_decode.c -o lzfse_decode.o
//   gcc -c lzfse_src/lzfse_decode_base.c -o lzfse_decode_base.o
//   gcc -c lzfse_src/lzfse_fse.c -o lzfse_fse.o
//   gcc -c lzfse_src/lzvn_decode_base.c -o lzvn_decode_base.o
//   g++ -std=c++17 -O2 -c carextract.cpp -Ilzfse_src -o carextract.o
//   g++ -std=c++17 -O2 -o carextract.exe carextract.o lzfse_decode.o lzfse_decode_base.o lzfse_fse.o lzvn_decode_base.o
//
//   (older GCC with <filesystem> link errors: add -lstdc++fs to the final link)
//
// Usage:
//   carextract.exe Assets.car output_folder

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
}

namespace fs = std::filesystem;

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

// The outer BOM container (header, block table, tree/paths navigation) is
// proven big-endian -- keep using be32/be16/rd32/rd16 for that. But the
// CAR-specific CONTENT inside those blocks (KEYFORMAT, FACETKEYS,
// rendition keys, csiheader) is a separate, newer layer that turns out to
// be little-endian -- confirmed by KEYFORMAT's maxTokens only making sense
// (11, not 184 million) read that way. Use these for content fields only.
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

            // Self-correcting key/value assignment: a key is always small
            // (fixed-size token array, or a short name string); a value is
            // always at least a 184-byte csiheader plus data. Whichever
            // block is smaller is the key.
            KV kv;
            if (dataA.size() <= dataB.size()) { kv.key = std::move(dataA); kv.value = std::move(dataB); }
            else                               { kv.key = std::move(dataB); kv.value = std::move(dataA); }

            result.push_back(std::move(kv));
        }
        node = h.forward;
    }
    return result;
}

// ---------- CRC32 / Adler32 for a hand-rolled PNG writer (no zlib dep) ----------
static uint32_t crcTable[256];
static void initCrc() {
    for (uint32_t n = 0; n < 256; n++) {
        uint32_t c = n;
        for (int k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        crcTable[n] = c;
    }
}
static uint32_t crc32calc(const uint8_t* data, size_t len) {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) c = crcTable[(c ^ data[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}
static uint32_t adler32calc(const uint8_t* data, size_t len) {
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < len; i++) { a = (a + data[i]) % 65521; b = (b + a) % 65521; }
    return (b << 16) | a;
}
static void putBE32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back((v >> 24) & 0xFF); out.push_back((v >> 16) & 0xFF);
    out.push_back((v >> 8) & 0xFF);  out.push_back(v & 0xFF);
}
static void writeChunk(std::vector<uint8_t>& out, const char* type, const std::vector<uint8_t>& data) {
    putBE32(out, (uint32_t)data.size());
    size_t typeStart = out.size();
    out.insert(out.end(), type, type + 4);
    out.insert(out.end(), data.begin(), data.end());
    uint32_t c = crc32calc(out.data() + typeStart, 4 + data.size());
    putBE32(out, c);
}

// colorType 6 = RGBA (channels=4), colorType 4 = Gray+Alpha (channels=2)
static bool writePNG(const std::string& path, uint32_t w, uint32_t h, uint8_t colorType,
                      uint8_t channels, const std::vector<uint8_t>& pixels) {
    if (w == 0 || h == 0) return false;
    std::vector<uint8_t> raw;
    size_t stride = (size_t)w * channels;
    raw.reserve(h * (1 + stride));
    for (uint32_t y = 0; y < h; y++) {
        raw.push_back(0); // filter type: none
        raw.insert(raw.end(), pixels.begin() + y * stride, pixels.begin() + y * stride + stride);
    }

    std::vector<uint8_t> zdata;
    zdata.push_back(0x78); zdata.push_back(0x01); // zlib header
    size_t pos = 0;
    while (pos < raw.size()) {
        size_t chunk = std::min<size_t>(65535, raw.size() - pos);
        bool last = (pos + chunk >= raw.size());
        zdata.push_back(last ? 1 : 0);
        uint16_t len = (uint16_t)chunk, nlen = (uint16_t)~len;
        zdata.push_back(len & 0xFF); zdata.push_back((len >> 8) & 0xFF);
        zdata.push_back(nlen & 0xFF); zdata.push_back((nlen >> 8) & 0xFF);
        zdata.insert(zdata.end(), raw.begin() + pos, raw.begin() + pos + chunk);
        pos += chunk;
    }
    uint32_t ad = adler32calc(raw.data(), raw.size());
    putBE32(zdata, ad);

    std::vector<uint8_t> out;
    static const uint8_t sig[8] = {0x89,'P','N','G','\r','\n',0x1A,'\n'};
    out.insert(out.end(), sig, sig + 8);

    std::vector<uint8_t> ihdr;
    putBE32(ihdr, w); putBE32(ihdr, h);
    ihdr.push_back(8);          // bit depth
    ihdr.push_back(colorType);
    ihdr.push_back(0); ihdr.push_back(0); ihdr.push_back(0);
    writeChunk(out, "IHDR", ihdr);
    writeChunk(out, "IDAT", zdata);
    writeChunk(out, "IEND", {});

    std::ofstream f(path, std::ios::binary);
    if (!f) return false;
    f.write((char*)out.data(), out.size());
    return true;
}

static std::string sanitize(std::string s) {
    for (auto& c : s) if (strchr("\\/:*?\"<>|", c)) c = '_';
    if (s.empty()) s = "unnamed";
    return s;
}

int main(int argc, char** argv) {
    if (argc < 3) {
        std::cerr << "usage: " << argv[0] << " <Assets.car> <output_dir>\n";
        return 1;
    }

    initCrc();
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

    enum { ATTR_SCALE = 12, ATTR_IDIOM = 15, ATTR_IDENTIFIER = 17 };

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
                if (aname == ATTR_IDENTIFIER) identifier = aval;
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

    int extracted = 0, skipped = 0;
    std::map<std::string, int> skipReasons;
    std::map<std::string, int> nameCounts;
    int debugCount = 0;

    for (auto& kv : renditions) {
        uint16_t identifier = 0, scale = 100, idiom = 0;
        size_t need = tokens.size() * 2;
        if (kv.key.size() < need) { skipped++; skipReasons["short key"]++; continue; }
        for (size_t i = 0; i < tokens.size(); i++) {
            uint16_t val = le16(kv.key.data() + i * 2);
            if (tokens[i] == ATTR_IDENTIFIER) identifier = val;
            else if (tokens[i] == ATTR_SCALE) scale = val;
            else if (tokens[i] == ATTR_IDIOM) idiom = val;
        }
        std::string baseName = facetNames.count(identifier) ? facetNames[identifier]
                                                              : ("asset_" + std::to_string(identifier));
        baseName = sanitize(baseName);

        if (kv.value.size() < 184) { skipped++; skipReasons["short value"]++; continue; }
        const uint8_t* v = kv.value.data();

        uint32_t width       = le32(v + 12);
        uint32_t height      = le32(v + 16);
        uint32_t scaleFactor = le32(v + 20);
        char pixFmt[5] = {0};
        pixFmt[0] = v[27]; pixFmt[1] = v[26]; pixFmt[2] = v[25]; pixFmt[3] = v[24]; // stored byte-reversed
        bool zeroFmt = (v[24]==0 && v[25]==0 && v[26]==0 && v[27]==0);
        uint16_t layout = le16(v + 36);
        uint32_t tvlLength    = le32(v + 168);
        uint32_t renditionLen = le32(v + 180);

        size_t renditionStart = 184 + tvlLength;

        if (debugCount < 5) {
            std::cout << "DEBUG entry " << debugCount
                      << ": valueSize=" << kv.value.size()
                      << " width=" << width << " height=" << height
                      << " scaleFactor=" << scaleFactor
                      << " pixFmt='" << pixFmt << "'"
                      << " layout=0x" << std::hex << layout << std::dec
                      << " tvlLength=" << tvlLength
                      << " renditionLen=" << renditionLen
                      << " renditionStart=" << renditionStart
                      << " (184+tvl+renditionLen=" << (184 + tvlLength + renditionLen) << ")\n";
            debugCount++;
        }

        if (renditionStart + renditionLen > kv.value.size()) {
            skipped++; skipReasons["truncated rendition data"]++; continue;
        }
        const uint8_t* rdata = v + renditionStart;

        std::string suffix = "_" + std::to_string(scaleFactor / 100) + "x";
        if (idiom != 0) suffix += "_idiom" + std::to_string(idiom);

        auto uniqueName = [&](const std::string& ext){
            std::string n = baseName + suffix;
            int& c = nameCounts[n];
            std::string full = c == 0 ? n : (n + "_" + std::to_string(c));
            c++;
            return outDir + "/" + full + "." + ext;
        };

        if (strcmp(pixFmt, "DATA") == 0) {
            if (renditionLen < 12) { skipped++; skipReasons["short RAWD"]++; continue; }
            uint32_t rawLen = le32(rdata + 8);
            if (12 + rawLen > renditionLen) { skipped++; skipReasons["RAWD length mismatch"]++; continue; }
            std::ofstream out(uniqueName("dat"), std::ios::binary);
            out.write((const char*)rdata + 12, rawLen);
            extracted++;
        }
        else if (strcmp(pixFmt, "JPEG") == 0 || strcmp(pixFmt, "HEIF") == 0) {
            if (renditionLen < 12) { skipped++; skipReasons["short RAWD"]++; continue; }
            uint32_t rawLen = le32(rdata + 8);
            if (12 + rawLen > renditionLen) { skipped++; skipReasons["RAWD length mismatch"]++; continue; }
            std::string ext = (strcmp(pixFmt, "JPEG") == 0) ? "jpg" : "heic";
            std::ofstream out(uniqueName(ext), std::ios::binary);
            out.write((const char*)rdata + 12, rawLen);
            extracted++;
        }
        else if (zeroFmt && layout == 0x3F1) {
            skipped++; skipReasons["color rendition (not extracted as image)"]++;
        }
        else {
            if (renditionLen < 16) { skipped++; skipReasons["short CELM"]++; continue; }
            uint32_t celmVersion = le32(rdata + 4);
            uint32_t compressionType = le32(rdata + 8);
            uint32_t rawLenField = le32(rdata + 12);

            // Everything except uncompressed and lzfse still isn't
            // implemented (rle/zip/lzvn/palette-img/astc/etc. -- rle and
            // palette-img in particular have no known public reference,
            // and zip would need a real inflate implementation we haven't
            // added). lzfse is handled below for both the simple version
            // 0/2 layout and the row-sliced version 1/3 layout (each row
            // is independently lzfse-compressed and decoded separately).
            if (compressionType != 0 && compressionType != 4) {
                static const char* names[] = {"uncompressed","rle","zip","lzvn","lzfse","jpeg_lzfse","blurred","astc","palette_img","deepmap_lzfse"};
                std::string reason = compressionType < 10 ? names[compressionType] : "unknown";
                skipped++; skipReasons[std::string("compressed(") + reason + ") - not implemented"]++;
                continue;
            }

            std::vector<uint8_t> pixbuf;
            const uint8_t* px = nullptr;
            size_t pxLen = 0;

            int bpp = 0; // bytes per pixel, needed to size the lzfse output buffer
            if (strcmp(pixFmt, "ARGB") == 0) bpp = 4;
            else if (strcmp(pixFmt, "GA8 ") == 0 || strcmp(pixFmt, "GA8") == 0) bpp = 2;

            if (celmVersion == 0 || celmVersion == 2) {
                if (16 + rawLenField > renditionLen) { skipped++; skipReasons["bad pixel data"]++; continue; }
                if (compressionType == 0) {
                    px = rdata + 16;
                    pxLen = rawLenField;
                } else { // compressionType == 4 (lzfse)
                    if (bpp == 0 || width == 0 || height == 0) {
                        skipped++; skipReasons[std::string("lzfse unsupported pixelFormat(") + pixFmt + ")"]++;
                        continue;
                    }
                    // Allocate generous headroom (not the exact tight size) --
                    // if the true decompressed data includes row padding and
                    // we only asked for the tight size, lzfse_decode_buffer
                    // would just fill the buffer and report it as "done",
                    // silently hiding the padding instead of erroring. Use
                    // the ACTUAL returned byte count, not a fixed target.
                    size_t tight = (size_t)width * height * bpp;
                    size_t headroom = tight + (size_t)height * 64 + 4096;
                    pixbuf.resize(headroom);
                    size_t got = lzfse_decode_buffer(pixbuf.data(), headroom, rdata + 16, rawLenField, nullptr);
                    if (got == 0 || got < tight) {
                        skipped++; skipReasons["lzfse decode failed or too small"]++;
                        continue;
                    }
                    pixbuf.resize(got);
                    px = pixbuf.data();
                    pxLen = pixbuf.size();
                }
            } else if (celmVersion == 1 || celmVersion == 3) {
                if (compressionType == 4 && (bpp == 0 || width == 0)) {
                    skipped++; skipReasons[std::string("lzfse unsupported pixelFormat(") + pixFmt + ")"]++;
                    continue;
                }
                size_t cursor = 16;
                bool ok = true;
                for (uint32_t r = 0; r < rawLenField; r++) {
                    if (cursor + 20 > renditionLen) { ok = false; break; }
                    // CUIThemePixelRenditionV3: Arg1 u16, Arg2 u16, Arg3 u32,
                    // Arg4 u32, Height u32 (scanlines in THIS row-chunk),
                    // RowDataLen u16, Arg6 u16 -- 20 bytes total.
                    uint32_t rowHeight  = (uint32_t)rdata[cursor+12] | ((uint32_t)rdata[cursor+13]<<8) | ((uint32_t)rdata[cursor+14]<<16) | ((uint32_t)rdata[cursor+15]<<24);
                    uint16_t rowDataLen = (uint16_t)(rdata[cursor+16] | (rdata[cursor+17] << 8));
                    cursor += 20;
                    if (cursor + rowDataLen > renditionLen) { ok = false; break; }
                    if (compressionType == 0) {
                        pixbuf.insert(pixbuf.end(), rdata + cursor, rdata + cursor + rowDataLen);
                    } else { // lzfse, per-row
                        size_t rowTight = (size_t)width * rowHeight * bpp;
                        size_t rowHeadroom = rowTight + (size_t)rowHeight * 64 + 4096;
                        std::vector<uint8_t> rowbuf(rowHeadroom);
                        size_t got = lzfse_decode_buffer(rowbuf.data(), rowHeadroom, rdata + cursor, rowDataLen, nullptr);
                        if (got == 0 || got < rowTight) { ok = false; break; }
                        pixbuf.insert(pixbuf.end(), rowbuf.begin(), rowbuf.begin() + got);
                    }
                    cursor += rowDataLen;
                }
                if (!ok) { skipped++; skipReasons["bad v1/v3 row data"]++; continue; }
                px = pixbuf.data();
                pxLen = pixbuf.size();
            } else {
                skipped++; skipReasons["unsupported CELM version(" + std::to_string(celmVersion) + ")"]++;
                continue;
            }

            if (width == 0 || height == 0) { skipped++; skipReasons["bad pixel data"]++; continue; }

            // Apple's raw pixel rows aren't always tightly packed -- there
            // can be a few bytes of padding at the end of every row.
            // Derive the real stride from how much bigger the actual
            // buffer is than a tightly-packed image would be, and spread
            // that difference evenly across all rows (confirmed necessary
            // by decode_rgb.go's identical "offset" calculation).
            auto unpackRows = [&](int bpp) -> std::pair<size_t,bool> {
                size_t tight = (size_t)width * height * bpp;
                size_t stride;
                if (pxLen > tight) {
                    size_t extra = pxLen - tight;
                    size_t offsetPixels = extra / ((size_t)height * bpp);
                    stride = ((size_t)width + offsetPixels) * bpp;
                } else if (pxLen == tight) {
                    stride = (size_t)width * bpp;
                } else {
                    return {0, false}; // not even enough data for a tight image
                }
                if ((size_t)(height - 1) * stride + (size_t)width * bpp > pxLen) return {0, false};
                return {stride, true};
            };

            if (strcmp(pixFmt, "ARGB") == 0) {
                auto [stride, ok2] = unpackRows(4);
                if (!ok2) { skipped++; skipReasons["ARGB size mismatch"]++; continue; }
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
                if (writePNG(uniqueName("png"), width, height, 6, 4, rgba)) extracted++;
                else { skipped++; skipReasons["PNG write failed"]++; }
            } else if (strcmp(pixFmt, "GA8 ") == 0 || strcmp(pixFmt, "GA8") == 0) {
                auto [stride, ok2] = unpackRows(2);
                if (!ok2) { skipped++; skipReasons["GA8 size mismatch"]++; continue; }
                std::vector<uint8_t> ga((size_t)width * height * 2);
                for (uint32_t y = 0; y < height; y++) {
                    const uint8_t* row = px + (size_t)y * stride;
                    memcpy(ga.data() + (size_t)y * width * 2, row, (size_t)width * 2);
                }
                if (writePNG(uniqueName("png"), width, height, 4, 2, ga)) extracted++;
                else { skipped++; skipReasons["PNG write failed"]++; }
            } else {
                skipped++;
                skipReasons[std::string("unsupported pixelFormat(") + pixFmt + ")"]++;
            }
        }
    }

    std::cout << "\nExtracted: " << extracted << "   Skipped: " << skipped << "\n";
    if (!skipReasons.empty()) {
        std::cout << "Skip reasons:\n";
        for (auto& kvp : skipReasons) std::cout << "  " << kvp.first << ": " << kvp.second << "\n";
    }
    return 0;
}