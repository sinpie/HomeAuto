/* LANcap's own Wi-Fi: signal for the panels, the setup network's mode lines and profiles (WIFI_SETUP.md), beacon. */
#ifndef EV_WIFI_H
#define EV_WIFI_H
#include <stddef.h>

struct conn;
extern char WMODE_LINE[256];   /* the mode lines last sent, joined by "\n" */
void wifi_init(void);
int wifi_mode_lines(char out[2][96]);
void wifi_mode_tick(void);
void wifi_line(struct conn *c, const char *pt, size_t n);
void wifi_tick(void);
void beacon(void);

#endif
