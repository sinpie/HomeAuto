/* The wall clock for what is kept or shown with a date (call history, energy samples): trusted only when the kernel
 * says it is synchronised (NTP: adjtimex without STA_UNSYNC); otherwise the epoch is 0 ("unknown").
 * Host/ASan builds only (LANCAP_TEST_HOOKS): LANCAP_TEST_SYNCED=0|1 forces the answer and LANCAP_TEST_CLOCK=<file>
 * holds an epoch that replaces the real one (read again when the file changes), for the day-boundary tests. */
#ifndef EV_WCLOCK_H
#define EV_WCLOCK_H

long long wall_epoch(void);   /* seconds since 1970 when synced, else 0 */
int wall_synced(void);
long long wall_now(void);     /* the clock as it is (synced or not; the test clock in tests) */

#endif
