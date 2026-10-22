/* zipwrite.c - a small .zip writer for the bug report (bugreport.c, DESIGN.md section 16b).
 *
 * Windows has no zip API for C without the shell, so the mod writes the format itself: one local
 * header + data per file, then the central directory and the end record (PKWARE APPNOTE 4.3; no
 * zip64, so each file and the whole archive stay under 4 GB). Data is deflated (RFC 1951) in one
 * block with the fixed Huffman codes and greedy LZ77 matches (32 KB window, hash chains), or stored
 * when that does not make it smaller. Every unzip tool (Explorer, 7-Zip, macOS Archive Utility,
 * Python's zipfile) reads it. Names are plain ASCII with '/' separators. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ZIP_MAX_ENTRIES 512

typedef struct {
    char     name[96];
    uint32_t crc, csize, usize, offset;
    uint16_t method, dosTime, dosDate;
} ZipEntry;

typedef struct {
    FILE    *f;
    uint32_t at;                       /* bytes written so far */
    int      count, failed;
    ZipEntry e[ZIP_MAX_ENTRIES];
} ZipWriter;

uint32_t zip_crc32(uint32_t crc, const void *p, size_t n);   /* start with 0 */

/* Deflate n bytes into out (cap bytes). Returns the compressed size, 0 when it does not fit.
 * zip_deflate_bound(n) bytes always fit. */
size_t zip_deflate(const uint8_t *in, size_t n, uint8_t *out, size_t cap);
size_t zip_deflate_bound(size_t n);

/* DOS date/time fields from a local calendar time (year 1980..2107). */
void zip_dos_time(int year, int month, int day, int hour, int minute, int second, uint16_t *dosTime, uint16_t *dosDate);

int  zip_open(ZipWriter *z, const char *path);   /* 0 = could not create the file */
/* Adds one file. compress: 1 = deflate when it helps, 0 = store. Returns 0 on a write error or a full
 * directory (the archive is then marked failed). */
int  zip_add(ZipWriter *z, const char *name, const void *data, size_t len, int compress, uint16_t dosTime, uint16_t dosDate);
int  zip_close(ZipWriter *z);                    /* writes the directory; 1 = the archive is complete */

#ifdef __cplusplus
}
#endif
