/* Saving a whole file safely: tmp + fsync + rename, mode 0600 from the start; when that fails and remount is allowed,
 * one short rw window of the read-only partition (remount rw -> write -> sync -> remount ro). */
#ifndef LC_SAVEFILE_H
#define LC_SAVEFILE_H
#include <stddef.h>

/* 1 = saved */
int save_try(const char *path, const void *body, size_t len);
/* Logs "<what> saved to <path>" or why not (same texts as the Perl daemons). */
void save_file_window(const char *path, const void *body, size_t len, const char *what, int remount);

#endif
