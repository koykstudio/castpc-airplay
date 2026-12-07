#ifndef CASTPC_SPS_FIXUP_H
#define CASTPC_SPS_FIXUP_H
#include <stddef.h>
#include <stdint.h>
size_t sps_fixup(const uint8_t *nal, size_t n, uint8_t *out, size_t cap);
#endif
