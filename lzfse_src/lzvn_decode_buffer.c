// lzvn_decode_buffer.c
//
// Apple's lzfse_internal.h declares a `lzvn_decode_buffer` symbol, but its
// implementation isn't present in the public lzfse repo (LZVN is only
// used internally by LZFSE as a sub-block fallback there). Standalone
// LZVN-compressed CAR renditions (compressionType == 3) are common enough
// in the wild to be worth a real one-shot wrapper, so this provides one --
// named distinctly (car_lzvn_decode_buffer) to avoid colliding with
// Apple's declared-but-unimplemented internal symbol. The calling
// convention below is copied exactly from lzfse_decode_base.c's own
// LZFSE_COMPRESSEDLZVN_BLOCK_MAGIC case: memset state to zero, set
// src/src_end/dst/dst_begin/dst_end, leave d_prev/end_of_stream at 0 for
// a single fresh decode.

#include <string.h>
#include "lzvn_decode_base.h"

size_t car_lzvn_decode_buffer(unsigned char *dst, size_t dst_size,
                               const unsigned char *src, size_t src_size) {
  lzvn_decoder_state state;
  memset(&state, 0x00, sizeof(state));
  state.src = src;
  state.src_end = src + src_size;
  state.dst_begin = dst;
  state.dst = dst;
  state.dst_end = dst + dst_size;

  lzvn_decode(&state);

  return (size_t)(state.dst - dst);
}
