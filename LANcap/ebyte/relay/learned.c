/* lancap-relay: the learned set (the wallpad's address), the address guard, the state file */
#include "state.h"
#include "broker.h"
#include "learned.h"
#include "ras.h"

static time_t learned_mtime;
static long learned_nsec;
static ino_t learned_ino;
static int state_on = -1;
static int state_wp = -1;      /* the wallpad port the state file names */

int splice_active(void) { return rs.link_fwd && rs.have_wp && rs.wp_port >= 0 && !rs.guard_trip; }

/* RELAY_STATE: exists while the broker links are on; written again when the wallpad's port moves meanwhile (its MAC
 * arrives on the other port: lancap-events reads WALLPAD_IF / APARTMENT_IF from it) */
void state_update(void)
{
	int on = splice_active();
	if (!cfg.state_path || (on == state_on && (!on || rs.wp_port == state_wp)))
		return;
	int moved = on && on == state_on;
	state_on = on;
	if (on) {
		state_wp = rs.wp_port;
		char tmp[256];
		if (tmp_path(tmp, sizeof tmp, cfg.state_path, "state file") == 0) {
			FILE *f = fopen(tmp, "w");
			if (f) {
				fprintf(f, "WALLPAD_IF=%s\nAPARTMENT_IF=%s\nSPLICE=", rs.ports[rs.wp_port]->name, rs.ports[!rs.wp_port]->name);
				for (int i = 0; i < cfg.n_splice; i++)
					fprintf(f, "%s%d", i ? " " : "", cfg.splice_ports[i]);
				fprintf(f, "\nELEV_PORT=%d\nELEV_CACHE=%g\nRAS_PORT=%d\n", cfg.elev_port, cfg.elev_cache_sec, cfg.ras_port);
				if (cfg.call_port && rs.ctl_fd >= 0 && is_splice_port(cfg.call_port))
					fprintf(f, "CALL_PORT=%d\nCTL=%s\n", cfg.call_port, cfg.ctl_path);
				fclose(f);
				rename(tmp, cfg.state_path);
			}
		}
		if (moved)
			logm("broker links: the wallpad port is now %s (state file written again)", rs.ports[rs.wp_port]->name);
		else
			logm("broker links on: wallpad port %s", rs.ports[rs.wp_port]->name);
	} else {
		state_wp = -1;
		unlink(cfg.state_path);
		logm("broker links off (%s)", !rs.link_fwd ? "bridged" : !rs.have_wp ? "wallpad address not learned" :
		     rs.wp_port < 0 ? "wallpad port not seen yet" : rs.guard_why);
	}
}

void load_learned(int force)
{
	struct stat st;
	if (!cfg.learned_path)
		return;
	if (stat(cfg.learned_path, &st) < 0) {
		if (rs.have_wp)
			logm("learned set %s gone: broker links off", cfg.learned_path);
		rs.have_wp = 0;
		learned_mtime = 0;
		return;
	}
	/* lancap-events replaces the file (new inode each time) and may do so twice within a second (first learning: the
	 * set, then the same with WP_IF): the inode and the nanoseconds tell the second one apart */
	if (!force && st.st_mtime == learned_mtime && st.st_mtim.tv_nsec == learned_nsec && st.st_ino == learned_ino)
		return;
	FILE *f = fopen(cfg.learned_path, "r");
	if (!f)
		return;
	learned_mtime = st.st_mtime;
	learned_nsec = st.st_mtim.tv_nsec;
	learned_ino = st.st_ino;
	char line[256], ip[64] = "", mac[64] = "";
	while (fgets(line, sizeof line, f)) {
		if (!strncmp(line, "WP_IP=", 6))
			sscanf(line + 6, "%63s", ip);
		else if (!strncmp(line, "WP_MAC=", 7))
			sscanf(line + 7, "%63s", mac);
		else if (!strncmp(line, "WP_IF=", 6)) {   /* the wallpad's port as lancap-events found and stored it */
			char wi[32] = "";
			sscanf(line + 6, "%31s", wi);
			for (int i = 0; i < 2; i++)
				if (rs.ports[i] && !strcmp(wi, rs.ports[i]->name))
					rs.wp_guess = i;
		}
	}
	fclose(f);
	unsigned int m[6];
	struct in_addr a;
	if (inet_pton(AF_INET, ip, &a) != 1 ||
	    sscanf(mac, "%2x:%2x:%2x:%2x:%2x:%2x", &m[0], &m[1], &m[2], &m[3], &m[4], &m[5]) != 6) {
		logm("learned set %s: no wallpad IP/MAC", cfg.learned_path);
		rs.have_wp = 0;
		return;
	}
	unsigned char nm[6];
	for (int i = 0; i < 6; i++)
		nm[i] = (unsigned char)m[i];
	if (!rs.have_wp || rs.wp_ip != a.s_addr || memcmp(rs.wp_mac, nm, 6)) {
		if (rs.have_wp)
			ras_drop("the wallpad's address changed");
		rs.wp_ip = a.s_addr;
		memcpy(rs.wp_mac, nm, 6);
		rs.have_wp = 1;
		rs.wp_port = rs.wp_guess;
		logm("wallpad %s %s (learned set)", ip, mac);
	}
	rs.guard_pend = 0;
	if (rs.guard_trip) {
		rs.guard_trip = 0;
		rs.guard_kind = 0;
		logm("address guard reset (learned set changed)");
	}
}

