/* The meter values kept on flash (user 2026-12-11): every month's page values and one record a day, binary, in one
 * small file; and the space set aside for it. */
#ifndef EV_ESTORE_H
#define EV_ESTORE_H
#include "pparse.h"
#include <stddef.h>

void estore_init(const char *path, int reserve_mb);
/* 1 = there is a record; *final: it was read after that month had ended (its values do not change any more) */
int estore_month_get(int ym, struct energy *e, int *final);
/* kept when new or changed; today = yyyymmdd of the local day it was read */
void estore_month_put(int ym, const struct energy *e, int today);
/* a day's meter values ("-" or "" = none); only a day later than the last one kept */
void estore_day_put(int day, char v[5][16]);
int estore_months(void);
long estore_days(void);
int estore_dirty(void);
void estore_flush(void);   /* writes the file if something changed (through save_file: put off during a call) */
void estore_status(char *o, size_t n);
int estore_check(void);   /* the file and its copy compared and put right; 1 = both right */
void estore_tick(void);   /* that, once a day */
void estore_close(void);

/* a value as 8 bytes and back (exposed for the unit tests): the digits and how many of them follow the point */
long long estore_enc(const char *s);
void estore_dec(long long v, char *o, size_t n);

#endif
