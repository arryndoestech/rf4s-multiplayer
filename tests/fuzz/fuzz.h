/* fuzz.h - the offline mutation fuzzer's interface (tests/fuzz/fuzz_engine.c; DESIGN.md section 17,
 * "Fuzz harnesses"). One harness per parser (tests/fuzz/fz_*.c) defines the three functions below; the
 * engine owns main(): it mutates the harness's seeds (bit flips, interesting values, length-field
 * nudges, inserts, deletes, splices, dictionary tokens), runs each input once against a buffer of
 * exactly its size (AddressSanitizer, or a guard page in a build without it), keeps inputs that reach
 * new code (the compiler's /fsanitize-coverage counters, when built with them) and saves the input of
 * any crash, ASan report, failed invariant (fuzz_fail) or hang to tests/fuzz_crashes/.
 *
 * A harness must be deterministic: its result may depend on the input bytes only (reset any module
 * state it touches at the start of fuzz_one), so a saved input reproduces with `fz_x.exe file`. */
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- the harness provides */
const char *fuzz_name(void);                       /* short name: the crash files' prefix */
void        fuzz_init(void);                       /* once: fuzz_seed / fuzz_token / fuzz_set_max */
void        fuzz_one(const uint8_t *data, size_t n);   /* one input (data has exactly n bytes) */

/* ---- the engine provides */
void fuzz_seed(const void *p, size_t n);           /* a valid input to start from (copied) */
void fuzz_token(const void *p, size_t n);          /* a dictionary word the mutator may insert (copied, <= 64 bytes) */
void fuzz_set_max(size_t n);                       /* largest input made (default 4096) */
/* optional: called on every mutated input before it runs (fix a checksum so the parser behind it is
 * reached); n may be changed within cap */
void fuzz_set_fixup(void (*fn)(uint8_t *d, size_t *n, size_t cap));
/* an invariant the harness checks failed: the input is saved and the process exits (code 3) */
void fuzz_fail(const char *fmt, ...);
/* a scratch folder for harnesses that need files (build\fuzz\work\<name>), created on first use */
const char *fuzz_workdir(void);

/* little helpers for harnesses that read the input as a stream of fields */
typedef struct { const uint8_t *p; size_t n, at; } FuzzIn;
static __inline uint32_t fz_u8(FuzzIn *in) { return in->at < in->n ? in->p[in->at++] : 0; }
static __inline uint32_t fz_u16(FuzzIn *in) { uint32_t v = fz_u8(in); return v | fz_u8(in) << 8; }
static __inline uint32_t fz_u32(FuzzIn *in) { uint32_t v = fz_u16(in); return v | fz_u16(in) << 16; }
static __inline size_t   fz_left(const FuzzIn *in) { return in->n - in->at; }
/* the next k bytes (fewer at the end); *got = how many */
static __inline const uint8_t *fz_take(FuzzIn *in, size_t k, size_t *got)
{
    const uint8_t *p = in->p + in->at;
    if (k > in->n - in->at) k = in->n - in->at;
    in->at += k;
    *got = k;
    return p;
}

#ifdef __cplusplus
}
#endif
