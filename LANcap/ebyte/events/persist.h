/* Files written to flash: through save_file (put off while the relay has a call), and the relay's registration
 * template copied from tmpfs. */
#ifndef EV_PERSIST_H
#define EV_PERSIST_H
#include <stddef.h>

void persist_init(void);
void save_file(const char *path, const char *body, size_t len, const char *what);
void save_due_flush(void);   /* saves put off during a call, once the relay is free */
void ras_tick(void);

#endif
