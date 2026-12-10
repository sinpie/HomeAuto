/* test_sm.c: the state machine with real timings (180/300/60 s) on a virtual clock (clock_fake.c), against
 * tests/fake_wpa_cli.pl and the fake iw/ip/networkctl/systemctl in wifi/tests/bin (run through the real run.c).
 *   test_sm <wifi/tests dir> <tests/fake_wpa_cli.pl>
 * Corner cases: a pad joined exactly when the setup time ends and at the 900 s limit, several commands in one tick,
 * the network coming back between the two status calls of the try judgement, a hung wpa_cli, a refused pad profile,
 * wpa_supplicant away and back, no SETUP_PSK, a left-over AP type and address after the switch back. */
#include "../clock.h"
#include "../cmdq.h"
#include "../run.h"
#include "../sm.h"
#include "../state.h"
#include "check.h"

#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

int check_fails, check_count;
extern int64_t fake_now;

static char dir[256], wpa[300], logf[300];
static int log_fd;

static void put(const char *name, const char *text)
{
	char p[400];
	snprintf(p, sizeof p, "%s/%s", wpa, name);
	FILE *f = fopen(p, "w");
	if (f) {
		fputs(text, f);
		fclose(f);
	}
}

static void rm(const char *name)
{
	char p[400];
	snprintf(p, sizeof p, "%s/%s", wpa, name);
	unlink(p);
}

static char *slurp(const char *path)
{
	struct buf b = { 0 };
	char tmp[4096];
	int fd = open(path, O_RDONLY);
	ssize_t r;
	if (fd >= 0) {
		while ((r = read(fd, tmp, sizeof tmp)) > 0)
			buf_add(&b, tmp, (size_t)r);
		close(fd);
	}
	buf_add(&b, "", 0);
	return b.p;
}

static int count_in(const char *path, const char *needle)
{
	char *s = slurp(path);
	int n = 0;
	for (char *p = strstr(s, needle); p; p = strstr(p + 1, needle))
		n++;
	free(s);
	return n;
}

static int in_log(const char *needle)
{
	return count_in(logf, needle);
}

static int in_tools(const char *needle)
{
	char p[400];
	snprintf(p, sizeof p, "%s/tools.log", wpa);
	return count_in(p, needle);
}

static void clear_logs(void)
{
	if (ftruncate(log_fd, 0) == 0)
		lseek(log_fd, 0, SEEK_SET);
	rm("tools.log");
	rm("log");
}

static void cmd(struct wifi *w, const char *text)
{
	int fd = open(w->c.cmd_file, O_WRONLY | O_APPEND | O_CREAT, 0600);
	if (fd >= 0) {
		if (write(fd, text, strlen(text)) < 0)
			perror("cmd");
		close(fd);
	}
}

/* what lancap-events hands over */
static void new_profile(struct wifi *w, const char *ssid_hex, const char *psk_hex)
{
	FILE *f = fopen(w->c.new_file, "w");
	if (f) {
		fprintf(f, "SSID=%s\nPSK=%s\n", ssid_hex, psk_hex);
		fclose(f);
	}
}

static void step(struct wifi *w)   /* one turn of main()'s loop */
{
	clock_sleep_ms(1000);
	int64_t t = clock_now();   /* taken once, before the commands (which may take seconds) */
	cmdq_process(w, t);
	sm_tick(w, t);
}

static void tick_at(struct wifi *w, int64_t t)   /* one check at exactly t (the interval gate opened) */
{
	w->st_at = 0;
	sm_tick(w, t);
}

static int64_t run_until(struct wifi *w, enum mode m, int max_s)
{
	int64_t end = fake_now + max_s;
	while (fake_now < end) {
		step(w);
		if (w->mode == m)
			return fake_now;
	}
	return -1;
}

static void start(struct wifi *w, const char *home)
{
	put("nets", "0\tssid=\"ImageNet\"\tpsk=\"imagepass1\"\n");
	put("status", "wpa_state=SCANNING\n");
	put("home", home);
	const char *f[] = { "station", "hang", "refuse_psk", "refuse_add", "status.next", "type", "addr", "no_dbus" };
	for (size_t i = 0; i < sizeof f / sizeof *f; i++)
		rm(f[i]);
	clear_logs();
	wifi_init(w);
	unlink(w->c.cmd_file);
	sm_start(w);
}

