#ifndef CAR_ZIP_DECODE_BUFFER_H
#define CAR_ZIP_DECODE_BUFFER_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

size_t car_zip_decode_buffer(unsigned char *dst, size_t dst_size,
                              const unsigned char *src, size_t src_size);

// Diagnostic variant: also reports the real tinfl_status from each attempt
// (zlib-wrapped, then raw DEFLATE fallback) via status_zlib/status_raw.
size_t car_zip_decode_buffer_diag(unsigned char *dst, size_t dst_size,
                                   const unsigned char *src, size_t src_size,
                                   int *status_zlib, int *status_raw);

#ifdef __cplusplus
}
#endif

#endif
