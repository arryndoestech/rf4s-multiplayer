/* report_core.h - the pure parts of the crash report and the bug report (crashdump.c, bugreport.c;
 * DESIGN.md section 16b), kept here so tests/report_test.c can check them without the game.
 * Header-only and without the heap: the crash writer uses these inside a crashing process. */
#pragma once
#include <stdint.h>
#include <string.h>
#include <stdio.h>

/* A readable name for an exception code ("" when unknown). */
static const char *rc_exception_name(uint32_t code)
{
    switch (code) {
    case 0xC0000005u: return "access violation";
    case 0xC0000006u: return "in-page error";
    case 0xC000001Du: return "illegal instruction";
    case 0xC0000025u: return "non-continuable exception";
    case 0xC000008Cu: return "array bounds exceeded";
    case 0xC000008Du: return "float denormal operand";
    case 0xC000008Eu: return "float divide by zero";
    case 0xC0000090u: return "float invalid operation";
    case 0xC0000094u: return "integer divide by zero";
    case 0xC0000095u: return "integer overflow";
    case 0xC0000096u: return "privileged instruction";
    case 0xC00000FDu: return "stack overflow";
    case 0xC0000374u: return "heap corruption";
    case 0xC0000409u: return "stack buffer overrun / fast fail";
    case 0xC0000417u: return "invalid CRT parameter";
    case 0x80000003u: return "breakpoint";
    case 0x80000004u: return "single step";
    case 0xE06D7363u: return "C++ exception";
    case 0x40010005u: return "Ctrl+C";
    default: return "";
    }
}

/* What an access violation tried: ExceptionInformation[0] 0 read, 1 write, 8 execute (DEP). */
static const char *rc_access_kind(uint64_t info0)
{
    return info0 == 0 ? "read" : info0 == 1 ? "write" : info0 == 8 ? "execute" : "access";
}

/* Exit codes that mean the process died of an exception (NTSTATUS error/warning or a C++ throw),
 * for the launcher's watch: a normal quit is 0, Task Manager 1, a logoff / console close 0xC000013A. */
static int rc_exit_is_crash(uint32_t code)
{
    if (code == 0xC000013Au) return 0;   /* STATUS_CONTROL_C_EXIT */
    return code >= 0xC0000000u || code == 0x80000003u || code == 0xE06D7363u;
}

/* Offset in buf where its last `lines` lines begin (a line ends at '\n'; a final unterminated line
 * counts). Returns 0 when buf has no more than that. */
static int rc_tail_start(const char *buf, int len, int lines)
{
    int i = len, seen = 0;
    if (len > 0 && buf[len - 1] == '\n') i--;   /* the last line's own terminator */
    while (i > 0) {
        if (buf[i - 1] == '\n' && ++seen == lines) return i;
        i--;
    }
    return 0;
}

/* "20261022_153045" from a local time. */
static void rc_stamp(char *out, int n, int y, int mo, int d, int h, int mi, int s)
{
    snprintf(out, (size_t)n, "%04d%02d%02d_%02d%02d%02d", y, mo, d, h, mi, s);
}

static void rc_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFF); p[1] = (uint8_t)((v >> 8) & 0xFF); p[2] = (uint8_t)((v >> 16) & 0xFF); p[3] = (uint8_t)(v >> 24);
}

/* A 24-bit bottom-up BMP header for w x h pixels; returns the bytes per row (padded to 4), which is
 * also what glReadPixels(GL_BGR) writes with GL_PACK_ALIGNMENT 4. */
static int rc_bmp_header(uint8_t out[54], int w, int h)
{
    int row = (w * 3 + 3) & ~3;
    uint32_t img = (uint32_t)row * (uint32_t)h, file = 54 + img;
    memset(out, 0, 54);
    out[0] = 'B'; out[1] = 'M';
    rc_le32(out + 2, file);
    rc_le32(out + 10, 54u);          /* pixel data offset */
    rc_le32(out + 14, 40u);          /* BITMAPINFOHEADER */
    rc_le32(out + 18, (uint32_t)w);
    rc_le32(out + 22, (uint32_t)h);  /* positive: bottom-up, as OpenGL reads */
    out[26] = 1;                     /* planes */
    out[28] = 24;                    /* bits per pixel */
    rc_le32(out + 34, img);
    rc_le32(out + 38, 2835u);        /* 72 dpi */
    rc_le32(out + 42, 2835u);
    return row;
}

/* rf4mp.ini for the report, with the value of any key that looks like a secret (password, secret,
 * token, passphrase) replaced by "<removed>". Nothing of that kind is expected; guest_id stays, it
 * names the player. Returns the length written (out always NUL-terminated). */
static int rc_ini_sanitize(const char *in, int len, char *out, int cap)
{
    int i = 0, o = 0;
    if (cap <= 0) return 0;
    while (i < len) {
        int s = i, e, eq = -1, k, secret = 0;
        while (i < len && in[i] != '\n') { if (in[i] == '=' && eq < 0) eq = i; i++; }
        e = i < len ? i + 1 : i;   /* through the '\n' */
        if (eq > s) {
            char key[64];
            int kn = 0;
            for (k = s; k < eq && kn < 63; k++) key[kn++] = (char)((in[k] >= 'A' && in[k] <= 'Z') ? in[k] + 32 : in[k]);
            key[kn] = 0;
            secret = strstr(key, "password") || strstr(key, "secret") || strstr(key, "token") || strstr(key, "passphrase");
        }
        if (secret) {
            static const char rm[] = "<removed>";
            int keyLen = eq + 1 - s, tail = (e > 0 && in[e - 1] == '\n') ? ((e - 2 >= s && in[e - 2] == '\r') ? 2 : 1) : 0;
            for (k = 0; k < keyLen && o < cap - 1; k++) out[o++] = in[s + k];
            for (k = 0; rm[k] && o < cap - 1; k++) out[o++] = rm[k];
            for (k = 0; k < tail && o < cap - 1; k++) out[o++] = in[e - tail + k];
        } else
            for (k = s; k < e && o < cap - 1; k++) out[o++] = in[k];
        i = e;
    }
    out[o] = 0;
    return o;
}