static void s_setup_after(void)
{
	struct wifi w;
	start(&w, "not_found");
	int64_t t0 = fake_now, on = run_until(&w, M_SETUP, 400);
	CHECK(on - t0 >= 180 && on - t0 < 191, "setup network %lld s after the start (180..190)", (long long)(on - t0));
	CHECK(in_log("setup network 'lancap-wifi-setup' on (no home network for 180s), for 300s") == 1, "on log line");
	char *st = slurp(w.c.state_file);
	CHECK(strstr(st, "MODE=setup\nSSID=\nLAST=ok\nAT=1700000000\n") != NULL, "state file: %s", st);
	free(st);
	int64_t off = run_until(&w, M_TRY, 400);
	CHECK(off - on >= 300 && off - on <= 305, "setup network closed after %lld s (300..305)", (long long)(off - on));
	CHECK(in_log("home network (the setup time is over)") == 1, "sta log line");
	int64_t back = run_until(&w, M_SETUP, 100);
	CHECK(back - off >= 60 && back - off <= 62, "judged after %lld s (60..62)", (long long)(back - off));
	CHECK(strcmp(w.last, "fail:timeout") == 0, "no pad profile: fail:timeout, got %s", w.last);
	CHECK(in_log("home network not joined within 60s (fail:timeout)") == 1, "fail log line");
	wifi_free(&w);
}

static void s_pad_at_timeout(void)
{
	struct wifi w;
	start(&w, "not_found");
	CHECK(ap_on(&w, 300, "300", "test") == 1, "ap_on");
	int64_t until = w.until, hard = w.hard;
	CHECK(hard - until == 600, "hard limit 900 s");
	put("station", "");
	tick_at(&w, until);   /* exactly at the end, a pad joined */
	CHECK(w.mode == M_SETUP && w.until == until + 60, "a pad on it at the last second: 60 s more");
	rm("station");
	tick_at(&w, until + 59);
	CHECK(w.mode == M_SETUP, "still open");
	tick_at(&w, until + 60);
	CHECK(w.mode == M_TRY && in_log("home network (the setup time is over)"), "closed when the pad has left");
	/* the 900 s limit: a pad on it the whole time */
	CHECK(ap_on(&w, 300, "300", "test") == 1, "ap_on again");
	hard = w.hard;
	put("station", "");
	int64_t t;
	for (t = fake_now; w.mode == M_SETUP && t <= hard + 10; t += 5)
		tick_at(&w, t);
	CHECK(w.mode == M_TRY && t - 5 >= hard && t - 5 < hard + 5, "closed at the limit (%lld s past it)",
		(long long)(t - 5 - hard));
	/* the pad joins exactly when "until" is 60 s away: not yet looked at (until < t + 60 is false), next check is */
	CHECK(ap_on(&w, 300, "300", "test") == 1, "ap_on 3");
	until = w.until;
	tick_at(&w, until - 60);
	CHECK(w.until == until, "not extended at until - 60");
	tick_at(&w, until - 55);
	CHECK(w.until == until + 5, "extended at the next check");
	rm("station");
	wifi_free(&w);
}

static void s_commands_same_tick(void)
{
	struct wifi w;
	start(&w, "not_found");
	cmd(&w, "setup 45\n");
	step(&w);
	CHECK(w.mode == M_SETUP && w.forced && in_log("on (asked), for 45s"), "setup 45");
	clear_logs();
	cmd(&w, "setup 100\nsta\nbogus\n\nsta\n");
	step(&w);
	CHECK(in_log("setup network: open for 100s more") == 1 && in_log("home network (asked)") == 1 && w.mode == M_TRY,
		"extend, then close, in one tick; the second sta ignored (already trying)");
	cmd(&w, "setup 0045\n");
	step(&w);
	CHECK(in_log("on (asked), for 0045s") == 1, "the digits as written in the log");
	cmd(&w, "apply\n");   /* no profile file */
	step(&w);
	CHECK(w.mode == M_SETUP, "apply without a profile: nothing");
	char *st = slurp(w.c.cmd_file);
	CHECK(access(w.c.cmd_file, F_OK) != 0 || !*st, "command file consumed");
	free(st);
	wifi_free(&w);
}

