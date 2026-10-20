/* Per-slot sidecar file rf4_sNN_mp.sav (see sidecar.c). */
#pragma once
#include <stdint.h>

/* Copies guest `id`'s payload into out (at most max bytes). Returns 1 if found. */
int sidecar_load(const char *path, uint64_t id, uint8_t *out, uint32_t max, uint32_t *len);
/* Writes (or replaces) guest `id`'s record, keeping all other records. Atomic replace. Returns 1 on success. */
int sidecar_store(const char *path, uint64_t id, const uint8_t *payload, uint32_t len);
