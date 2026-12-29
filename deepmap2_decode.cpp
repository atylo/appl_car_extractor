// deepmap2_decode.cpp
//
// Decoders for deepmap (CELM type 10) and deepmap2 (type 11).
//
// Behaviour was compared with Apple's vImage (vImageDeepmap2Decode,
// vImageDeepmapDecode) run in an x86_64 emulator; containers and KCBC
// chunking follow CoreUI. Signed 16-bit arithmetic is widened to int32 and
// truncated, so that wraparound is well defined.
//
// Attribution (required by its license, not evidence of Apple's behaviour):
// parts of the deepmap and deepmap2 code started as a C++ port of
// github.com/devcxm/carfile-go, MIT License, Copyright (c) 2026 devcxm.
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.

#include "deepmap2_decode.h"
#include <cstring>
#include <cmath>
#include <cstdint>

extern "C" {
#include "lzfse_src/lzfse.h"
#include "lzfse_src/lzvn_decode_buffer.h"
}

namespace {

int16_t add16(int16_t a, int16_t b) {
    return (int16_t)((int32_t)a + (int32_t)b);
}

int absInt(int v) { return v < 0 ? -v : v; }

// LZFSE decode, growing the buffer until the stream fits: lzfse_decode_buffer
// silently truncates and returns the buffer size when it does not.
bool lzfseDecode(const uint8_t* src, size_t srcLen, std::vector<uint8_t>& out, std::string& err) {
    for (size_t cap = srcLen * 8 + (1u << 20); cap <= (1u << 30); cap *= 4) {
        out.resize(cap);
        size_t got = lzfse_decode_buffer(out.data(), cap, src, srcLen, nullptr);
        if (got == 0) break;
        if (got < cap) { out.resize(got); return true; }
    }
    err = "lzfse decode failed";
    return false;
}

// A compressed segment is either an LZFSE stream ("bvx...") or a raw LZVN
// stream. maxOut bounds the LZVN output.
bool decodeSegment(const uint8_t* src, size_t srcLen, size_t maxOut,
                   std::vector<uint8_t>& out, std::string& err) {
    if (srcLen >= 4 && memcmp(src, "bvx", 3) == 0) return lzfseDecode(src, srcLen, out, err);
    out.resize(maxOut);
    size_t got = car_lzvn_decode_buffer(out.data(), maxOut, src, srcLen);
    if (got == 0) { err = "lzvn decode failed"; return false; }
    out.resize(got);
    return true;
}

// Wide raw/lossless data is what vImage copies to its output: IEEE half
// floats. Convert in place to 0..65535, clamped to 0..1.
void halfsToU16(std::vector<uint8_t>& px) {
    for (size_t i = 0; i + 1 < px.size(); i += 2) {
        const uint32_t h = (uint32_t)px[i] | ((uint32_t)px[i + 1] << 8);
        const int exp = (h >> 10) & 31, man = h & 1023;
        uint32_t v = 0;
        if (!(h & 0x8000)) {
            if (exp == 31) v = man ? 0 : 65535;
            else {
                const float f = exp ? std::ldexp((float)(man + 1024), exp - 25) : std::ldexp((float)man, -24);
                v = f >= 1.0f ? 65535 : (uint32_t)(f * 65535.0f + 0.5f);
            }
        }
        px[i] = (uint8_t)v; px[i + 1] = (uint8_t)(v >> 8);
    }
}

// Matches deepmap2DefaultRowCount: infer how many rows a decompressed
// "default"-method segment contains from its byte length alone.
bool deepmap2DefaultRowCount(size_t decodedBytes, int width, int components, int& rowsOut, std::string& err) {
    if (components != 2 && components != 4) { err = "unsupported component count"; return false; }
    size_t bytesPerRow = (size_t)width * (1 + 2 * (components - 1)) + 1;
    if (bytesPerRow == 0) { err = "zero bytesPerRow"; return false; }
    size_t rows = decodedBytes / bytesPerRow;
    if (rows == 0 || ((bytesPerRow * rows + 15) & ~(size_t)15) != decodedBytes) {
        err = "cannot derive row count from decoded bytes";
        return false;
    }
    rowsOut = (int)rows;
    return true;
}

// Matches unpredictDeepmapRow exactly.
void unpredictDeepmapRow(std::vector<int16_t>& row, const std::vector<int16_t>& previous, uint8_t predictor) {
    switch (predictor) {
    case 0:
        return;
    case 1:
        for (int c = 0; c < 3; c++) row[c] = add16(row[c], previous[c]);
        for (size_t i = 3; i < row.size(); i += 3) {
            int leftY = row[i - 3];
            int upY = previous[i];
            int upLeftY = previous[i - 3];
            const int16_t* predict = &row[i - 3];
            if (absInt(upY - upLeftY) > absInt(leftY - upLeftY)) predict = &previous[i];
            for (int c = 0; c < 3; c++) row[i + c] = add16(row[i + c], predict[c]);
        }
        return;
    case 2:
        for (size_t i = 3; i < row.size(); i++) row[i] = add16(row[i], row[i - 3]);
        return;
    case 3:
        for (size_t i = 0; i < row.size(); i++) row[i] = add16(row[i], previous[i]);
        return;
    case 4:
        for (int c = 0; c < 3; c++) row[c] = add16(row[c], previous[c]);
        for (size_t i = 3; i < row.size(); i++) {
            int32_t sum = (int32_t)row[i - 3] + (int32_t)previous[i] + 1;
            if (sum < 0) sum++;
            row[i] = add16(row[i], (int16_t)(sum >> 1));
        }
        return;
    default:
        return;
    }
}

// Matches decodeDeepmap2DefaultPixels exactly.
bool decodeDeepmap2DefaultPixels(const std::vector<uint8_t>& src, int width, int height, int components,
                                  std::vector<uint8_t>& pixelsOut, std::string& err, bool wide = false) {
    if (components != 2 && components != 4) { err = "dmp2 default encoding: unsupported components"; return false; }
    size_t pixelCount = (size_t)width * height;
    int residualComponents = components - 1;
    size_t needed = pixelCount + (size_t)height + 2u * residualComponents * pixelCount;
    if (src.size() < needed) { err = "dmp2 default data too small"; return false; }

    const uint8_t* alpha = src.data();
    const uint8_t* predictors = src.data() + pixelCount;
    const uint8_t* firstPlane = src.data() + pixelCount + height;
    const uint8_t* secondPlane = firstPlane + (size_t)residualComponents * pixelCount;

    std::vector<int16_t> previous((size_t)width * 3, 0);
    std::vector<int16_t> current((size_t)width * 3, 0);
    pixelsOut.assign(pixelCount * components * (wide ? 2 : 1), 0);

    for (int row = 0; row < height; row++) {
        std::fill(current.begin(), current.end(), (int16_t)0);
        for (int column = 0; column < width; column++) {
            for (int component = 0; component < residualComponents; component++) {
                size_t index = ((size_t)row * width + column) * residualComponents + component;
                // Deepmap stores the high-byte plane first and the
                // low/sign-byte plane second to improve the following
                // entropy compression.
                uint16_t encoded = (uint16_t)secondPlane[index] | ((uint16_t)firstPlane[index] << 8);
                int16_t value = (int16_t)(encoded >> 1);
                if (encoded & 1) value = (int16_t)(-value);
                current[column * 3 + component] = value;
            }
        }
        unpredictDeepmapRow(current, previous, predictors[row]);
        // Residual units are taken as 1/512 for wide formats; values are
        // clamped to 0..1, the range a PNG can hold.
        auto scale = [](int v) -> uint16_t {
            if (v <= 0) return 0;
            if (v >= 512) return 65535;
            return (uint16_t)((v * 65535 + 256) / 512);
        };
        for (int column = 0; column < width; column++) {
            int source = column * 3;
            size_t dest = ((size_t)row * width + column) * components * (wide ? 2 : 1);
            if (components == 2 && wide) {
                const uint16_t px[2] = { scale(current[source]), (uint16_t)(alpha[(size_t)row * width + column] * 257) };
                for (int i = 0; i < 2; i++) {
                    pixelsOut[dest + i * 2] = (uint8_t)px[i];
                    pixelsOut[dest + i * 2 + 1] = (uint8_t)(px[i] >> 8);
                }
                continue;
            }
            if (components == 2) {
                pixelsOut[dest] = (uint8_t)current[source];
                pixelsOut[dest + 1] = alpha[(size_t)row * width + column];
                continue;
            }
            int16_t y = current[source];
            int16_t co = (int16_t)((uint16_t)current[source + 1] << 1);
            int16_t cg = (int16_t)((uint16_t)current[source + 2] << 1);
            int16_t temporary = (int16_t)((int32_t)y - (int32_t)cg / 2);
            int16_t green = (int16_t)((int32_t)temporary + (int32_t)cg);
            int16_t blue = (int16_t)((int32_t)temporary - (int32_t)co / 2);
            int16_t red = (int16_t)((int32_t)blue + (int32_t)co);
            if (wide) {
                // Output is R,G,B,A, with "red" and "blue" named as below.
                const uint16_t px[4] = { scale(red), scale(green), scale(blue),
                                         (uint16_t)(alpha[(size_t)row * width + column] * 257) };
                for (int i = 0; i < 4; i++) {
                    pixelsOut[dest + i * 2] = (uint8_t)px[i];
                    pixelsOut[dest + i * 2 + 1] = (uint8_t)(px[i] >> 8);
                }
                continue;
            }
            pixelsOut[dest + 0] = (uint8_t)red;
            pixelsOut[dest + 1] = (uint8_t)green;
            pixelsOut[dest + 2] = (uint8_t)blue;
            pixelsOut[dest + 3] = alpha[(size_t)row * width + column];
        }
        std::swap(previous, current);
    }
    return true;
}

} // namespace

