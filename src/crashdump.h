/* crashdump.c - crash reports (DESIGN.md section 16b).
 *
 * An unhandled exception anywhere in RF4S.exe (the game, the mod, a driver) writes
 * <game>\rf4mp\crashes\crash_<role>_<time>.txt: the exception as RF4S.exe+RVA / rf4mpdriver.dll+RVA,
 * the registers, a stack walk (RtlVirtualUnwind on the exception context) with module+offset per
 * frame, the build, mode, room and session, and the last 200 lines of this run's log; then a small
 * minidump next to it when dbghelp's MiniDumpWriteDump works (it may not under Wine; the text report
 * never depends on it). The report is written by a thread started at init, so a crash with little
 * stack left (stack overflow) still gets one; the filter is re-installed every second when the game's
 * CRT (__scrt_set_unhandled_exception_filter +0x3F9A27) or anything else replaced it, and chains to
 * whatever it replaced. The mod's own fault guards (__try/__except in mp.c's GUARDED) handle their
 * faults first and never reach it. The next start toasts that a report is waiting. */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* mp_init, right after the log is opened (every mode, also mode=off): gameDir = the folder of
 * RF4S.exe, role = the log's role ("host", "guest", "guest2", "local", "solo"). */
void crashdump_init(const char *gameDir, const char *role);

/* overlay.cpp's swap hook, every frame (game thread): the "crashed last time" toast and the
 * RF4MP_TEST_CRASH test (a deliberate access violation after N seconds; default off). */
void crashdump_frame(void);

const char *crashdump_game_dir(void);   /* "" before init */
const char *crashdump_role(void);
/* "Windows 10.0.26200" or "Wine 9.0 on Darwin 23.1.0 (reports Windows 10.0.19045)" */
const char *crashdump_system(void);

#ifdef __cplusplus
}
#endif
