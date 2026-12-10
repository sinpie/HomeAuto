/*
 * lancap-wifi: the Wi-Fi setup network (LANcap/ebyte/WIFI_SETUP.md). C port of rootfs/overlay/usr/local/sbin/lancap-wifi
 * (the Perl version stays the reference: same settings, commands, files, log lines and timers; timers on a monotonic
 * clock).
 *
 * When LANcap cannot join the home network for SETUP_AFTER s it opens its own network SETUP_SSID (WPA2, SETUP_PSK) on
 * 2.4 GHz, 10.77.0.1/24 with a DHCP server (networkd). A pad joins and hands over a profile on the pad link
 * (lancap-events: WIFI|BEGIN ... WIFI|APPLY -> "apply"). Setup network SETUP_AP_SEC s (longer while a pad is joined, at
 * most 900 s in one go), then the home network for STA_TRY s, and so on. The setup network lives only inside the running
 * wpa_supplicant (never in its file) and is removed at start, at stop and by "lancap-wifi cleanup" (ExecStopPost).
 *
 *   lancap-wifi                       the daemon (lancap-wifi.service)
 *   lancap-wifi cleanup               setup network out, every profile enabled (also after a crash)
 *   lancap-wifi setup <s> | sta | apply   a command for the running daemon (root; lancap-ctl wifi ...)
 *
 * Modules: config (settings), run (commands with timeouts), wpa / wpa_parse (wpa_cli), net_parse / netcfg (iw, ip,
 * networkd), profile (the pad's profile), sm (state machine), cmdq (command file), state (state file), log, clock.
 */
#include "clock.h"
#include "cmdq.h"
#include "sm.h"
#include "wifi.h"

#include <signal.h>
#include <string.h>
#include <unistd.h>

static volatile sig_atomic_t stop;

static void on_signal(int sig)
{
	(void)sig;
	stop = 1;
}

int main(int argc, char **argv)
{
	struct wifi w;
	wifi_init(&w);
	if (argc > 1 && strcmp(argv[1], "cleanup") == 0) {   /* ExecStopPost (also after a crash) */
		sm_finish(&w, NULL);
		wifi_free(&w);
		return 0;
	}
	if (argc > 1 && cmdq_is_command(argv[1])) {
		int rc = cmdq_client(&w.c, argc - 1, argv + 1);
		wifi_free(&w);
		return rc;
	}
	unlink(w.c.cmd_file);
	sm_start(&w);
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = on_signal;   /* no SA_RESTART: the loop's sleep ends at once */
	sigemptyset(&sa.sa_mask);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	while (!stop) {
		clock_sleep_ms(1000);
		int64_t t = clock_now();
		cmdq_process(&w, t);
		sm_tick(&w, t);
	}
	sm_finish(&w, "stopped");
	wifi_free(&w);
	return 0;
}
