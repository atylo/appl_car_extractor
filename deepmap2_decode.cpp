// deepmap2_decode.cpp
//
// Port of carfile-go's codec/deepmap2 package (github.com/devcxm/carfile-go,
// MIT license) to C++. Translated as literally as possible from the real Go
// source rather than reimplemented from a description, specifically to
// avoid the kind of "prose interpretation" bugs that bit us twice already
// this session (KCBC chunk counting, InternalReference). Where the Go code
// explicitly widens to int32 before truncating back to int16, this port
// does the same -- Go guarantees wraparound on signed overflow, C++ does
// not (it's undefined behavior), so preserving that widen-then-truncate
// pattern exactly is what keeps the arithmetic well-defined here too.

#include "deepmap2_decode.h"
#include <cstring>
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

// LZFSE decode with generous headroom (we don't know the true decompressed
// size ahead of time here, same situation as the CAR-level LZFSE handling).
bool lzfseDecode(const uint8_t* src, size_t srcLen, std::vector<uint8_t>& out, std::string& err) {
    size_t headroom = srcLen * 8 + (1u << 20); // generous: 8x expansion + 1MB slack
    out.assign(headroom, 0);
    size_t got = lzfse_decode_buffer(out.data(), headroom, src, srcLen, nullptr);
    if (got == 0) { err = "lzfse decode failed"; return false; }
    out.resize(got);
    return true;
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
                                  std::vector<uint8_t>& pixelsOut, std::string& err) {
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
    pixelsOut.assign(pixelCount * components, 0);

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
        for (int column = 0; column < width; column++) {
            int source = column * 3;
            size_t dest = ((size_t)row * width + column) * components;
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

    if (srcLen < 32) { err = "Deepmap2 payload is truncated"; return false; }
    uint32_t outerVersion = (uint32_t)src[0] | ((uint32_t)src[1]<<8) | ((uint32_t)src[2]<<16) | ((uint32_t)src[3]<<24);
    // outerEncoding at [4:8] is read by the Go code only for the error
    // message on an unsupported method -- not otherwise used.
    uint64_t outerLength = 0;
    for (int i = 0; i < 8; i++) outerLength |= (uint64_t)src[8 + i] << (8 * i);
    if (outerVersion != 1) { err = "unsupported Deepmap2 container version"; return false; }
    if (outerLength > (uint64_t)(srcLen - 16)) { err = "Deepmap2 container length exceeds payload"; return false; }
    size_t containerEnd = 16 + (size_t)outerLength;
    if (memcmp(src + 16, "dmp2", 4) != 0) { err = "invalid Deepmap2 magic"; return false; }

    uint8_t method = src[20];
    uint8_t blobVersion = src[21];
    result.components = src[23];
    result.width = (uint16_t)(src[24] | (src[25] << 8));
    result.height = (uint16_t)(src[26] | (src[27] << 8));
    if (blobVersion != 1) { err = "unsupported dmp2 blob version"; return false; }
    if (result.width == 0 || result.height == 0 || result.components == 0) {
        err = "invalid dmp2 geometry"; return false;
    }
    uint32_t descriptor = (uint32_t)src[28] | ((uint32_t)src[29]<<8) | ((uint32_t)src[30]<<16) | ((uint32_t)src[31]<<24);
    const uint8_t* payload = src + 32;
    size_t payloadLen = containerEnd - 32;

    if (method == 2 || method == 3) { // Default or Lossless
        bool isDefault = (method == 2);
        size_t rowBytes = (size_t)result.width * result.components;
        const uint8_t* remaining = payload;
        size_t remainingLen = payloadLen;
        uint32_t compressedBytes = descriptor;
        uint64_t totalRows = 0;
        int segment = 0;
        result.pixels.clear();
        for (;; segment++) {
            if ((size_t)compressedBytes > remainingLen) { err = "dmp2 segment needs more bytes than available"; return false; }
            std::vector<uint8_t> decoded;
            if (!lzfseDecode(remaining, compressedBytes, decoded, err)) {
                err = "dmp2 segment " + std::to_string(segment) + ": " + err;
                return false;
            }
            if (isDefault) {
                int rows = 0;
                if (!deepmap2DefaultRowCount(decoded.size(), result.width, result.components, rows, err)) return false;
                if (segment == 0 && rows != result.height) { err = "dmp2 first segment row count mismatch"; return false; }
                std::vector<uint8_t> pixels;
                if (!decodeDeepmap2DefaultPixels(decoded, result.width, rows, result.components, pixels, err)) return false;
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
        return true;
    }

    if (method == 4) { // Palette
        int paletteCount = (int)(descriptor & 0xffff);
        int paletteComponents = (int)(descriptor >> 16);
        if (paletteCount == 0 || paletteCount > 256) { err = "invalid dmp2 palette size"; return false; }
        if (paletteComponents != result.components) { err = "dmp2 palette component count mismatch"; return false; }
        size_t paletteBytes = (size_t)paletteCount * paletteComponents;
        if (paletteBytes + 4 > payloadLen) { err = "dmp2 palette header truncated"; return false; }
        uint32_t encodedBytes = (uint32_t)payload[paletteBytes] | ((uint32_t)payload[paletteBytes+1]<<8) |
                                 ((uint32_t)payload[paletteBytes+2]<<16) | ((uint32_t)payload[paletteBytes+3]<<24);
        size_t encodedStart = paletteBytes + 4;
        uint64_t encodedEnd = (uint64_t)encodedStart + encodedBytes;
        if (encodedEnd > payloadLen) { err = "dmp2 palette index stream truncated"; return false; }
        size_t indexCount = (size_t)result.width * result.height;
        const uint8_t* encodedIndices = payload + encodedStart;
        size_t encodedIndicesLen = (size_t)(encodedEnd - encodedStart);

        std::vector<uint8_t> indices;
        if (encodedIndicesLen >= 4 &&
            (memcmp(encodedIndices, "bvx2", 4) == 0 || memcmp(encodedIndices, "bvx-", 4) == 0 || memcmp(encodedIndices, "bvxn", 4) == 0)) {
            if (!lzfseDecode(encodedIndices, encodedIndicesLen, indices, err)) return false;
            if (indices.size() != indexCount) { err = "dmp2 palette index count mismatch"; return false; }
        } else {
            indices.assign(indexCount, 0);
            size_t got = car_lzvn_decode_buffer(indices.data(), indexCount, encodedIndices, encodedIndicesLen);
            if (got != indexCount) { err = "dmp2 palette lzvn index decode failed"; return false; }
        }

        result.pixels.assign(indexCount * paletteComponents, 0);
        const uint8_t* palette = payload;
        for (size_t i = 0; i < indices.size(); i++) {
            if (indices[i] >= paletteCount) { err = "dmp2 palette index out of range"; return false; }
            memcpy(&result.pixels[i * paletteComponents], &palette[(size_t)indices[i] * paletteComponents], paletteComponents);
        }
        return true;
    }

    err = "unsupported dmp2 encoding method";
    return false;
}
