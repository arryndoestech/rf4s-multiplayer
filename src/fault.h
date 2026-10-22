/* fault.h - one place that reports a feature switching itself off (mp.c, DESIGN.md section 3, "Fault guards").
 * Every report is logged once with the module, the feature, the exception code, the address as
 * RF4S.exe+RVA / rf4mpdriver.dll+RVA and the map; this player gets a warning toast and a line in the F9
 * panel's Session tab, and (faults only) the other players hear it too. The book is fault_logic.h. */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

struct _EXCEPTION_POINTERS;

/* a module's own guard caught a fault and switched `feature` off; detail = what is off now.
 * __except (mp_fault_filter(GetExceptionInformation(), "puppet", "minimap markers", "markers off")) { ... } */
int  mp_fault_filter(struct _EXCEPTION_POINTERS *ep, const char *module, const char *feature, const char *detail);
void mp_fault_report(const char *module, const char *feature, unsigned long code, const void *addr, const char *detail);

/* a check outside mp_init's install found unexpected game bytes and left `feature` off (listed once).
 * Lines logged during the install itself are listed without this (mp_log). */
void mp_fault_disabled(const char *module, const char *feature, const char *why);

/* overlay.cpp, the Session tab */
int  mp_fault_header(char *buf, int n);        /* 1 = something to list; the header line */
int  mp_fault_count(void);
int  mp_fault_line(int i, char *buf, int n);   /* 0 nothing, 1 a note, 2 off now (a warning) */

#ifdef __cplusplus
}
#endif
