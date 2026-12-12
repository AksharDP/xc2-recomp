// A zlib stream (RFC 1950 around RFC 1951 deflate) decoded on the host (zinflate.c), for the files the port writes
// itself: the help pages prompts_keys.c draws again from the setup's. Any thread; no state.
#pragma once
#include <stddef.h>
#include <stdint.h>

// The n bytes of the zlib stream src decoded into out, which holds exactly cap bytes (the size the stream must give).
// 1 when the stream is whole, gives exactly cap bytes and its Adler-32 matches; 0 otherwise.
int zinflate(const uint8_t *src, size_t n, uint8_t *out, size_t cap);
