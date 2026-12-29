/* The page of OC Jukebox on the printer's touchscreen: the ticked songs, next and stop. */
#ifndef OC_JUKEBOX_SCREEN_H
#define OC_JUKEBOX_SCREEN_H
#include <stddef.h>

void screen_start(int port, const char *data, const char *version);
char *screen_get(void);                                     /* JSON, malloc'd: GET and POST of /api/screen */
char *screen_post(const char *body, size_t n, int *status);
void screen_edited(void);                                   /* the songs have changed */

/* in oc_jukebox.c, called from the threads of the page: they only read files */
char *jukebox_titles(void);                                 /* "id<tab>title" lines, malloc'd */
int jukebox_moonraker(char *url, size_t sz);
#endif
