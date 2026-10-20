/* Shared helpers: logging, executable memory near the image, call hooks and byte patches. */
#pragma once
#include <stdint.h>

void     mp_log(const char *fmt, ...);
uint8_t *exec_alloc(int size);   /* executable memory within +-2 GB of RF4S.exe (rel32 reach) */
int      hook_call(uint32_t siteRva, uint32_t expectedRva, void *dest);
int      patch_bytes(uint32_t rva, const uint8_t *expect, const uint8_t *with, int n, const char *what);

/* fixes.c: quality-of-life patches, applied in every mode (also without multiplayer) */
void     fixes_apply(const char *ini);
