/* savepack.h - the host's save folder as one message (M_SAVES), and slot-file stamps for quick join.
 * Game-independent (plain Win32 files): mp.c and tests/bot_host.c use it. See DESIGN.md section 3.
 *
 * Pack: [u8 type][u32 count] count x {char name[48]; u32 size; u64 mtime}, then the files' data in
 * the same order. mtime is the file's last-write FILETIME on the host; the guest writes it back onto
 * its copy, so the copy's stamp (size + last write) equals the host's file stamp until the host saves. */
#pragma once
#include <stdint.h>

#define SAVEPACK_NAME   48
#define SAVEPACK_ENTRY  (SAVEPACK_NAME + 4 + 8)
#define SAVEPACK_MAX    (16 << 20)

typedef void (*savepack_log_fn)(const char *fmt, ...);

/* Every rf4_*.sav in folder (slot files, rf4_sys.sav, sidecars). Returns a malloc'd message whose
 * first byte is `type`, or NULL (no files, too big, out of memory). */
uint8_t *savepack_build(const char *folder, uint8_t type, int *outLen, savepack_log_fn log);

/* Deletes the rf4_*.sav in folder and writes the pack's files there, each with the host's last-write
 * time. Returns the number of files written, or -1 for a malformed pack. */
int savepack_write(const char *folder, const uint8_t *buf, int len, savepack_log_fn log);

/* Stamp of slot file fileNo (1..40: rf4_sNN.sav) in folder. Returns 0 if the file does not exist. */
int savepack_stamp(const char *folder, int fileNo, uint32_t *size, uint64_t *mtime);
