#ifndef DEEPMAP2_DECODE_H
#define DEEPMAP2_DECODE_H

#include <cstdint>
#include <vector>
#include <string>

// Decoded, tightly packed pixel buffer. components is normally 4 (in B,G,R,A
// byte order per pixel -- the same convention already confirmed for this
// tool's "ARGB"-tagged uncompressed/LZFSE/LZVN pixel data) or 2 (gray, alpha).
struct DeepMap2Bitmap {
    uint16_t width = 0;
    uint16_t height = 0;
    uint8_t components = 0;
    // Pixel format 20 (RGBW): 4 little-endian u16 per pixel, R,G,B,A,
    // premultiplied, 0..65535. Otherwise 1 byte per component.
    bool wide = false;
    std::vector<uint8_t> pixels;
};

// Decodes the data found after a CELM wrapper for compressionType ==
// DeepMap2 (11). Returns false and sets err on any failure.
bool deepmap2Decode(const uint8_t* src, size_t srcLen, DeepMap2Bitmap& result, std::string& err);

// Same for compressionType == DeepMapLZFSE (10). width and height come from
// the csiheader, because the dmap blob does not carry them.
bool deepmapDecode(const uint8_t* src, size_t srcLen, uint32_t width, uint32_t height,
                   DeepMap2Bitmap& result, std::string& err);

#endif
