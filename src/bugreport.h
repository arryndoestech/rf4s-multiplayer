/* bugreport.c - the one-key bug report (DESIGN.md section 16b).
 *
 * Ctrl+F12 (game window in front) or the F9 panel's "Bug report" tab writes
 * <game>\rf4mp\reports\bugreport_<role>_<time>.zip: report.txt (build, mode, session line, players,
 * room, system, time, the note typed in the panel), screenshot.bmp (the game image of the next
 * frame, read back in the SDL_GL_SwapWindow hook before the overlay draws), every current and kept
 * log (rf4mp\logs\*.log), the session summaries (rf4mp\logs\session_*.txt, sessrep.c), the crash reports (rf4mp\crashes\*.txt, the newest three
 * minidumps) and rf4mp.ini (secret-looking values removed; none are expected). The files are read and
 * zipped on a thread of its own (zipwrite.c), and a toast says where the zip went. */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* overlay.cpp's swap hook, first thing every frame (game thread, the game's GL context current,
 * nothing of the overlay drawn yet): Ctrl+F12, the screenshot, crashdump_frame(). */
void bugreport_frame(void);

/* The F9 panel's button (game thread): a report with this note (UTF-8, may be NULL or ""). */
void bugreport_request(const char *note);

/* For the panel: 1 while one is being written, 0 otherwise; line = what happened last ("" if nothing). */
int  bugreport_status(char *line, int n);

#ifdef __cplusplus
}
#endif
