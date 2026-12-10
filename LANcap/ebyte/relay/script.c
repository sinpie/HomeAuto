/* lancap-relay: the lobby call scripts (RELAY_CALL_SCRIPT), one per lobby station */
#include "state.h"
#include "script.h"
#include <glob.h>

const char *const k_name[K_N] = { "SETUP", "W.ALERT", "W.CONNECT", "W.TCS", "W.MSD", "W.FC", "W.MISC", "W.TCSACK",
	"W.MSDACK", "W.END", "W.INFOC", "W.INFOO", "W.REL", "S.TCS", "S.MSD", "S.FC", "S.MISC", "S.TCSACK", "S.MSDACK", "S.END",
	"ARQ", "ACF", "DRQ", "DCF" };
/* One script per lobby station (2026-12-09: the 1st floor and B2 doors are other stations with other SETUPs). The
 * files: RELAY_CALL_SCRIPT, a path or a pattern (default call*.conf next to the learned set), read again when changed. */
static struct script scrs[MAXSCR];

/* one script file into s (its path set) */
static void scr_read(struct script *s)
{
	s->ok = 0;
	FILE *f = fopen(s->path, "r");
	if (!f)
		return;
	static char line[2 * SC_MAX + 64];
	memset(s->n, 0, sizeof s->n);
	s->ids[0] = s->ids[1] = -1;
	s->caller = 0;
	s->conf = 0;
	const char *bad = NULL;
	while (!bad && fgets(line, sizeof line, f)) {
		if (!strchr(line, '\n') && !feof(f)) {
			bad = "a line too long";
			break;
		}
		line[strcspn(line, "\r\n")] = 0;
		char *eq = strchr(line, '=');
		if (line[0] == '#' || !eq)
			continue;
		*eq = 0;
		const char *v = eq + 1;
		if (!strcmp(line, "CONF"))
			s->conf = atoi(v);
		else if (!strcmp(line, "IDS")) {
			if (sscanf(v, "%d,%d", &s->ids[0], &s->ids[1]) != 2)
				bad = "IDS";
		} else if (!strcmp(line, "CALLER")) {
			struct in_addr a;
			if (inet_pton(AF_INET, v, &a) == 1)
				s->caller = a.s_addr;
			else
				bad = "CALLER";
		} else
			for (int k = 0; k < K_N; k++)
				if (!strcmp(line, k_name[k])) {
					size_t n = unhex(v, s->m[k], SC_MAX);
					if (n == (size_t)-1 || !n)
						bad = k_name[k];
					else
						s->n[k] = n;
				}
	}
	fclose(f);
	for (int k = 0; k < K_N && !bad; k++) {
		const unsigned char *m = s->m[k];
		size_t n = s->n[k], ihl, un;
		if (!n)
			bad = k_name[k];
		else if (k < K_ARQ && (n < 5 || m[0] != 0x08 || m[1] != 2))   /* Q.931 with a 2-byte call reference */
			bad = k_name[k];
		else if ((k == K_W_MSD || k == K_S_MSD) && (n < 3 || m[n - 3] != 0x40))   /* ... a 2-octet number at the end */
			bad = k_name[k];
		else if ((k == K_W_MSDACK || k == K_S_MSDACK) && m[n - 1] != 0x80 && m[n - 1] != 0xa0)
			bad = k_name[k];
		else if (k >= K_ARQ && (!udp_of(m, n, &ihl, &un) || un < 3))
			bad = k_name[k];
	}
	if (!bad && (s->m[K_SETUP][4] != 0x05 || s->ids[0] < 4 || s->ids[1] < s->ids[0] + 16 ||
	             (size_t)s->ids[1] + 16 > s->n[K_SETUP]))
		bad = "SETUP/IDS";
	if (!bad && !s->caller)
		bad = "CALLER";
	if (bad) {
		logm("call script %s: %s missing or damaged: lobby calls go to the wallpad", s->path, bad);
		return;
	}
	if (s->conf < 1) {
		logm("call script %s: not confirmed by a later call (CONF=0): lobby calls go to the wallpad", s->path);
		return;
	}
	s->ok = 1;
	char a[16];
	ip_str(s->caller, a);
	logm("call script %s: confirmed by %d call(s); the broker answers lobby calls from %s", s->path, s->conf, a);
}