bool deepmap2Decode(const uint8_t* src, size_t srcLen, DeepMap2Bitmap& result, std::string& err) {
    // Matches decodeKCBCDeepmap2: an outer KCBC wrapper around one or more
    // dmp2 segments, chained the same way KCBC chunks pixel data elsewhere.
    if (srcLen >= 4 && memcmp(src, "KCBC", 4) == 0) {
        uint64_t totalHeight = 0;
        size_t offset = 0;
        int segment = 0;
        while (offset < srcLen) {
            if (srcLen - offset < 20) { err = "truncated KCBC Deepmap2 header"; return false; }
            if (memcmp(src + offset, "KCBC", 4) != 0) { err = "invalid KCBC Deepmap2 magic"; return false; }
            uint32_t chunkRows = (uint32_t)src[offset+12] | ((uint32_t)src[offset+13]<<8) | ((uint32_t)src[offset+14]<<16) | ((uint32_t)src[offset+15]<<24);
            uint32_t length     = (uint32_t)src[offset+16] | ((uint32_t)src[offset+17]<<8) | ((uint32_t)src[offset+18]<<16) | ((uint32_t)src[offset+19]<<24);
            uint64_t end = (uint64_t)(offset + 20) + length;
            if (end > srcLen) { err = "KCBC Deepmap2 segment needs more bytes than available"; return false; }
            DeepMap2Bitmap decoded;
            if (!deepmap2Decode(src + offset + 20, (size_t)(end - (offset + 20)), decoded, err)) {
                err = "KCBC Deepmap2 segment " + std::to_string(segment) + ": " + err;
                return false;
            }
            if (decoded.height != chunkRows) { err = "KCBC Deepmap2 segment row count mismatch"; return false; }
            if (segment == 0) {
                result = decoded;
            } else {
                if (decoded.width != result.width || decoded.components != result.components) {
                    err = "KCBC Deepmap2 segment geometry mismatch"; return false;
                }
                result.pixels.insert(result.pixels.end(), decoded.pixels.begin(), decoded.pixels.end());
            }
            totalHeight += decoded.height;
            offset = (size_t)end;
            segment++;
        }
        if (totalHeight > 0xffff) { err = "KCBC Deepmap2 height exceeds format limit"; return false; }
        result.height = (uint16_t)totalHeight;
        return true;
    }

    if (srcLen < 28) { err = "Deepmap2 payload is truncated"; return false; }
    uint32_t outerVersion = (uint32_t)src[0] | ((uint32_t)src[1]<<8) | ((uint32_t)src[2]<<16) | ((uint32_t)src[3]<<24);
    // outerEncoding at [4:8] is only used here for the error
    // message on an unsupported method -- not otherwise used.
    uint64_t outerLength = 0;
    for (int i = 0; i < 8; i++) outerLength |= (uint64_t)src[8 + i] << (8 * i);
    // CoreUI accepts container versions 0 and 1.
    if (outerVersion > 1) { err = "unsupported Deepmap2 container version"; return false; }
    if (outerLength > (uint64_t)(srcLen - 16)) { err = "Deepmap2 container length exceeds payload"; return false; }
    size_t containerEnd = 16 + (size_t)outerLength;
    if (memcmp(src + 16, "dmp2", 4) != 0) { err = "invalid Deepmap2 magic"; return false; }

    uint8_t method = src[20];
    uint8_t blobVersion = src[21];
    result.components = src[23];
    result.wide = false;
    if (src[23] == 18 || src[23] == 20) { // wide gray+alpha, wide RGBA
        if (method == 4) { err = "dmp2 wide pixel format: no palette method"; return false; }
        result.components = src[23] == 18 ? 2 : 4;
        result.wide = true;
    }
    // Raw (1) has a 12-byte blob header; the others have at least 16.
    if (containerEnd < (method == 1 ? 28u : 32u)) { err = "Deepmap2 payload is truncated"; return false; }
    result.width = (uint16_t)(src[24] | (src[25] << 8));
    result.height = (uint16_t)(src[26] | (src[27] << 8));
    if (blobVersion != 1) { err = "unsupported dmp2 blob version"; return false; }
    if (result.width == 0 || result.height == 0 || result.components == 0) {
        err = "invalid dmp2 geometry"; return false;
    }
    uint32_t descriptor = (uint32_t)src[28] | ((uint32_t)src[29]<<8) | ((uint32_t)src[30]<<16) | ((uint32_t)src[31]<<24);
    const uint8_t* payload = src + 32;
    size_t payloadLen = containerEnd - 32;

    if (method == 1) { // Raw: pixels follow the 12-byte blob header
        const size_t need = (size_t)result.width * result.height * result.components * (result.wide ? 2 : 1);
        if (containerEnd - 28 < need) { err = "dmp2 raw data truncated"; return false; }
        result.pixels.assign(src + 28, src + 28 + need);
        if (result.wide) halfsToU16(result.pixels);
        return true;
    }

    if (method == 2 || method == 3) { // Default or Lossless
        bool isDefault = (method == 2);
        size_t rowBytes = (size_t)result.width * result.components * (result.wide ? 2 : 1);
        const uint8_t* remaining = payload;
        size_t remainingLen = payloadLen;
        uint32_t compressedBytes = descriptor;
        uint64_t totalRows = 0;
        int segment = 0;
        result.pixels.clear();
        for (;; segment++) {
            if ((size_t)compressedBytes > remainingLen) { err = "dmp2 segment needs more bytes than available"; return false; }
            std::vector<uint8_t> decoded;
            size_t maxOut = (size_t)result.height * (rowBytes + (size_t)result.width * 4 + 1) + 16;
            if (!decodeSegment(remaining, compressedBytes, maxOut, decoded, err)) {
                err = "dmp2 segment " + std::to_string(segment) + ": " + err;
                return false;
            }
            if (isDefault) {
                int rows = 0;
                if (!deepmap2DefaultRowCount(decoded.size(), result.width, result.components, rows, err)) return false;
                if (segment == 0 && rows != result.height) { err = "dmp2 first segment row count mismatch"; return false; }
                std::vector<uint8_t> pixels;
                if (!decodeDeepmap2DefaultPixels(decoded, result.width, rows, result.components, pixels, err, result.wide)) return false;
                result.pixels.insert(result.pixels.end(), pixels.begin(), pixels.end());
                totalRows += (uint64_t)rows;
            } else {
                if (decoded.size() % rowBytes != 0) { err = "dmp2 lossless segment: partial row"; return false; }
                size_t rows = decoded.size() / rowBytes;
                if (segment == 0 && rows != result.height) { err = "dmp2 first lossless segment row count mismatch"; return false; }
                result.pixels.insert(result.pixels.end(), decoded.begin(), decoded.end());
                totalRows += (uint64_t)rows;
            }
            remaining += compressedBytes;
            remainingLen -= compressedBytes;
            if (remainingLen == 0) break;
            if (remainingLen < 4) { err = "dmp2 segment length field truncated"; return false; }
            compressedBytes = (uint32_t)remaining[0] | ((uint32_t)remaining[1]<<8) | ((uint32_t)remaining[2]<<16) | ((uint32_t)remaining[3]<<24);
            remaining += 4;
            remainingLen -= 4;
        }
        if (totalRows > 0xffff) { err = "dmp2 height exceeds format limit"; return false; }
        result.height = (uint16_t)totalRows;
        if (!isDefault && result.wide) halfsToU16(result.pixels);
        return true;
    }

    if (method == 4) { // Palette
        // Entries are always 4 bytes. With 4 palette components a tile holds
        // only indices; with 3 it holds an alpha plane, then indices.
        const size_t paletteCount = descriptor & 0xffff;
        const uint32_t paletteComponents = descriptor >> 16;
        if (paletteCount == 0 || paletteCount > 256) { err = "invalid dmp2 palette size"; return false; }
        if (result.components != 4 || (paletteComponents != 3 && paletteComponents != 4)) { err = "dmp2 palette component count mismatch"; return false; }
        const size_t paletteBytes = paletteCount * 4;
        if (paletteBytes > payloadLen) { err = "dmp2 palette header truncated"; return false; }
        const uint8_t* palette = payload;
        const uint8_t* remaining = payload + paletteBytes;
        size_t remainingLen = payloadLen - paletteBytes;
        const size_t planes = paletteComponents == 3 ? 2 : 1;
        const size_t maxOut = (size_t)result.width * result.height * planes; // header height = rows per segment
        uint64_t totalRows = 0;
        result.pixels.clear();
        do {
            if (remainingLen < 4) { err = "dmp2 segment length field truncated"; return false; }
            const uint32_t encodedBytes = (uint32_t)remaining[0] | ((uint32_t)remaining[1]<<8) |
                                          ((uint32_t)remaining[2]<<16) | ((uint32_t)remaining[3]<<24);
            remaining += 4;
            remainingLen -= 4;
            if (encodedBytes == 0 || encodedBytes > remainingLen) { err = "dmp2 palette index stream truncated"; return false; }
            std::vector<uint8_t> decoded;
            if (!decodeSegment(remaining, encodedBytes, maxOut, decoded, err)) return false;
            if (decoded.empty() || decoded.size() % (result.width * planes) != 0) { err = "dmp2 palette index count mismatch"; return false; }
            const size_t count = decoded.size() / planes;
            const uint8_t* indices = decoded.data() + (planes == 2 ? count : 0);
            const size_t at = result.pixels.size();
            result.pixels.resize(at + count * 4);
            for (size_t i = 0; i < count; i++) {
                if (indices[i] >= paletteCount) { err = "dmp2 palette index out of range"; return false; }
                memcpy(&result.pixels[at + i * 4], palette + (size_t)indices[i] * 4, 4);
                if (planes == 2) result.pixels[at + i * 4 + 3] = decoded[i];
            }
            totalRows += count / result.width;
            remaining += encodedBytes;
            remainingLen -= encodedBytes;
        } while (remainingLen != 0);
        if (totalRows > 0xffff) { err = "dmp2 height exceeds format limit"; return false; }
        result.height = (uint16_t)totalRows;
        return true;
    }

    err = "unsupported dmp2 encoding method";
    return false;
}