static void guard_trip_now(const char *why, int kind)
{
	rs.guard_trip = 1;
	rs.guard_kind = kind;
	rs.guard_pend = 0;
	snprintf(rs.guard_why, sizeof rs.guard_why, "address guard: %s", why);
	logm("%s; new connections are passed on unchanged until the learned set changes", rs.guard_why);
}

/* A frame on the wallpad's port that does not fit the learned set. With RELAY_GUARD_WAIT the broker links stay on until
 * such frames have lasted that long (user 2026-12-16: a value counts only when it lasts 10 minutes; a restarting wallpad
 * announces its default address for a second). The wallpad MAC with the learned IP again ends a GUARD_SELF wait; no such
 * frame for RELAY_GUARD_WAIT ends any wait (guard_tick). */
void guard(const char *why, int kind)
{
	double t = now();
	if (rs.guard_trip) {
		if (kind == GUARD_OTHER && rs.guard_kind != GUARD_OTHER) {
			rs.guard_kind = GUARD_OTHER;
			logm("address guard: %s as well", why);
		}
		return;
	}
	if (cfg.guard_wait <= 0) {
		guard_trip_now(why, kind);
		return;
	}
	if (!rs.guard_pend) {
		rs.guard_pend = kind;
		rs.guard_first = t;
		snprintf(rs.guard_pwhy, sizeof rs.guard_pwhy, "%s", why);
		logm("address guard: %s; the broker links stay on unless it lasts %gs", why, cfg.guard_wait);
	} else if (kind == GUARD_OTHER && rs.guard_pend != GUARD_OTHER) {
		rs.guard_pend = GUARD_OTHER;   /* the stricter kind: the wallpad's own address no longer ends the wait */
		snprintf(rs.guard_pwhy, sizeof rs.guard_pwhy, "%s", why);
	}
	rs.guard_last = t;
	if (t - rs.guard_first >= cfg.guard_wait) {
		char w[200];
		snprintf(w, sizeof w, "%s (for %.0fs)", rs.guard_pwhy, t - rs.guard_first);
		guard_trip_now(w, rs.guard_pend);
	}
}

/* a well-formed frame from the wallpad MAC with the learned IP */
void guard_seen_good(void)
{
	if (rs.guard_pend != GUARD_SELF)
		return;
	logm("address guard: the wallpad MAC shows the learned address again after %.0fs: nothing changed", now() - rs.guard_first);
	rs.guard_pend = 0;
}

void guard_tick(double t)
{
	if (rs.guard_pend && t - rs.guard_last > cfg.guard_wait) {
		logm("address guard: not seen again for %.0fs: nothing changed", t - rs.guard_last);
		rs.guard_pend = 0;
	}
}