/* the script files, read again when one changes; never during a call (its messages come from the script in memory) */
void scr_load(void)
{
	if (!cfg.ep_on || !cfg.scr_path)
		return;
	for (int i = 0; i < MAXCX; i++)
		if (cxs[i].used)
			return;
	glob_t g;
	memset(&g, 0, sizeof g);
	if (glob(cfg.scr_path, 0, NULL, &g) != 0)
		g.gl_pathc = 0;
	for (int i = 0; i < MAXSCR; i++)
		scrs[i].seen = 0;
	for (size_t gi = 0; gi < g.gl_pathc; gi++) {
		const char *path = g.gl_pathv[gi];
		struct stat st;
		if (stat(path, &st) < 0 || !S_ISREG(st.st_mode) || strlen(path) >= sizeof scrs[0].path)
			continue;
		struct script *sp = NULL, *fr = NULL;
		for (int i = 0; i < MAXSCR && !sp; i++) {
			if (scrs[i].path[0] && !strcmp(scrs[i].path, path))
				sp = &scrs[i];
			else if (!scrs[i].path[0] && !fr)
				fr = &scrs[i];
		}
		if (!sp) {
			if (!fr) {
				logm("call script %s: more than %d scripts, not read", path, MAXSCR);
				continue;
			}
			sp = fr;
			memset(sp, 0, sizeof *sp);
			snprintf(sp->path, sizeof sp->path, "%s", path);
		}
		sp->seen = 1;
		if (st.st_mtime == sp->mtime && st.st_mtim.tv_nsec == sp->nsec)
			continue;
		sp->mtime = st.st_mtime;
		sp->nsec = st.st_mtim.tv_nsec;
		scr_read(sp);
	}
	globfree(&g);
	for (int i = 0; i < MAXSCR; i++)
		if (scrs[i].path[0] && !scrs[i].seen) {
			if (scrs[i].ok)
				logm("call script %s gone: that station's calls go to the wallpad", scrs[i].path);
			scrs[i].path[0] = 0;
			scrs[i].ok = 0;
		}
}
int scr_count(void)
{
	int n = 0;
	for (int i = 0; i < MAXSCR; i++)
		n += scrs[i].ok;
	return n;
}

static const char *base_name(const char *p)
{
	const char *s = strrchr(p, '/');
	return s ? s + 1 : p;
}

const struct script *scr_template(const char **why)
{
	const struct script *best = NULL;
	for (int i = 0; i < MAXSCR; i++) {
		const struct script *s = &scrs[i];
		if (!s->path[0])
			continue;
		if (cfg.tpl_path) {
			if (strcmp(s->path, cfg.tpl_path) && strcmp(base_name(s->path), cfg.tpl_path))
				continue;
			if (!s->ok) {
				*why = "the template script (RELAY_CALL_TEMPLATE) is not confirmed";
				return NULL;
			}
			return s;
		}
		if (s->ok && (!best || strcmp(s->path, best->path) < 0))
			best = s;
	}
	if (!best)
		*why = cfg.tpl_path ? "no script is the template (RELAY_CALL_TEMPLATE)" : "no confirmed script";
	return best;
}

void scr_status(status_fn out)
{
	char l[400], a[16];
	const char *why = "";
	const struct script *t = scr_template(&why);
	for (int i = 0; i < MAXSCR; i++) {
		const struct script *s = &scrs[i];
		if (!s->path[0])
			continue;
		ip_str(s->caller, a);
		snprintf(l, sizeof l, "script %.255s caller=%s conf=%d ok=%d%s", s->path, s->caller ? a : "-", s->conf, s->ok,
		         s == t ? " template" : "");
		out(l);
	}
	if (t)
		snprintf(l, sizeof l, "template %.255s", t->path);
	else
		snprintf(l, sizeof l, "template - %s", why);
	out(l);
}

/* the confirmed script of the station at sip, or NULL */
const struct script *scr_find(uint32_t sip)
{
	const struct script *sc = NULL;
	for (int i = 0; i < MAXSCR && !sc; i++)
		if (scrs[i].ok && scrs[i].caller == sip)
			sc = &scrs[i];
	return sc;
}