// ---------- legacy deepmap ("dmap", compressionType 10) --------------------
// Follows vImage (vImageDeepmapDecode): the raw, default, lossless and
// palette methods, with 256x256 tiles.
static uint32_t dmapLe32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// One container (16-byte header + "dmap" blob) covering width x height.
static bool decodeDmap(const uint8_t* src, size_t len, uint32_t width, uint32_t height,
                       DeepMap2Bitmap& out, std::string& err) {
    if (len < 24 || memcmp(src + 16, "dmap", 4) != 0) { err = "invalid dmap container"; return false; }
    if (dmapLe32(src + 8) > len - 16) { err = "dmap container truncated"; return false; }
    len = 16 + (size_t)dmapLe32(src + 8);

    const uint8_t method = src[20], format = src[23];
    if (format != 2 && format != 4) { err = "unsupported dmap pixel format " + std::to_string(format); return false; }
    const size_t comps = format;
    out.width = (uint16_t)width; out.height = (uint16_t)height; out.components = format;
    out.pixels.assign((size_t)width * height * comps, 0);

    if (method == 1) { // raw pixels follow the 8-byte dmap header
        if (len - 24 < out.pixels.size()) { err = "dmap raw data truncated"; return false; }
        memcpy(out.pixels.data(), src + 24, out.pixels.size());
        return true;
    }
    if (method < 1 || method > 4) { err = "unsupported dmap method " + std::to_string(method); return false; }
    if (len < 28) { err = "dmap container truncated"; return false; }

    size_t pos = 28;
    uint32_t segLen = dmapLe32(src + 24);
    const uint8_t* palette = nullptr;
    size_t paletteCount = 0;
    if (method == 4) { // palette: u32 count, 4-byte entries, then the tiles
        paletteCount = segLen;
        if (comps != 4 || paletteCount == 0 || paletteCount > 256 || paletteCount * 4 + 4 > len - pos) {
            err = "invalid dmap palette"; return false;
        }
        palette = src + pos;
        pos += paletteCount * 4;
        segLen = dmapLe32(src + pos);
        pos += 4;
    }

    // Pixels are stored as 256x256 tiles, one compressed segment per tile.
    bool first = true;
    for (uint32_t y = 0; y < height; y += 256) {
        const uint32_t th = height - y < 256 ? height - y : 256;
        for (uint32_t x = 0; x < width; x += 256) {
            const uint32_t tw = width - x < 256 ? width - x : 256;
            const size_t count = (size_t)tw * th;
            if (!first) {
                if (len - pos < 4) { err = "dmap segment length truncated"; return false; }
                segLen = dmapLe32(src + pos);
                pos += 4;
            }
            first = false;
            if (segLen == 0 || segLen > len - pos) { err = "dmap segment truncated"; return false; }

            size_t need = count * comps;                                       // method 3
            if (method == 2) need = count + th + 2 * (comps - 1) * count;      // alpha, predictors, planes
            if (method == 4) need = count * 2;                                 // alpha, indices

            std::vector<uint8_t> seg, tile;
            if (!decodeSegment(src + pos, segLen, need + 16, seg, err)) return false;
            pos += segLen;
            if (seg.size() < need || seg.size() >= need + 16) { err = "dmap tile size mismatch"; return false; }

            if (method == 2) {
                if (!decodeDeepmap2DefaultPixels(seg, (int)tw, (int)th, (int)comps, tile, err)) return false;
            } else if (method == 3) {
                tile.swap(seg);
            } else {
                tile.resize(count * 4);
                for (size_t i = 0; i < count; i++) {
                    const uint8_t index = seg[count + i];
                    if (index >= paletteCount) { err = "dmap palette index out of range"; return false; }
                    memcpy(&tile[i * 4], palette + (size_t)index * 4, 3);
                    tile[i * 4 + 3] = seg[i];
                }
            }
            for (uint32_t row = 0; row < th; row++)
                memcpy(&out.pixels[((size_t)(y + row) * width + x) * comps],
                       &tile[(size_t)row * tw * comps], (size_t)tw * comps);
        }
    }
    return true;
}

