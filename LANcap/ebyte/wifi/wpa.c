/* wpa.c: see wpa.h. */
#include "wpa.h"
#include "run.h"

#include <stdlib.h>
#include <string.h>

void wpa_run(const struct cfg *c, struct buf *out, const char *const *words)
{
	size_t n = 0;
	while (words[n])
		n++;
	const char **argv = xmalloc((n + 6) * sizeof *argv);
	argv[0] = c->wpa_cli;
	argv[1] = "-p";
	argv[2] = c->ctrl;
	argv[3] = "-i";
	argv[4] = c->wlan_if;
	for (size_t i = 0; i <= n; i++)
		argv[5 + i] = words[i];
	run_cmd((char *const *)argv, T_WPA_CLI, RUN_CAPTURE, out);
	free(argv);
}

void wpa_do(const struct cfg *c, const char *const *words)
{
	struct buf out = { 0 };
	wpa_run(c, &out, words);
	buf_free(&out);
}

int wpa_okw(const struct cfg *c, const char *const *words)
{
	struct buf out = { 0 };
	wpa_run(c, &out, words);
	int ok = out_ok(buf_str(&out), out.len);
	buf_free(&out);
	return ok;
}

void wpa_networks(const struct cfg *c, struct netlist *nl)
{
	struct buf out = { 0 };
	WPA_OUT(c, &out, "list_networks");
	netlist_parse(buf_str(&out), out.len, nl);
	buf_free(&out);
}

void wpa_status(const struct cfg *c, struct kvlist *kl)
{
	struct buf out = { 0 };
	WPA_OUT(c, &out, "status");
	status_parse(buf_str(&out), out.len, kl);
	buf_free(&out);
}

void wpa_pad_ids(const struct cfg *c, struct netlist *out)
{
	struct netlist all = { 0 };
	struct buf o = { 0 };
	wpa_networks(c, &all);
	for (size_t i = 0; i < all.n; i++) {
		WPA_OUT(c, &o, "get_network", all.v[i].id, "id_str");
		if (is_pad_tag(buf_str(&o), o.len))
			netlist_push(out, &all.v[i]);
	}
	buf_free(&o);
	netlist_free(&all);
}

int wpa_cleanup(const struct cfg *c)
{
	struct netlist all = { 0 };
	struct buf ssid = { 0 };
	int n = 0;
	wpa_networks(c, &all);
	for (size_t i = 0; i < all.n; i++) {
		wpa_unescape(all.v[i].ssid, all.v[i].ssid_len, &ssid);
		if (bytes_eq(buf_str(&ssid), ssid.len, c->setup_ssid, strlen(c->setup_ssid))) {
			WPA(c, "remove_network", all.v[i].id);
			n++;
		}
	}
	WPA(c, "enable_network", "all");
	buf_free(&ssid);
	netlist_free(&all);
	return n;
}
