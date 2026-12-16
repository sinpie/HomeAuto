/* Wallpad address (header of lancap-events "Wallpad address") and the arrival table of the port roles. */
#include "wallpad.h"
#include "elev.h"
#include "ev.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

char WALLPAD[16], WALLPAD_SRC[8], WALLPAD_MAC[18];
static char not_wp[64][16];   /* addresses the wallpad asked for (ARP who-has): never the wallpad itself */
static int n_not_wp;
static char seen_logged[32][40];   /* "ip mac" pairs already logged as ignored */
static int n_seen_logged;

int wallpad_known(void) { return WALLPAD[0] != 0; }

int ip_ok(const char *ip)
{
	int o0 = atoi(ip);
	const char *d = strchr(ip, '.');
	int o1 = d ? atoi(d + 1) : 0;
	return !(o0 == 0 || o0 >= 224 || (o0 == 169 && o1 == 254) || o0 == 127);
}

static int not_wp_has(const char *ip)
{
	int i;
	for (i = 0; i < n_not_wp; i++)
		if (!strcmp(not_wp[i], ip))
			return 1;
	return 0;
}

/* an address that is not the wallpad's whatever its port: the wallpad side asked for it, the elevator server, the next hop */
int wallpad_not_it(const char *ip, const char *mac)
{
	return not_wp_has(ip) || (SRV_IP[0] && !strcmp(ip, SRV_IP)) || (HOP_MAC[0] && mac && !strcmp(mac, HOP_MAC));
}

void not_wallpad_add(const char *ip)
{
	if (not_wp_has(ip) || n_not_wp >= 64)   /* bounded */
		return;
	snprintf(not_wp[n_not_wp++], sizeof not_wp[0], "%s", ip);
}

void set_wallpad(const char *ip, const char *mac, const char *how)
{
	if (!ip_ok(ip))
		return;
	if (!mac)
		mac = "";
	if (!strcmp(how, "seen")) {
		const char *why = !strcmp(WALLPAD_SRC, "proven") ? (!strcmp(WALLPAD, ip) ? NULL : "a proven address is kept")
				: not_wp_has(ip) ? "the wallpad side asked for it (ARP)"
				: (SRV_IP[0] && !strcmp(ip, SRV_IP)) ? "it is the elevator server"
				: (HOP_MAC[0] && !strcmp(mac, HOP_MAC)) ? "it comes from the next-hop MAC"
				: (WALLPAD[0] && strcmp(WALLPAD, ip)) ? "an address is already shown (only a proven one replaces it)"
				: NULL;
		if (why) {
			char k[40];
			int i;
			snprintf(k, sizeof k, "%s %s", ip, mac);
			for (i = 0; i < n_seen_logged; i++)
				if (!strcmp(seen_logged[i], k))
					return;
			if (n_seen_logged >= 32)
				return;
			snprintf(seen_logged[n_seen_logged++], sizeof seen_logged[0], "%s", k);
			logmsg("wallpad: address %s from %s seen on %s, not taken: %s", ip, mac, LAN_IF, why);
			return;
		}
		if (WALLPAD[0])   /* the same address seen again */
			return;
		snprintf(WALLPAD, sizeof WALLPAD, "%s", ip);
		snprintf(WALLPAD_SRC, sizeof WALLPAD_SRC, "seen");
		snprintf(WALLPAD_MAC, sizeof WALLPAD_MAC, "%s", mac);
		logmsg("wallpad: address %s (seen, not proven yet)", ip);
		store_set(T_WALLPAD, ip, 0);
		char l[40];
		snprintf(l, sizeof l, "WALLPAD|%s", ip);
		event(l, NULL);
		return;
	}
	char was[16];
	snprintf(was, sizeof was, "%s", WALLPAD);
	snprintf(WALLPAD_SRC, sizeof WALLPAD_SRC, "proven");
	snprintf(WALLPAD_MAC, sizeof WALLPAD_MAC, "%s", mac);
	if (!was[0] || strcmp(was, ip)) {
		snprintf(WALLPAD, sizeof WALLPAD, "%s", ip);
		if (was[0])
			logmsg("wallpad: address changed from %s to %s (proven)", was, ip);
		else
			logmsg("wallpad: address is %s (proven)", ip);
		store_set(T_WALLPAD, ip, 0);
		char l[40];
		snprintf(l, sizeof l, "WALLPAD|%s", ip);
		event(l, NULL);
	}
	home_from_wallpad(ip);
}

