// zip_decode_buffer.c
//
// Wraps miniz's low-level tinfl_decompress() (vendored unmodified from
// https://github.com/richgel999/miniz) for CAR's compressionType == zip.
//
// Confirmed via real diagnostic output against actual CAR files: the data
// is wrapped in a full GZIP container (RFC 1952, magic 1F 8B), not a bare
// zlib stream and not raw DEFLATE with no wrapper at all -- three
// genuinely different formats that are easy to conflate. GZIP has its own
// header (minimum 10 bytes, more if optional fields are present) that has
// to be skipped before the raw DEFLATE data starts; tinfl only knows how
// to parse a zlib header or assume no header at all, not a gzip one, so
// neither of those two attempts could ever have worked on this data
// regardless of how correct the rest of the pipeline was.

#include <string.h>
#include "miniz_tinfl.h"

static size_t try_decode(unsigned char *dst, size_t dst_size,
                          const unsigned char *src, size_t src_size,
                          int extra_flags, int *out_status) {
    tinfl_decompressor decomp;
    tinfl_init(&decomp);
    size_t in_size = src_size;
    size_t out_size = dst_size;
    tinfl_status status = tinfl_decompress(&decomp, src, &in_size, dst, dst, &out_size,
                                            (mz_uint32)(extra_flags | TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF));
    if (out_status) *out_status = (int)status;
    if (status == TINFL_STATUS_DONE) return out_size;
    return 0;
}

// Returns the byte offset where the raw DEFLATE stream starts, i.e. the
// size of the GZIP header itself (RFC 1952), or 0 if src doesn't look like
// gzip at all (no 1F 8B magic).
static size_t gzip_header_size(const unsigned char *src, size_t src_size) {
    if (src_size < 10 || src[0] != 0x1f || src[1] != 0x8b || src[2] != 0x08) return 0;
    unsigned char flg = src[3];
    size_t pos = 10;
    if (flg & 0x04) { // FEXTRA
        if (pos + 2 > src_size) return 0;
        size_t xlen = (size_t)src[pos] | ((size_t)src[pos + 1] << 8);
        pos += 2 + xlen;
    }
    if (flg & 0x08) { // FNAME (null-terminated)
        while (pos < src_size && src[pos] != 0) pos++;
        pos++; // skip the null terminator
    }
    if (flg & 0x10) { // FCOMMENT (null-terminated)
        while (pos < src_size && src[pos] != 0) pos++;
        pos++;
    }
    if (flg & 0x02) { // FHCRC
        pos += 2;
    }
    if (pos > src_size) return 0;
    return pos;
}

// Tries GZIP first (the format actually observed in real CAR files), then
// falls back to zlib-wrapped, then bare raw DEFLATE, for robustness across
// catalogs that might do it differently. status_zlib/status_raw report the
// real tinfl_status from the zlib/raw attempts specifically (999 = "not
// attempted"). See miniz_tinfl.h for status enum values: 0 = DONE, negative
// = real errors (-1 FAILED, -2 ADLER32_MISMATCH, -3 BAD_PARAM,
// -4 CANNOT_MAKE_PROGRESS).
size_t car_zip_decode_buffer_diag(unsigned char *dst, size_t dst_size,
                                   const unsigned char *src, size_t src_size,
                                   int *status_zlib, int *status_raw) {
    if (status_zlib) *status_zlib = 999;
    if (status_raw) *status_raw = 999;

    size_t gzHdrLen = gzip_header_size(src, src_size);
    if (gzHdrLen > 0 && gzHdrLen < src_size) {
        int s;
        size_t got = try_decode(dst, dst_size, src + gzHdrLen, src_size - gzHdrLen, 0, &s);
        if (got > 0) return got;
        // fall through to other attempts if gzip-stripped raw decode somehow failed
    }

    int s1 = 999, s2 = 999;
    size_t got = try_decode(dst, dst_size, src, src_size, TINFL_FLAG_PARSE_ZLIB_HEADER, &s1);
    if (status_zlib) *status_zlib = s1;
    if (got > 0) { if (status_raw) *status_raw = 999; return got; }

    got = try_decode(dst, dst_size, src, src_size, 0, &s2);
    if (status_raw) *status_raw = s2;
    return got;
}

size_t car_zip_decode_buffer(unsigned char *dst, size_t dst_size,
                              const unsigned char *src, size_t src_size) {
    int s1, s2;
    return car_zip_decode_buffer_diag(dst, dst_size, src, src_size, &s1, &s2);
}