bool deepmapDecode(const uint8_t* src, size_t srcLen, uint32_t width, uint32_t height,
                   DeepMap2Bitmap& result, std::string& err) {
    if (width == 0 || height == 0 || width > 0xffff || height > 0xffff) { err = "bad dmap geometry"; return false; }
    if (srcLen < 4 || memcmp(src, "KCBC", 4) != 0) return decodeDmap(src, srcLen, width, height, result, err);

    DeepMap2Bitmap all;
    uint32_t rows = 0;
    for (size_t off = 0; rows < height; ) {
        if (srcLen - off < 20 || memcmp(src + off, "KCBC", 4) != 0) { err = "bad KCBC dmap header"; return false; }
        const uint32_t chunkRows = dmapLe32(src + off + 12), bytes = dmapLe32(src + off + 16);
        off += 20;
        if (chunkRows == 0 || chunkRows > height - rows || bytes > srcLen - off) { err = "bad KCBC dmap chunk"; return false; }
        DeepMap2Bitmap part;
        if (!decodeDmap(src + off, bytes, width, chunkRows, part, err)) return false;
        if (rows == 0) all = part;
        else {
            if (part.components != all.components) { err = "dmap chunk format mismatch"; return false; }
            all.pixels.insert(all.pixels.end(), part.pixels.begin(), part.pixels.end());
        }
        rows += chunkRows;
        off += bytes;
    }
    all.height = (uint16_t)height;
    result = all;
    return true;
}
