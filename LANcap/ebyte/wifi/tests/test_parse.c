/* test_parse.c: the parsers against the Perl version's patterns (vectors checked with perl 5.34). */
#include "../cmdq.h"
#include "../config.h"
#include "../net_parse.h"
#include "../profile.h"
#include "../wpa_parse.h"
#include "check.h"

#include <stdlib.h>
#include <string.h>

int check_fails, check_count;

#define S(x) (x), (sizeof(x) - 1)

static void test_config(void)
{
	struct kvlist m = { 0 };
	const char text[] = "SETUP_AFTER=3\n  WLAN_IF=wlan1 # c\nSETUP_SSID=\"my net\"\nKEY=a#b\nX_Y=1=2\nlower=x\n"
			    "QA=\"abc\"\nQB=\"abc\nQ1=x\nSETUP_PSK=\"ab#cd\"ef gh\"  \r\nSETUP_FREQ=007\nSETUP_AP_SEC=5x\n";
	cfg_parse_text(S(text), &m);
	CHECK(strcmp(kv_get(&m, "SETUP_AFTER"), "3") == 0, "SETUP_AFTER");
	CHECK(strcmp(kv_get(&m, "WLAN_IF"), "wlan1") == 0, "WLAN_IF");
	CHECK(strcmp(kv_get(&m, "SETUP_SSID"), "") == 0, "quoted with a space -> empty");
	CHECK(strcmp(kv_get(&m, "KEY"), "a") == 0, "# ends the value");
	CHECK(strcmp(kv_get(&m, "X_Y"), "1=2") == 0, "= in the value");
	CHECK(kv_get(&m, "lower") == NULL && kv_get(&m, "Q1") == NULL, "lowercase or digit in the key: ignored");
	CHECK(strcmp(kv_get(&m, "QA"), "abc") == 0, "quoted");
	CHECK(strcmp(kv_get(&m, "QB"), "") == 0, "unclosed quote -> empty");
	CHECK(strcmp(kv_get(&m, "SETUP_PSK"), "ab#cd\"ef gh") == 0, "SETUP_PSK verbatim: %s", kv_get(&m, "SETUP_PSK"));
	CHECK(cfg_num(&m, "SETUP_FREQ", 2437, 2412) == 2437, "007 < min -> default");
	CHECK(cfg_num(&m, "SETUP_FREQ", 2437, 1) == 7, "007 -> 7");
	CHECK(cfg_num(&m, "SETUP_AP_SEC", 300, 60) == 300, "5x -> default");
	CHECK(cfg_num(&m, "NONE", 60, 20) == 60, "unset -> default");
	CHECK(cfg_num(&m, "SETUP_AFTER", 180, 30) == 180 && cfg_num(&m, "SETUP_AFTER", 180, 1) == 3, "minimum");
	const char t2[] = "SETUP_PSK=  x y  \nSETUP_AFTER=40\n";
	cfg_parse_text(S(t2), &m);
	CHECK(strcmp(kv_get(&m, "SETUP_PSK"), "  x y") == 0, "leading spaces kept");
	CHECK(cfg_num(&m, "SETUP_AFTER", 180, 30) == 40, "a later file wins");
	const char t3[] = "SETUP_PSK=\"\nX=\n";
	cfg_parse_text(S(t3), &m);
	CHECK(strcmp(kv_get(&m, "SETUP_PSK"), "\"") == 0, "one quote stays");
	CHECK(kv_get(&m, "X") && !*kv_get(&m, "X"), "X= -> set, empty");
	kv_free(&m);
}

static void test_networks(void)
{
	struct netlist nl = { 0 };
	const char out[] = "network id / ssid / bssid / flags\n0\tImageNet\tany\t\n1\tlancap-wifi-setup\tany\t[DISABLED]\n"
			   "2\tA\\tB\tany\t[CURRENT]\textra\n3\tnoflags\tany\nx\tbad\tany\t\n4\tnotab\n5\t\tany\t[X]";
	netlist_parse(S(out), &nl);
	CHECK(nl.n == 5, "5 networks, got %zu", nl.n);
	if (nl.n == 5) {
		CHECK(strcmp(nl.v[0].id, "0") == 0 && strcmp(nl.v[0].flags, "") == 0, "0");
		CHECK(strcmp(nl.v[1].ssid, "lancap-wifi-setup") == 0 && strcmp(nl.v[1].flags, "[DISABLED]") == 0, "1");
		CHECK(strcmp(nl.v[2].ssid, "A\\tB") == 0 && strcmp(nl.v[2].flags, "[CURRENT]\textra") == 0, "2");
		CHECK(strcmp(nl.v[3].id, "3") == 0 && strcmp(nl.v[3].flags, "") == 0, "3: no flags field");
		CHECK(strcmp(nl.v[4].id, "5") == 0 && nl.v[4].ssid_len == 0, "5: empty ssid");
	}
	netlist_free(&nl);
	netlist_parse("", 0, &nl);
	CHECK(nl.n == 0, "empty output");
}

