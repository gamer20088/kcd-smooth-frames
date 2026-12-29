/* The water ripple fix as a module: kcd_water.c, used by plugin.c (KCDGrassWater.asi) and by Native DLSS Support (KCDDLSS.asi). */
#ifndef KCD_WATER_H
#define KCD_WATER_H
#include <windows.h>

/* the plugin around it provides these two */
void water_log(const char *line);                    /* one finished log line, without a line end */
int  water_readable(const void *p, SIZE_T n);        /* non-zero = the n bytes at p may be read */

int  water_claim(void);             /* call once in DllMain: 1 = this plugin does the ripples, 0 = another plugin in this game already does */
int  water_start(BYTE *whgame);     /* after a won claim, from a thread of the plugin: find the code and hook it; 1 = the fix is on */
void water_command(char *line);     /* "mode 0", "mode 1", "stats", ... (the head of kcd_water.c lists them) */
#endif
