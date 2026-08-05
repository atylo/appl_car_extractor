#ifndef CAR_LZVN_DECODE_BUFFER_H
#define CAR_LZVN_DECODE_BUFFER_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

size_t car_lzvn_decode_buffer(unsigned char *dst, size_t dst_size,
                               const unsigned char *src, size_t src_size);

#ifdef __cplusplus
}
#endif

#endif