static void test_status(void)
{
	struct kvlist s = { 0 };
	const char out[] = "wpa_state=COMPLETED\nssid=Home\\x20Net\nip_address=1.2.3.4\nbad line\n=x\nmode=station\n"
			   "wpa_state=SCANNING\nk-y=1";
	status_parse(S(out), &s);
	CHECK(strcmp(kv_get(&s, "wpa_state"), "SCANNING") == 0, "a later key wins");
	CHECK(strcmp(kv_get(&s, "ssid"), "Home\\x20Net") == 0, "ssid raw");
	CHECK(kv_get(&s, "k-y") == NULL && kv_get(&s, "") == NULL, "non-word keys ignored");
	kv_free(&s);
	status_parse(S("FAIL\n"), &s);
	CHECK(s.n == 0, "no key=value: not reachable");
	status_parse("", 0, &s);
	CHECK(s.n == 0, "empty");
}

static void test_unescape(void)
{
	struct buf b = { 0 };
	const char in[] = "a\\x41\\\\\\\"\\n\\q\\x4g\\";
	const char want[] = "aA\\\"\n\\q\\x4g\\";
	wpa_unescape(S(in), &b);
	CHECK(bytes_eq(b.p, b.len, S(want)), "unescape: %s", b.p);
	wpa_unescape(S("\\\\x41"), &b);
	CHECK(bytes_eq(b.p, b.len, S("\\x41")), "\\\\x41 -> \\x41");
	wpa_unescape(S("\\x00\\e\\r\\t"), &b);
	CHECK(bytes_eq(b.p, b.len, "\0\033\r\t", 4), "NUL, ESC, CR, TAB");
	buf_free(&b);
}

static void test_answers(void)
{
	char *id = NULL;
	CHECK(parse_net_id(S("12\n"), &id) && strcmp(id, "12") == 0, "12");
	free(id);
	id = NULL;
	CHECK(parse_net_id(S("7 \r\n"), &id) && strcmp(id, "7") == 0, "7 + spaces");
	free(id);
	id = NULL;
	CHECK(!parse_net_id(S("12\nfoo"), &id) && !parse_net_id(S("FAIL\n"), &id) && !parse_net_id("", 0, &id), "bad ids");
	CHECK(out_ok(S("OK\n")) && !out_ok(S("FAIL\n")) && !out_ok(S(" OK")) && !out_ok("", 0), "OK");
	CHECK(is_pad_tag(S("\"lancap_pad\"")) && is_pad_tag(S("\"lancap_pad\"\n")), "tag");
	CHECK(!is_pad_tag(S("\"lancap_pad\" x")) && !is_pad_tag(S("lancap_pad")) && !is_pad_tag(S("FAIL\n")), "not tag");
	const char scan[] = "bssid / frequency / signal level / flags / ssid\n00:11\t2437\t-50\t[WPA2]\tHomeNet\n";
	CHECK(scan_has_ssid(S(scan), S("HomeNet")) && !scan_has_ssid(S(scan), S("Home")), "scan");
	CHECK(!scan_has_ssid(S("a\tb\tc\td\t\n"), "", 0), "trailing empty field dropped (Perl split)");
	CHECK(scan_has_ssid(S("a\tb\tc\td\t\tx\n"), "", 0), "empty fifth field before another");
	CHECK(scan_has_ssid(S("a\tb\tc\td\tN\textra"), S("N")), "sixth field");
}

static void test_iw_ip(void)
{
	const char *t;
	size_t n;
	CHECK(iw_type(S("Interface wlan0\n\tifindex 3\n\ttype managed\n"), &t, &n) && n == 7 && !memcmp(t, "managed", 7),
		"managed");
	CHECK(iw_type(S("\tsubtype x\n\ttype AP"), &t, &n) && n == 2 && !memcmp(t, "AP", 2), "\\b before type");
	CHECK(iw_type(S("type \n type managed"), &t, &n) && n == 7, "empty first type");
	CHECK(!iw_type(S("xtype AP"), &t, &n) && !iw_type("", 0, &t, &n), "no type");
	CHECK(iw_has_station(S("Station 02:00:00:00:00:01 (on wlan0)\n")), "station");
	CHECK(iw_has_station(S("foo\nStation x")), "station on a later line");
	CHECK(!iw_has_station(S(" Station x")) && !iw_has_station(S("xStation ")) && !iw_has_station("", 0), "no station");
	CHECK(ip_has_setup_addr(S("3: wlan0    inet 10.77.0.1/24 brd 10.77.0.255 scope global wlan0")), "10.77.0.1");
	CHECK(!ip_has_setup_addr(S("3: wlan0    inet 10.77.0.10/24")), "10.77.0.10 is not it");
}

