/* Build identity and the join-time version check (DESIGN.md section 3, "Version check").
 *
 * The id is computed by build.bat from the sources: the git tree of HEAD with the working copy's
 * src\ and build.bat laid over it (git write-tree on a temporary index). The same sources give the
 * same id on every build and every PC, so a rebuild of a commit connects to the release zip built
 * from that commit. Built without git, the id is a 64-bit FNV-1a hash of the mod's DLL file. */
#pragma once
#include <stddef.h>
#include <stdint.h>

#define VERSION_LABEL_BYTES 16      /* "448614a+changes" + NUL */
#define VERSION_WHY_BYTES   64      /* JoinReply.why */

/* ini: rf4mp.ini path for [mp] ignore_version (RF4MP_IGNORE_VERSION overrides it; NULL = env only).
 * dll: the mod DLL to hash when built without git (NULL = the module this code is linked into). */
void        version_init(const char *ini, const wchar_t *dll);
uint64_t    version_id(void);
const char *version_label(void);       /* for people: "448614a", "448614a+changes", "nogit-1a2b3c4d" */
const char *version_source(void);      /* "git sources" or "DLL file hash (built without git)" */
int         version_ignore(void);      /* the --ignore-version override is on here */

/* Short form of a label for messages: "448614a", "448614a+1a2b" (changes: + 4 hex of the id). */
void version_short(char *out, int n, uint64_t id, const char *label);

/* "Different mod versions (host X, <who> Y): playing anyway, expect problems" (who: "you" or a name). */
void version_warning(char *out, int n, uint64_t hostId, const char *hostLabel, const char *who, uint64_t otherId, const char *otherLabel);

/* Host side. Returns 1 when the guest may join. On a refusal why = "different mod version: host X,
 * you Y". *mismatch = 1 when the builds differ but an override (either side's) lets it through. */
int version_check(uint64_t guestId, const char *guestLabel, int guestIgnores, char *why, int whyLen, int *mismatch);

/* Host: 1 the first time a guest id is refused within 10 s (its CONNECT is resent until answered). */
int version_first_refusal(uint64_t guestId);

/* Guest, before the game window exists: a plain message box for a host's refusal (why from JoinReply). */
void version_show_refusal(const char *why);
