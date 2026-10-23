/* XPRESS Huffman compression through ntdll (Windows 8+): scriptsync.c and sharedfiles.c. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdlib.h>
#include "xpress.h"

typedef LONG (NTAPI *RtlWsFn)(USHORT, PULONG, PULONG);
typedef LONG (NTAPI *RtlCompFn)(USHORT, PUCHAR, ULONG, PUCHAR, ULONG, ULONG, PULONG, PVOID);
typedef LONG (NTAPI *RtlDecompFn)(USHORT, PUCHAR, ULONG, PUCHAR, ULONG, PULONG, PVOID);
#define XPRESS_HUFF 4

uint8_t *xpress_pack(const uint8_t *src, uint32_t n, uint32_t *packed)
{
    HMODULE nt = GetModuleHandleA("ntdll.dll");
    RtlWsFn ws = (RtlWsFn)GetProcAddress(nt, "RtlGetCompressionWorkSpaceSize");
    RtlCompFn comp = (RtlCompFn)GetProcAddress(nt, "RtlCompressBuffer");
    ULONG wsz = 0, fwsz = 0, out = 0;
    uint8_t *dst, *work;
    if (!ws || !comp || ws(XPRESS_HUFF, &wsz, &fwsz)) return NULL;
    dst = (uint8_t *)malloc(n + n / 8 + 4096);
    work = (uint8_t *)malloc(wsz);
    if (dst && work && !comp(XPRESS_HUFF, (PUCHAR)src, n, dst, n + n / 8 + 4096, 4096, &out, work) && out < n) {
        free(work);
        *packed = out;
        return dst;
    }
    free(dst); free(work);
    return NULL;
}

uint8_t *xpress_unpack(const uint8_t *src, uint32_t packed, uint32_t n)
{
    HMODULE nt = GetModuleHandleA("ntdll.dll");
    RtlWsFn ws = (RtlWsFn)GetProcAddress(nt, "RtlGetCompressionWorkSpaceSize");
    RtlDecompFn dec = (RtlDecompFn)GetProcAddress(nt, "RtlDecompressBufferEx");
    ULONG wsz = 0, fwsz = 0, out = 0;
    uint8_t *dst, *work;
    /* secnet (DESIGN.md section 21): n comes from the network; the callers check it against their own
     * limits (60 MB / 64 MB / 1 MB), this is the last line: never an allocation past XPRESS_UNPACK_MAX */
    if (n > XPRESS_UNPACK_MAX || !src) return NULL;
    dst = (uint8_t *)malloc(n ? n : 1);
    if (!dst || !ws || !dec || ws(XPRESS_HUFF, &wsz, &fwsz)) { free(dst); return NULL; }
    work = (uint8_t *)malloc(wsz ? wsz : 1);
    if (!work || dec(XPRESS_HUFF, dst, n, (PUCHAR)src, packed, &out, work) || out != n) { free(dst); dst = NULL; }
    free(work);
    return dst;
}