static void s_back_during_judgement(void)
{
	struct wifi w;
	start(&w, "not_found");
	sta_on(&w, "test", NULL);
	CHECK(w.mode == M_TRY, "try");
	put("status.next", "wpa_state=COMPLETED\nmode=station\nssid=HomeNet\nip_address=192.168.77.5\n");
	clear_logs();
	tick_at(&w, w.try_until);   /* this status: not joined; any later one: joined with an address */
	char p[400];
	snprintf(p, sizeof p, "%s/log", wpa);
	/* the Perl version read the status again in fail_reason and recorded fail:no_dhcp for a joined network */
	CHECK(count_in(p, "status") == 1, "judged from one status reading (%d)", count_in(p, "status"));
	CHECK(w.mode == M_SETUP && strcmp(w.last, "fail:timeout") == 0, "not joined in that reading: fail:timeout; got %s %s",
		mode_name(w.mode), w.last);
	/* joined in the reading at the deadline: success */
	sta_on(&w, "test", NULL);
	put("status", "wpa_state=COMPLETED\nmode=station\nssid=HomeNet\nip_address=192.168.77.5\n");
	tick_at(&w, w.try_until);
	CHECK(w.mode == M_STA && strcmp(w.last, "ok") == 0, "joined at the deadline: sta, ok; got %s %s", mode_name(w.mode),
		w.last);
	wifi_free(&w);
}

static void s_late_append(void)
{
	struct wifi w;
	start(&w, "not_found");
	cmd(&w, "setup 300\n");
	step(&w);
	cmd(&w, "setup 100\n");
	int late = open(w.c.cmd_file, O_WRONLY | O_APPEND);   /* a writer that opened the file before the daemon took it */
	step(&w);
	CHECK(in_log("open for 100s more") == 1, "batch read");
	if (late >= 0) {
		if (write(late, "sta\n", 4) != 4)
			perror("late");
		close(late);
	}
	step(&w);
	CHECK(w.mode == M_TRY && in_log("home network (asked)") == 1, "a line appended after the hand-off is not lost");
	/* the next batch replaces the kept file; a late line to it still counts */
	cmd(&w, "setup 50\n");
	late = open(w.c.cmd_file, O_WRONLY | O_APPEND);
	step(&w);
	if (late >= 0) {
		if (write(late, "sta\n", 4) != 4)
			perror("late");
		close(late);
	}
	cmd(&w, "bogus\n");   /* a new batch arrives in the same tick */
	step(&w);
	CHECK(w.mode == M_TRY && in_log("home network (asked)") == 2, "late line read before the kept file is closed");
	wifi_free(&w);
}

static void s_hung_wpa_cli(void)
{
	struct wifi w;
	start(&w, "not_found");
	run_timeout_pct = 2;   /* wpa_cli 15 s -> 0.3 s */
	put("hang", "");
	struct timespec a, b;
	clock_gettime(CLOCK_MONOTONIC, &a);
	tick_at(&w, fake_now);
	clock_gettime(CLOCK_MONOTONIC, &b);
	double el = (double)(b.tv_sec - a.tv_sec) + (double)(b.tv_nsec - a.tv_nsec) / 1e9;
	CHECK(el < 3, "a hung wpa_cli costs its timeout only (%.1f s)", el);
	CHECK(in_log("did not finish in 0 s: killed") >= 1 && in_log("wpa_supplicant not reachable") == 1,
		"killed, counted as no wpa_supplicant");
	rm("hang");
	run_timeout_pct = 100;
	tick_at(&w, fake_now);
	CHECK(in_log("wpa_supplicant reachable") == 1, "reachable again");
	wifi_free(&w);
}

