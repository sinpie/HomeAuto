/* state.c: see state.h; also the struct wifi basics. */
#include "state.h"
#include "clock.h"

#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void wifi_init(struct wifi *w)
{
	memset(w, 0, sizeof *w);
	cfg_load(&w->c);
	w->mode = M_STA;
	w->wpa_ok = -1;
	w->cmd_fd = -1;
	strcpy(w->last, "ok");
	w->bad_since = clock_now();   /* start: count from now */
	buf_add(&w->cur_ssid, "", 0);
}

void wifi_free(struct wifi *w)
{
	cfg_free(&w->c);
	free(w->pad_id);
	w->pad_id = NULL;
	buf_free(&w->cur_ssid);
	if (w->cmd_fd >= 0)
		close(w->cmd_fd);
	w->cmd_fd = -1;
}

void wifi_set_pad_id(struct wifi *w, const char *id)
{
	char *n = id ? xstrdup(id) : NULL;
	free(w->pad_id);
	w->pad_id = n;
}

const char *mode_name(enum mode m)
{
	return m == M_SETUP ? "setup" : m == M_TRY ? "try" : "sta";
}

void state_write(const struct wifi *w)
{
	struct buf tmp = { 0 }, hex = { 0 }, text = { 0 };
	buf_adds(&tmp, w->c.state_file);
	buf_adds(&tmp, ".tmp");
	int fd = open(buf_str(&tmp), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
	if (fd >= 0) {
		char at[32];
		hex_encode(w->cur_ssid.p, w->cur_ssid.len, &hex);
		snprintf(at, sizeof at, "%" PRId64, clock_wall());
		buf_adds(&text, "MODE=");
		buf_adds(&text, mode_name(w->mode));
		buf_adds(&text, "\nSSID=");
		buf_adds(&text, buf_str(&hex));
		buf_adds(&text, "\nLAST=");
		buf_adds(&text, w->last);
		buf_adds(&text, "\nAT=");
		buf_adds(&text, at);
		buf_adds(&text, "\n");
		for (size_t off = 0; off < text.len;) {
			ssize_t r = write(fd, text.p + off, text.len - off);
			if (r <= 0)
				break;
			off += (size_t)r;
		}
		close(fd);
		rename(buf_str(&tmp), w->c.state_file);
	}
	buf_free(&tmp);
	buf_free(&hex);
	buf_free(&text);
}