static void test_profile(void)
{
	struct buf s = { 0 }, p = { 0 };
	CHECK(profile_parse(S("SSID=486f6d65\nPSK=3132333435363738\n"), &s, &p) && !strcmp(s.p, "486f6d65")
		&& bytes_eq(p.p, p.len, S("12345678")), "valid");
	CHECK(!profile_parse(S("SSID=486F6D65\nPSK=3132333435363738\n"), &s, &p), "uppercase hex");
	CHECK(profile_parse(S("SSID=486f6d65  \r\nPSK=3132333435363738"), &s, &p), "trailing spaces, no final newline");
	CHECK(!profile_parse(S("SSID=486f\nPSK=31323334353637\n"), &s, &p), "7-character password");
	CHECK(profile_parse(S("SSID=4142\nPSK=31323334353637380a\n"), &s, &p) && p.len == 9, "8 + \\n: Perl $ allows it");
	CHECK(!profile_parse(S("SSID=414\nPSK=3132333435363738\n"), &s, &p), "odd SSID");
	CHECK(profile_parse(S("SSID=4142\nSSID=zz\nPSK=3132333435363738\n"), &s, &p) && !strcmp(s.p, "4142"),
		"a bad line does not override");
	char big[200] = "SSID=4142\nPSK=";
	for (int i = 0; i < 64; i++)
		strcat(big, "61");   /* 64 x 'a': hex PSK */
	CHECK(profile_parse(big, strlen(big), &s, &p) && p.len == 64, "64 hex digits");
	CHECK(!profile_parse(S("PSK=3132333435363738\n"), &s, &p), "no SSID");
	buf_free(&s);
	buf_free(&p);
	char x[70];
	memset(x, 'a', sizeof x);
	CHECK(psk_printable(S("abcdefgh")) && !psk_printable(S("abcdefg")) && psk_printable(x, 63) && !psk_printable(x, 64),
		"printable 8-63");
	CHECK(psk_printable(S("abcdefgh\n")) && !psk_printable(S("abc\001defgh")) && !psk_printable("", 0), "printable edges");
	CHECK(psk_hex64(x, 64) && !psk_hex64(x, 63) && !psk_hex64(x, 65), "hex64");
	x[64] = '\n';
	CHECK(psk_hex64(x, 65), "hex64 + \\n");
}

static void test_commands(void)
{
	long long sec;
	char t[32];
	CHECK(cmd_setup_secs(S("setup 45"), 0, &sec, t, sizeof t) && sec == 45 && !strcmp(t, "45"), "45");
	CHECK(cmd_setup_secs(S("setup 0045"), 0, &sec, t, sizeof t) && sec == 45 && !strcmp(t, "0045"), "0045 as written");
	CHECK(cmd_setup_secs(S("setup 5"), 0, &sec, t, sizeof t) && sec == 30 && !strcmp(t, "30"), "min 30");
	CHECK(cmd_setup_secs(S("setup 1"), 1, &sec, t, sizeof t) && sec == 2, "FAST min 2");
	CHECK(cmd_setup_secs(S("setup 901"), 0, &sec, t, sizeof t) && sec == 900 && !strcmp(t, "900"), "max 900");
	CHECK(cmd_setup_secs(S("setup 99999999999999999999"), 0, &sec, t, sizeof t) && sec == 900, "huge");
	CHECK(cmd_setup_secs(S("setup 0000"), 0, &sec, t, sizeof t) && sec == 30, "zero");
	CHECK(!cmd_setup_secs(S("setup "), 0, &sec, t, sizeof t) && !cmd_setup_secs(S("setup 4a"), 0, &sec, t, sizeof t)
		&& !cmd_setup_secs(S("setup  5"), 0, &sec, t, sizeof t) && !cmd_setup_secs(S("setup 5\r"), 0, &sec, t, sizeof t),
		"not setup lines");
	CHECK(cmdq_is_command("sta") && cmdq_is_command("sta\n") && cmdq_is_command("setup") && !cmdq_is_command("stax")
		&& !cmdq_is_command("cleanup"), "client words");
}

int main(void)
{
	test_config();
	test_networks();
	test_status();
	test_unescape();
	test_answers();
	test_iw_ip();
	test_profile();
	test_commands();
	return CHECK_DONE("test_parse");
}