static void s_refused_profile(void)
{
	struct wifi w;
	start(&w, "ok");
	cmd(&w, "setup 300\n");
	step(&w);
	put("refuse_psk", "");
	new_profile(&w, "486f6d654e6574", "686f6d652d706173732d31");
	cmd(&w, "apply\n");
	step(&w);
	CHECK(in_log("pad profile not accepted by wpa_supplicant") == 1, "refused");
	/* the Perl version went on to the home network with LAST=ok and the new SSID ('return logmsg' is true) */
	CHECK(w.mode == M_SETUP && strcmp(w.last, "fail:refused") == 0 && w.pad_id == NULL && w.cur_ssid.len == 0,
		"refused: setup network stays, LAST=fail:refused, SSID unchanged; got %s %s", mode_name(w.mode), w.last);
	char *st = slurp(w.c.state_file);
	CHECK(strstr(st, "MODE=setup\nSSID=\nLAST=fail:refused\n") != NULL, "state: %s", st);
	free(st);
	CHECK(access(w.c.new_file, F_OK) != 0, "profile file removed");
	rm("refuse_psk");
	put("refuse_add", "");
	new_profile(&w, "486f6d654e6574", "686f6d652d706173732d31");
	cmd(&w, "apply\n");
	step(&w);
	CHECK(in_log("add_network failed") == 1 && w.mode == M_SETUP && w.cur_ssid.len == 0, "add_network failed: same");
	rm("refuse_add");
	wifi_free(&w);
}

static void s_apply(void)
{
	struct wifi w;
	start(&w, "ok");
	cmd(&w, "setup 300\n");
	step(&w);
	new_profile(&w, "486f6d654e6574", "686f6d652d706173732d31");
	cmd(&w, "apply\n");
	step(&w);
	CHECK(w.mode == M_TRY && w.pad_id && in_log("pad profile added (7-byte name)") == 1, "added, trying");
	char sel[64];
	snprintf(sel, sizeof sel, "select_network %s", w.pad_id ? w.pad_id : "?");
	char p[400];
	snprintf(p, sizeof p, "%s/log", wpa);
	CHECK(count_in(p, sel) == 1, "the pad's profile tried first");
	int64_t t = run_until(&w, M_STA, 10);
	CHECK(t > 0 && strcmp(w.last, "ok") == 0, "joined");
	char *st = slurp(w.c.state_file);
	CHECK(strstr(st, "MODE=sta\nSSID=486f6d654e6574\nLAST=ok\n") != NULL, "state: %s", st);
	free(st);
	CHECK(count_in(p, "psk \"home-pass-1\"") == 0, "fake log has no password");
	wifi_free(&w);
}

static void s_no_wpa(void)
{
	struct wifi w;
	start(&w, "down");
	run_until(&w, M_SETUP, 300);
	CHECK(w.mode == M_STA && in_log("wpa_supplicant not reachable (no dongle?): waiting") == 1,
		"no wpa_supplicant: said once, no setup network");
	put("home", "not_found");
	int64_t back = fake_now, on = run_until(&w, M_SETUP, 400);
	/* counted from the last check that found no wpa_supplicant (at most 10 s before it came back) */
	CHECK(on - back >= 170 && on - back <= 190, "setup network %lld s after wpa_supplicant came back",
		(long long)(on - back));
	CHECK(in_log("wpa_supplicant reachable") == 1, "reachable");
	wifi_free(&w);
}

static void s_no_psk(const char *conf)
{
	struct wifi w;
	setenv("LANCAP_PANEL_CONF", "/nonexistent", 1);
	start(&w, "not_found");
	run_until(&w, M_SETUP, 400);
	CHECK(w.mode == M_STA && in_log("no setup network: SETUP_PSK (8-63 characters) is not set") == 2,
		"no SETUP_PSK: said every 180 s (%d times in 400 s)", in_log("SETUP_PSK"));
	setenv("LANCAP_PANEL_CONF", conf, 1);
	wifi_free(&w);
}