/* ---- arrivals: bounded; drop what was not seen for 5 minutes, else the oldest ---- */
static struct {
	char mac[18], ifn[32];
	long t;
} arr[256];
static int narr;

const char *arrived_if(const char *mac)
{
	int i;
	for (i = 0; i < narr; i++)
		if (!strcmp(arr[i].mac, mac))
			return arr[i].ifn;
	return NULL;
}

void arrived_set(const char *mac, const char *ifname)
{
	int i;
	long t = mono_s();
	for (i = 0; i < narr; i++)
		if (!strcmp(arr[i].mac, mac))
			break;
	if (i == narr && narr >= 256) {
		int j;
		for (j = 0; j < narr;)
			if (t - arr[j].t > 300)
				arr[j] = arr[--narr];
			else
				j++;
		if (narr >= 256) {
			int o = 0;
			for (j = 1; j < narr; j++)
				if (arr[j].t < arr[o].t)
					o = j;
			arr[o] = arr[--narr];
		}
		i = narr;
	}
	if (i == narr)
		narr++;
	snprintf(arr[i].mac, sizeof arr[i].mac, "%s", mac);
	snprintf(arr[i].ifn, sizeof arr[i].ifn, "%s", ifname);
	arr[i].t = t;
}

void arrived_clear(void)
{
	narr = 0;
}

/* ---- requests waiting for their sender's arrival port ---- */
static struct rw {
	char src[16], dst[16], smac[18], dmac[18];
	int sport, dport, len;
	unsigned char p[64];
	long t;
} rq[8];
static int nrq;
static char skip_logged[32][18];
static int n_skip;

void req_skip_log(const char *mac, const char *tail)
{
	int i;
	for (i = 0; i < n_skip; i++)
		if (!strcmp(skip_logged[i], mac))
			return;
	if (n_skip >= 32)
		return;
	snprintf(skip_logged[n_skip++], sizeof skip_logged[0], "%s", mac);
	logmsg("request from %s not taken: %s", mac, tail);
}

void req_wait_push(const char *src, int sport, const char *dst, int dport, const unsigned char *p, int len,
		   const char *smac, const char *dmac)
{
	if (nrq >= 8 || len > (int)sizeof rq[0].p)
		return;
	struct rw *r = &rq[nrq++];
	snprintf(r->src, sizeof r->src, "%s", src);
	snprintf(r->dst, sizeof r->dst, "%s", dst);
	snprintf(r->smac, sizeof r->smac, "%s", smac);
	snprintf(r->dmac, sizeof r->dmac, "%s", dmac);
	r->sport = sport;
	r->dport = dport;
	r->len = len;
	memcpy(r->p, p, (size_t)len);
	r->t = mono_s();
}

int req_wait_count(void) { return nrq; }

void req_retry(void)   /* after the arrivals were read: decide the waiting requests */
{
	struct rw w[8];
	int n = nrq, i;
	memcpy(w, rq, sizeof w);
	nrq = 0;
	for (i = 0; i < n; i++) {
		struct rw *r = &w[i];
		if (arrived_if(r->smac)) {
			char sv_s[18], sv_d[18];
			snprintf(sv_s, sizeof sv_s, "%s", CUR_SMAC);
			snprintf(sv_d, sizeof sv_d, "%s", CUR_DMAC);
			snprintf(CUR_SMAC, sizeof CUR_SMAC, "%s", r->smac);
			snprintf(CUR_DMAC, sizeof CUR_DMAC, "%s", r->dmac);
			payload(r->src, r->sport, r->dst, r->dport, r->p, r->len);
			snprintf(CUR_SMAC, sizeof CUR_SMAC, "%s", sv_s);
			snprintf(CUR_DMAC, sizeof CUR_DMAC, "%s", sv_d);
		} else if (mono_s() - r->t < 3) {
			if (nrq < 8)
				rq[nrq++] = *r;
		} else {
			char tail[96];
			snprintf(tail, sizeof tail, "that MAC was not seen arriving on %s", LAN_IF);
			req_skip_log(r->smac, tail);
		}
	}
}
