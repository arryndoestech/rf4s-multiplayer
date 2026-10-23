/* xpress.c - XPRESS Huffman (ntdll, Windows 8+): malloc'd results; NULL when the data does not
 * shrink (pack) or is damaged (unpack: n = the unpacked size). */
#pragma once
#include <stdint.h>

uint8_t *xpress_pack(const uint8_t *src, uint32_t n, uint32_t *packed);
#define XPRESS_UNPACK_MAX (64u << 20)   /* the largest n xpress_unpack allocates (secnet) */
uint8_t *xpress_unpack(const uint8_t *src, uint32_t packed, uint32_t n);