static void s_left_over_ap(void)
{
	struct wifi w;
	start(&w, "not_found");
	cmd(&w, "setup 300\n");
	step(&w);
	put("type", "AP");
	put("addr", "10.77.0.1");
	put("no_dbus", "");
	w.pad_at = fake_now;
	int64_t t0 = fake_now;
	cmd(&w, "sta\n");
	step(&w);
	CHECK(in_log("wlan0 still an access point: restarting wpa_supplicant") == 1, "AP type left: wpa_supplicant restart");
	CHECK(in_tools("systemctl restart wpa_supplicant@wlan0") == 1 && w.pad_at == 0, "restarted, pad profile due");
	CHECK(in_tools("networkctl reconfigure wlan0") == 1 && in_tools("systemctl restart systemd-networkd") == 1,
		"no D-Bus: networkd restarted");
	CHECK(in_log("10.77.0.1 left on wlan0: removed") == 1 && in_tools("ip addr del 10.77.0.1/24 dev wlan0") == 1,
		"address removed");
	CHECK(fake_now - t0 >= 11 && fake_now - t0 <= 13, "waited 6 + 4 + 1 s (%lld)", (long long)(fake_now - t0));
	wifi_free(&w);
}

static void s_stop(void)
{
	struct wifi w;
	start(&w, "not_found");
	cmd(&w, "setup 300\n");
	step(&w);
	sm_finish(&w, "stopped");
	char p[400];
	snprintf(p, sizeof p, "%s/nets", wpa);
	CHECK(count_in(p, "mode=2") == 0 && access(w.c.state_file, F_OK) != 0 && in_log("lancap-wifi: stopped\n") == 1,
		"stop: setup network out, state removed");
	wifi_free(&w);
}

int main(int argc, char **argv)
{
	if (argc < 3) {
		fprintf(stderr, "usage: test_sm <wifi/tests dir> <fake_wpa_cli.pl>\n");
		return 2;
	}
	char tmpl[] = "/tmp/lw-test-sm.XXXXXX", path[1024], conf[300], v[600];
	if (!mkdtemp(tmpl))
		return 2;
	snprintf(dir, sizeof dir, "%s", tmpl);
	snprintf(wpa, sizeof wpa, "%s/wpa", dir);
	snprintf(logf, sizeof logf, "%s/wifi.log", dir);
	mkdir(wpa, 0700);
	snprintf(v, sizeof v, "%s/run", dir);
	mkdir(v, 0700);
	setenv("LANCAP_WIFI_RUN", v, 1);
	snprintf(conf, sizeof conf, "%s/lancap.conf", dir);
	FILE *f = fopen(conf, "w");
	fprintf(f, "WIFI_FILE=%s/wifi.conf\n", dir);
	fclose(f);
	setenv("LANCAP_CONF", conf, 1);
	setenv("LANCAP_LOCAL_CONF", "/nonexistent", 1);
	snprintf(conf, sizeof conf, "%s/panel.conf", dir);
	f = fopen(conf, "w");
	fputs("SETUP_PSK=setup-test-pass1\n", f);
	fclose(f);
	setenv("LANCAP_PANEL_CONF", conf, 1);
	unsetenv("LANCAP_WIFI_FAST");
	setenv("FAKE_WPA", wpa, 1);
	setenv("FAKE_PERL", argv[2], 1);
	snprintf(v, sizeof v, "%s/bin/wpa_cli", argv[1]);
	setenv("LANCAP_WPA_CLI", v, 1);
	snprintf(path, sizeof path, "%s/bin:%s", argv[1], getenv("PATH") ? getenv("PATH") : "/usr/bin:/bin");
	setenv("PATH", path, 1);
	log_fd = open(logf, O_RDWR | O_CREAT | O_TRUNC | O_APPEND, 0600);
	int saved = dup(2);
	dup2(log_fd, 2);

	s_setup_after();
	s_pad_at_timeout();
	s_commands_same_tick();
	s_back_during_judgement();
	s_late_append();
	s_hung_wpa_cli();
	s_refused_profile();
	s_apply();
	s_no_wpa();
	s_no_psk(conf);
	s_left_over_ap();
	s_stop();

	dup2(saved, 2);
	if (check_fails) {
		char *l = slurp(logf);
		printf("--- last daemon log\n%s", l);
		free(l);
	}
	run_cmd((char *const[]){ "rm", "-rf", dir, NULL }, 10000, RUN_INHERIT, NULL);
	return CHECK_DONE("test_sm");
}
