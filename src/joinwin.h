/* A small status window while a guest connects and downloads the host's saves (joinwin.c). */
#pragma once
void joinwin_open(const char *text);   /* opens it (once) with this line */
void joinwin_set(const char *text);    /* changes the line */
void joinwin_close(void);              /* closes it */
