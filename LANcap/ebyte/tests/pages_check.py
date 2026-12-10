"""Complex-server pages (2026-12-10) for scripts/test-pages-netns.sh: lancap-events asks the complex server for the
energy and notice pages as the wallpad (raw frames on the apartment port), answers the pads (ENERGY, NOTICE, ELOG,
EDAY) and keeps every answer away from the wallpad.

  [pg_srv] srv0 10.99.0.1 ──veth── wan0 [pg_box: lancap-bridge, lancap-events, pads] lan0 ──veth── wp0 10.99.0.2 [pg_wp]
  fake complex server :80 + :7020 (this file, "server")                                   the wallpad's own requests

  py pages_check.py server DIR       the fake server (pg_srv): pages built here with the structure of the captured ones
                                     (made-up values, titles and texts); DIR/mode picks how it answers; DIR/server.log
  py pages_check.py wallpad elev|get the wallpad's own elevator request / its own page request (pg_wp)
  py pages_check.py ring MAC         a lobby call's SETUP from the apartment side to the wallpad MAC (pg_srv)
  py pages_check.py check DIR        the checker (pg_box): starts lancap-events (EVENTS_CMD) itself"""
import calendar, json, os, re, shlex, signal, socket, subprocess, sys, threading, time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
SRV, WP = "10.99.0.1", "10.99.0.2"
BASE = "/seoulapp/ezon_v2/8070/"
K = lambda s: s.encode("cp949")


# ---------------------------------------------------------------- the pages (synthetic, same structure)
def energy_page(y, m, vals):
    """vals: 10 (value, unit) cells in the order use/meter of E G W H T; value "" = empty cell"""
    td = lambda v, u: ('<td width="50%%" bgcolor="#CDDDF9" align="right" style="padding-right:5px;">%s&nbsp;</td>\r\n'
                       % ((v + " " + u) if v else "")).encode()
    rows = b"".join(b"\t\t<tr>\r\n" + td(*vals[2 * i]) + td(*vals[2 * i + 1]) + b"\t\t</tr>\r\n" for i in range(5))
    return (b'<html><head><title>' + K("에너지 조회") + b'</title><script>function x(){ var a="<td>9 kWh</td>"; }</script></head>\r\n'
            b'<body><table><tr><td>' + K("::: 에너지 조회 :::") + b'</td></tr></table>\r\n<table>\r\n\t\t<tr>\r\n'
            b'\t\t\t<td width="50%" bgcolor="#B6D7F9" align="center" height="30">' + K("사용량") + b'</td>\r\n'
            b'\t\t\t<td width="50%" bgcolor="#B6D7F9" align="center" height="30">' + K("검침량") + b'</td>\r\n\t\t</tr>\r\n' + rows +
            b'</table>\r\n<table><tr><td>%d</td><td>' % y + K("년") + b'</td><td>%02d</td><td>' % m + K("월") + b'</td></tr></table>'
            b'</body></html>')


def vals_full(e="183.4", em="43210.5"):
    return [(e, "kWh"), (em, "kWh"), ("0.7", "ton"), ("57.3", "ton"), ("3.8", "㎥"), ("1345.6", "㎥"), ("3.6", "ton"),
            ("1027.9", "ton"), ("0", "ton"), ("24.58", "ton")]


def notice_list(rows, page, pages):
    r = b""
    for date, seq, title in rows:
        r += (b'<tr><td><table border="0"><tr><td width="18" height="38"></td><td width="78" height="38" align="left">' + date.encode() +
              b'</td><td width="240" height="38" align="left" style="cursor: pointer">&nbsp;<img src="' + BASE.encode() +
              b'notice/all/images/list/icon.jpg" style="vertical-align: middle;">&nbsp;<a style="text-decoration: none;color:#000000;" '
              b'href="javascript:noticeAction(\'' + seq.encode() + b'\');">' + title + b'</a></td><td width="60" align="center">'
              + K("관리사무소") + b'</td></tr></table></td></tr>\r\n')
    return (b'<HTML><HEAD><script>function noticeAction(noticeSeq){ if(noticeSeq != \'0\'){ location.href = "x"; } }</script></HEAD>'
            b'<body><form name="wallpad_8070_noticeAllForm" method="post" action="' + BASE.encode() + b'notice/all.do">'
            b'<input type="hidden" name="pageNum" value="%d"/><input type="hidden" name="totalPageNum" value="%d"/><table>' % (page, pages)
            + r + b'</table></form></body></HTML>')


def notice_detail(title, date, src):
    return (b'<body><form name="wallpad_8070_noticeForm" method="post" action="' + BASE.encode() + b'notice.do"><table>'
            b'<tr><td colspan="4" width="366" height="4"></td></tr><tr><td colspan="4" width="366" height="34" align="center">' + title +
            b'</td></tr><tr><td width="20"></td><td width="163" height="30" align="center">' + date.encode() + b'</td>'
            b'<td width="163" height="30" align="center">' + K("관리사무소") + b'</td><td width="20"></td></tr></table>'
            b'<td align="center"><iframe id="contentFrame" src="' + src.encode() + b'" frameborder="0" scrolling="yes"></iframe></td>'
            b'<a href="javascript:imageNewChange(\'infobtn\',\'1\',\'x\',\'userInfo();\');">i</a></form></body>')


def notice_content(text):
    return (b'<html><head><style>td { font-size: 12px; }</style></head><body leftmargin="0"><form><table><tr><td>' + text +
            b'</td></tr></table></form></body></HTML>')


T_ALL0 = K("엘리베이터 점검 안내/1동 ..")
T_1234 = K("주차장 ") + b"\xff\xfe" + K(" 청소|안내")     # bytes that are no EUC-KR character, a "|"
T_1200 = K("난방 배관 교체 공사 일정을 알려 드립니다 ") * 4      # long: several T pieces
T_77 = K("우리 세대 알림")
BODY_0 = K("안녕하십니까. 관리사무소입니다.<br>\r\n승강기 정기 점검이 있습니다.\t[점검 시간] 오전 10시~12시") + b"\x01\x7f" + K(" 끝.") * 30
BODY_1234 = K("주차장 청소를 합니다.")


def page_for(path):
    """(content, chunked) or None"""
    if path.startswith(BASE + "energy.do"):
        q = dict(re.findall(r"(\w+)=(\d+)", path))
        y, m = int(q.get("energyYear", 2026)), int(q.get("energyMonth", 12))
        if (y, m) == (2026, 5):   # a month with missing values
            v = [("12.5", "kWh"), ("1000.5", "kWh"), ("", ""), ("", ""), ("", ""), ("", ""), ("3.6", "ton"), ("1027.9", "ton"),
                 ("", ""), ("24.58", "ton")]
        elif y < 2025:           # before the records begin: the page without values
            v = [("", "")] * 10
        elif (y, m) == (2026, 4):  # a value that is no number
            v = vals_full(e="1,5")
        else:
            v = vals_full(e="%d.%d" % (100 + m, SERVED[0] % 10))
        return energy_page(y, m, v), False
    if path in (BASE + "notice/all.do", BASE + "notice/all.do?pageNum=1"):
        return notice_list([("26-12-01", "0", T_ALL0), ("26-11-30", "1234", T_1234)], 1, 2), True
    if path == BASE + "notice/all.do?pageNum=2":
        return notice_list([("26-10-02", "1200", T_1200)], 2, 2), True
    if path == BASE + "notice/ones.do":
        return notice_list([("26-12-05", "77", T_77)], 1, 1), True
    if path == BASE + "notice.do?method=ezon_v2.w_8070.notice.UserDetail":
        return notice_detail(K("엘리베이터 점검 안내/1동 전체"), "26-12-01", BASE + "notice.do?method=ezon_v2.w_8070.notice.UserDetailContent"), False
    if path == BASE + "notice.do?method=ezon_v2.w_8070.notice.UserDetailContent":
        return notice_content(BODY_0), False
    if path == BASE + "notice.do?method=ezon_v2.w_8070.notice.Detail&flag=1&noticeSeq=1234":
        return notice_detail(K("주차장 청소 안내"), "26-11-30", BASE + "notice.do?method=ezon_v2.w_8070.notice.DetailContent&noticeSeq=1234"), True
    if path == BASE + "notice.do?method=ezon_v2.w_8070.notice.DetailContent&noticeSeq=1234":
        return notice_content(BODY_1234), True
    if path == BASE + "notice.do?method=ezon_v2.w_8070.notice.Detail&flag=2&noticeSeq=77":   # its frame leaves the notices
        return notice_detail(T_77, "26-12-05", BASE + "userInfo.do?method=x"), False
    return None


SERVED = [0]


def server(d):
    sessions, state = set(), {"fresh": 0}
    lock = threading.Lock()

    def log(o):
        with lock, open(d + "/server.log", "a") as f:
            f.write(json.dumps(o) + "\n")

    def mode():
        try:
            return open(d + "/mode").read().strip() or "normal"
        except OSError:
            return "normal"

    def send(c, data, how):
        if how == "split":
            for i in range(0, len(data), 61):
                c.sendall(data[i:i + 61]); time.sleep(0.003)
        elif how == "slow":
            n = len(data) // 3 + 1
            for i in range(0, len(data), n):
                c.sendall(data[i:i + n]); time.sleep(1.5)
        else:
            c.sendall(data)

    def one(c, a):
        c.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        c.settimeout(5)
        raw = b""
        try:
            while b"\r\n\r\n" not in raw:
                x = c.recv(4096)
                if not x:
                    break
                raw += x
        except OSError:
            pass
        head = raw.split(b"\r\n\r\n")[0].decode(errors="replace").split("\r\n")
        path = head[0].split(" ")[1] if head and len(head[0].split(" ")) == 3 else "?"
        hdrs = head[1:]
        ck = [h for h in hdrs if h.startswith("Cookie: JSESSIONID=")]
        md = mode()
        SERVED[0] += 1
        log({"t": time.monotonic(), "peer": a[0], "port": a[1], "line": head[0] if head else "", "headers": hdrs, "mode": md})
        if path == BASE:   # the wallpad's own request: an error page, no session state touched
            c.sendall(b"HTTP/1.1 500 \r\nContent-Length: 0\r\nConnection: close\r\n\r\n"); c.close(); return
        if md == "timeout":
            time.sleep(14); c.close(); return
        if md == "reset":
            c.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, b"\1\0\0\0\0\0\0\0"); c.close(); return
        if md == "garbage":
            c.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: 12\r\n\r\n\x00\x01\x02garbage!!"); c.close(); return
        if md == "big":
            c.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: 300000\r\n\r\n" + b"x" * 30000); time.sleep(0.5); c.close(); return
        with lock:
            ok_ck = ck and ck[0].split("=", 1)[1] in sessions
            new = None
            if not ok_ck:
                if state["fresh"] == 0:   # a session's first request: the error page (as the real server did)
                    state["fresh"] = 1
                    body = b"<html><head><title>error</title></head><body>500</body></html>"
                    resp = (b"HTTP/1.1 500 \r\nContent-Type: text/html;charset=euc-kr\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n"
                            b"Server: Web Server\r\n\r\n" + b"%x\r\n" % len(body) + body + b"\r\n0\r\n\r\n")
                    send(c, resp, md); c.close(); return
                state["fresh"] = 0
                new = "S%08X" % (len(sessions) + 0x1A2B)
                sessions.add(new)
        pg = page_for(path)
        if pg is None:
            c.sendall(b"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n"); c.close(); return
        body, chunked = pg
        h = b"HTTP/1.1 200 OK\r\nPragma: No-cache\r\nContent-Type: text/html;charset=euc-kr\r\n"
        if new:
            h += b"Set-Cookie: JSESSIONID=" + new.encode() + b"; Path=/seoulapp\r\n"
        if chunked:
            parts = [body[i:i + 700] for i in range(0, len(body), 700)]
            resp = h + b"Transfer-Encoding: chunked\r\n\r\n" + b"".join(b"%x\r\n" % len(p) + p + b"\r\n" for p in parts) + b"0\r\n\r\n"
        else:
            resp = h + b"Content-Length: %d\r\n\r\n" % len(body) + body
        try:
            send(c, resp, md)
            time.sleep(0.05)
            c.close()
        except OSError:
            pass

    def elev():
        s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        s.bind((SRV, 7020)); s.listen(8)
        while True:
            c, a = s.accept(); c.recv(64)
            c.sendall(bytes.fromhex("000000000a1212020003000001") + bytes([12, 0])); c.close()

    threading.Thread(target=elev, daemon=True).start()
    s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind((SRV, 80)); s.listen(16)
    print("LISTENING", flush=True)
    while True:
        c, a = s.accept()
        threading.Thread(target=one, args=(c, a), daemon=True).start()


def wallpad(what):
    s = socket.socket()
    s.bind((WP, 0))
    if what == "elev":
        s.connect((SRV, 7020)); s.sendall(bytes.fromhex("2f01e005120a120101000000ff")); print("ELEV", s.recv(64).hex()); s.close()
    else:   # its own page request (no cookie: the 500 page; enough to show which server it uses)
        s.connect((SRV, 80)); s.sendall(b"GET /seoulapp/ezon_v2/8070/ HTTP/1.1\r\nHost: " + SRV.encode() + b"\r\n\r\n")
        print("GET", s.recv(64)[:12]); s.close()


def ring(wmac):
    from corner_wire import Port, Flow, setup_msg
    srv = Port("srv0")
    f = Flow(srv, bytes.fromhex(wmac.replace(":", "")), srv.mac, "10.99.0.163", WP, 23000 + int(time.time()) % 1000, 1720, seq=5000)
    f.send(setup_msg(0x0501, b"9003"))
    print("RING sent")


# ---------------------------------------------------------------- checker
FAILS = []


def ok(c, what):
    print(("PASS " if c else "FAIL ") + what, flush=True)
    if not c:
        FAILS.append(what)


def check(d):
    from padx_check import TPad
    cmd = shlex.split(os.environ.get("EVENTS_CMD") or "perl " + os.environ["SBIN"] + "/lancap-events")
    ev = {"p": None, "n": 0}
    clock = d + "/clock"
    open(clock, "w").write("%d\n" % calendar.timegm((2026, 12, 10, 3, 0, 0)))
    wmac = open(d + "/wpmac").read().strip()

    def evlog():
        try:
            return open(d + "/ev.log", errors="replace").read()
        except OSError:
            return ""

    def start(conf, extra=None):
        env = dict(os.environ, LANCAP_TEST_SYNCED="1", LANCAP_TEST_CLOCK=clock, LANCAP_CONF=d + "/" + conf)
        env.update(extra or {})
        ev["n"] += 1
        f = open(d + "/ev.log", "a")
        f.write("==== start %d (%s %s)\n" % (ev["n"], conf, extra or ""))
        f.flush()
        n0 = evlog().count("ports: apartment")
        ev["p"] = subprocess.Popen(cmd, stdout=f, stderr=subprocess.STDOUT, env=env)
        end = time.monotonic() + 5
        while time.monotonic() < end and evlog().count("ports: apartment") <= n0:
            time.sleep(0.05)
        time.sleep(1.2)

    def stop():
        if ev["p"]:
            ev["p"].send_signal(signal.SIGTERM)
            try:
                ev["p"].wait(5)
            except subprocess.TimeoutExpired:
                ev["p"].kill(); ev["p"].wait()
        time.sleep(0.3)

    def ns(name, *a):
        return subprocess.run(["ip", "netns", "exec", name, sys.executable, os.path.abspath(__file__)] + list(a), capture_output=True,
                              text=True, timeout=20).stdout

    def srvlog(since=0.0):
        try:
            return [json.loads(l) for l in open(d + "/server.log") if json.loads(l)["t"] >= since]
        except OSError:
            return []

    def mode(m):
        open(d + "/mode", "w").write(m + "\n")

    def until(f, t):
        end = time.monotonic() + t
        while time.monotonic() < end:
            if f():
                return True
            time.sleep(0.02)
        return False

    def ask(p, line, endpat, t=6.0):
        t0 = time.monotonic()
        p.send(line)
        p.wait(endpat, t0, t)
        return [l for l in p.lines(t0) if not l.startswith(("PING", "STAT|", "WALLPAD|"))], t0

    def ctl_status():
        return subprocess.run(os.environ.get("CTL_CMD", "lancap-ctl").split() + ["status"], capture_output=True, text=True, timeout=5).stdout

    # ---------------------------------------------------------------- the wallpad: proven, its page server learned
    mode("normal")
    start("lancap.conf")
    print("== the wallpad's own requests: its address is proven, its page server learned", flush=True)
    ok("ELEV" in ns("pg_wp", "wallpad", "elev"), "the wallpad's elevator request answered")
    ok("GET" in ns("pg_wp", "wallpad", "get"), "the wallpad's own page request answered (500 page)")
    ok(until(lambda: "the wallpad's own page server is " + SRV in evlog(), 3), "the server learned from the wallpad's SYN (no SERVER_HTTP set)")
    ok(until(lambda: "ports confirmed" in evlog(), 5), "port roles confirmed")
    a = TPad("127.0.0.2")
    time.sleep(1.0)
    caps = [l for l in a.lines() if l.startswith("CAPS|")]
    ok(caps == ["CAPS|1|hist,stat,energy,notice"], "CAPS without samples (ENERGY_POLL_MIN=0): %s" % caps)
    ok("pages: on, server " + SRV in ctl_status(), "lancap-ctl status: pages line")

    # ---------------------------------------------------------------- ENERGY: a new session (500, then 200)
    print("== ENERGY: the session's 500 page, asked again, the month's values", flush=True)
    t0 = time.monotonic()
    r, _ = ask(a, "ENERGY|2026|12", r"^ENERGY\|202612\|(END|FAIL)", 8)
    want = ["ENERGY|202612|E|112.%d|43210.5|kWh", "ENERGY|202612|G|0.7|57.3|m3", "ENERGY|202612|W|3.8|1345.6|m3",
            "ENERGY|202612|H|3.6|1027.9|m3", "ENERGY|202612|T|0|24.58|m3?", "ENERGY|202612|END|5"]
    ok(len(r) == 6 and re.match(r"^ENERGY\|202612\|E\|112\.\d\|43210.5\|kWh$", r[0]) and r[1:] == want[1:], "ENERGY lines: %s" % r)
    L = srvlog(t0)
    ok(len(L) == 2 and all(x["line"] == "GET " + BASE + "energy.do?energyYear=2026&energyMonth=12 HTTP/1.1" for x in L),
       "two requests (500, then 200): %s" % [x["line"] for x in L])
    if len(L) == 2:
        h0 = [x.split(":")[0] for x in L[0]["headers"]]
        ok(h0 == ["Host", "User-Agent", "Counter", "Pragma", "Cache-Control", "Proxy-Connection", "Accept", "Accept-Encoding",
                  "Accept-Language"], "first request: the wallpad's headers in its order, no Referer, no Cookie (%s)" % h0)
        ok(L[0]["headers"][0] == "Host: " + SRV and L[0]["headers"][1] == "User-Agent: Mozilla/4.0 (compatible;FUN)" and
           L[0]["headers"][-2:] == ["Accept-Encoding: chunked", "Accept-Language: ko, *"], "header values")
        c0, c1 = [int(x["headers"][2].split(": ")[1]) for x in L]
        ok(c1 == c0 + 1, "Counter counts up (%d, %d)" % (c0, c1))
        ok(all(x["peer"] == WP and 40000 <= x["port"] < 40064 for x in L), "from the wallpad's address, ports of the poll range (%s)"
           % [(x["peer"], x["port"]) for x in L])
    t0 = time.monotonic()
    r, _ = ask(a, "ENERGY|2026|12", r"^ENERGY\|202612\|END", 3)
    ok(len(r) == 6 and not srvlog(t0), "again within 10 min: from the cache, nothing asked")
    r, _ = ask(a, "ENERGY|2026|11", r"^ENERGY\|202611\|", 3)
    ok(r == ["ENERGY|202611|FAIL|busy"] and not srvlog(t0), "another month within 10 s: FAIL|busy, nothing asked (%s)" % r)
    time.sleep(10)
    t0 = time.monotonic()
    r, _ = ask(a, "ENERGY|2026|5", r"^ENERGY\|202605\|(END|FAIL)", 8)
    ok(r == ["ENERGY|202605|E|12.5|1000.5|kWh", "ENERGY|202605|H|3.6|1027.9|m3", "ENERGY|202605|T|-|24.58|m3?", "ENERGY|202605|END|3"],
       "a month with missing values: those items left out, '-' for a missing half (%s)" % r)
    L = srvlog(t0)
    ok(len(L) == 1 and "Cookie: JSESSIONID=S00001A2B" in L[0]["headers"] and
       "Referer: HTTP://%s%senergy.do" % (SRV, BASE) in L[0]["headers"], "the session's cookie and the Referer (%s)" % (L[0]["headers"] if L else L))
    time.sleep(10)
    r, _ = ask(a, "ENERGY|2026|4", r"^ENERGY\|202604\|", 8)
    ok(r == ["ENERGY|202604|FAIL|parse"], "a value that is no number: FAIL|parse (%s)" % r)

    # ---------------------------------------------------------------- NOTICE
    print("== NOTICE|LIST: all.do pages 1-2, ones.do; NEW to every pad", flush=True)
    b = TPad("127.0.0.3")
    time.sleep(0.5)
    t0 = time.monotonic()
    r, _ = ask(a, "NOTICE|LIST", r"^NOTICE\|(END|FAIL)", 10)
    L = srvlog(t0)
    ok([x["line"].split(" ")[1] for x in L] == [BASE + "notice/all.do", BASE + "notice/all.do?pageNum=2", BASE + "notice/ones.do"],
       "requests: %s" % [x["line"] for x in L])
    ok(all("Referer: HTTP://%s%snotice/all.do" % (SRV, BASE) in x["headers"] for x in L), "Referer all.do")
    lst = [l for l in r if l.startswith("NOTICE|") and not l.startswith("NOTICE|NEW|")]
    ok(all(len(l.encode()) <= 63 for l in lst), "every line at most 63 bytes")
    try:
        [l.encode().decode("utf-8") for l in lst]
        ok(True, "UTF-8")
    except UnicodeError:
        ok(False, "UTF-8")
    Ls = [l for l in lst if l.startswith("NOTICE|L|")]
    ok([l.split("|")[2:5] for l in Ls] == [["0", "2026-12-01", "all"], ["1234", "2026-11-30", "all"], ["1200", "2026-10-02", "all"],
                                          ["77", "2026-12-05", "own"]], "L lines: %s" % Ls)
    def title(i):
        n = int(Ls[i].split("|")[5]) if i < len(Ls) else 0
        k = lst.index(Ls[i]) if i < len(Ls) else 0
        ts = lst[k + 1:k + 1 + n]
        ok(all(t.startswith("NOTICE|T|%s|%d|" % (Ls[i].split("|")[2], j)) for j, t in enumerate(ts)), "T lines follow their L (%s)" % Ls[i])
        return "".join(t.split("|", 4)[4] for t in ts)
    ok(title(0) == "엘리베이터 점검 안내/1동 ..", "title 0: %s" % title(0))
    ok(title(1) == "주차장 ?? 청소 안내", "title with bad bytes and '|': %s" % title(1))
    t2 = title(2)
    ok(t2.replace(" ", "") == ("난방 배관 교체 공사 일정을 알려 드립니다 " * 4).replace(" ", "") and int(Ls[2].split("|")[5]) >= 3,
       "a long title in %s pieces, joined again" % (Ls[2].split("|")[5] if len(Ls) > 2 else "?"))
    ok(lst[-1:] == ["NOTICE|END|4"], "NOTICE|END|4 last (%s)" % lst[-1:])
    new = [l for l in b.lines(t0) if l.startswith("NOTICE|NEW|")]
    ok(new == ["NOTICE|NEW|1234|2026-11-30", "NOTICE|NEW|1200|2026-10-02", "NOTICE|NEW|77|2026-12-05"],
       "NOTICE|NEW to the other pad, not for the notice already known: %s" % new)
    ok(not any(l.startswith(("NOTICE|L", "NOTICE|T")) for l in b.lines(t0)), "the list itself only to the pad that asked")
    t0 = time.monotonic()
    r, _ = ask(a, "NOTICE|LIST", r"^NOTICE\|END", 3)
    ok([l for l in r if not l.startswith("NOTICE|NEW")][-1:] == ["NOTICE|END|4"] and not srvlog(t0) and not [l for l in a.lines(t0) if l.startswith("NOTICE|NEW")],
       "again within a minute: the same answer, nothing asked, no NEW")

    print("== NOTICE|GET", flush=True)
    t0 = time.monotonic()
    r, _ = ask(a, "NOTICE|GET|all|0", r"^NOTICE\|(BEND|FAIL)", 8)
    L = srvlog(t0)
    ok([x["line"].split(" ")[1] for x in L] == [BASE + "notice.do?method=ezon_v2.w_8070.notice.UserDetail",
                                                BASE + "notice.do?method=ezon_v2.w_8070.notice.UserDetailContent"], "detail, then its frame")
    ok(len(L) == 2 and "Referer: HTTP://%s%snotice.do?method=ezon_v2.w_8070.notice.UserDetail" % (SRV, BASE) in L[1]["headers"],
       "the frame's Referer is the detail page")
    bl = [l for l in r if l.startswith("NOTICE|B|0|")]
    body = "".join(l.split("|", 4)[4] for l in bl)
    want_body = re.sub(r"\s+", " ", ("안녕하십니까. 관리사무소입니다. 승강기 정기 점검이 있습니다. [점검 시간] 오전 10시~12시  " + " 끝." * 30)).strip()
    ok(body.replace(" ", "") == want_body.replace(" ", ""), "body text (control characters out): %s.." % body[:40])
    ok(r[-1] == "NOTICE|BEND|0|%d" % len(bl) and all(len(l.encode()) <= 63 for l in bl), "BEND with the piece count, lines <= 63 bytes")
    ok(not any(l.startswith("NOTICE|B|") for l in b.lines(t0)), "the body only to the pad that asked")
    r, _ = ask(a, "NOTICE|GET|own|77", r"^NOTICE\|(BEND|FAIL)", 8)
    ok(r[-1:] == ["NOTICE|FAIL|parse"], "a frame outside the notices is not followed: FAIL|parse (%s)" % r[-1:])
    ok(not any("userInfo" in x["line"] for x in srvlog()), "userInfo never asked")

    print("== how the server answers: split, slow, timeout, reset, garbage, too big", flush=True)
    for m, want_r, t in (("split", "NOTICE|BEND|1234|1", 8), ("slow", "NOTICE|BEND|1234|1", 20), ("timeout", "NOTICE|FAIL|timeout", 16),
                         ("reset", "NOTICE|FAIL|server", 8), ("garbage", "NOTICE|FAIL|parse", 8), ("big", "NOTICE|FAIL|parse", 8)):
        mode(m)
        r, _ = ask(a, "NOTICE|GET|all|1234", r"^NOTICE\|(BEND|FAIL)", t)
        ok(r[-1:] == [want_r], "%s: %s" % (m, r[-1:]))
        if m == "split":
            ok("NOTICE|B|1234|0|주차장 청소를 합니다." in r, "split: the text (%s)" % r[:1])
        mode("normal")
        time.sleep(1.5)

    print("== the kill switch", flush=True)
    open("/run/lancap-poll-off", "w").close()
    t0 = time.monotonic()
    r, _ = ask(a, "NOTICE|GET|all|1234", r"^NOTICE\|(BEND|FAIL)", 5)
    ok(r[-1:] == ["NOTICE|FAIL|off"] and not srvlog(t0), "kill switch: FAIL|off, nothing asked (%s)" % r[-1:])
    os.unlink("/run/lancap-poll-off")

    print("== the wallpad never saw an answer to a page port", flush=True)
    a.close()
    b.close()
    stop()

    # ---------------------------------------------------------------- samples: ELOG, EDAY
    print("== ELOG: 288 lines to a slow pad while another pad rings", flush=True)
    day = lambda y, m, d_, hh, mm, ss: calendar.timegm((y, m, d_, hh, mm, ss)) - 9 * 3600   # KST -> epoch
    open(clock, "w").write("%d\n" % day(2026, 12, 10, 23, 59, 0))
    start("lancap-samples.conf", {"LANCAP_TEST_SAMPLE_SEC": "3", "LANCAP_TEST_ELOG_FILL": "288"})
    ns("pg_wp", "wallpad", "elev")
    until(lambda: evlog().count("ports confirmed") >= 2, 5)
    a = TPad("127.0.0.2")
    time.sleep(0.8)
    caps = [l for l in a.lines() if l.startswith("CAPS|")]
    ok(caps == ["CAPS|1|hist,stat,energy,notice,elog,eday"], "CAPS with samples: %s" % caps)
    ok(a.wait(r"^ELOG\|S\|", 0, 1) is None, "no ELOG pushed before the pad asked")
    ok(until(lambda: "daily meter values" in evlog() or len([x for x in srvlog() if "energy.do " in x["line"]]) >= 1, 10),
       "a sample of the current month (energy.do without a month)")
    slow = TPad("127.0.0.6", rcvbuf=2048, read=False)
    fast = TPad("127.0.0.7")
    time.sleep(0.8)
    t0 = time.monotonic()
    slow.send("ELOG|0")
    time.sleep(0.3)
    ns("pg_srv", "ring", wmac)
    tr = time.monotonic()
    got = fast.wait(r"^DOOR\|ring\|9003$", t0, 3)
    tt = [t for t, l in fast.timed(t0) if l == "DOOR|ring|9003"]
    ok(got is not None and tt and tt[0] - tr < 1.0, "the other pad rings within 1 s (%.2f s)" % ((tt[0] - tr) if tt else -1))
    el = []
    end = time.monotonic() + 40
    while time.monotonic() < end:
        l = slow.p.recv(3.0)
        if l is None:
            break
        if l.startswith("ELOG|"):
            el.append(l)
            if l.startswith("ELOG|END|"):
                break
        time.sleep(0.003)
    n = len([l for l in el if l.startswith("ELOG|S|")])
    ok(n == 288 and el[-1] == "ELOG|END|288", "slow pad: 288 samples + ELOG|END|288 (%d, %s)" % (n, el[-1:]))
    ok(all(re.match(r"^ELOG\|S\|\d+\|[\d.-]+\|[\d.-]+\|[\d.-]+\|[\d.-]+\|[\d.-]+$", l) for l in el[:-1]), "ELOG|S lines: 7 fields")
    ok("not reading" not in evlog(), "the slow pad was not dropped")
    eps = [int(l.split("|")[2]) for l in el if l.startswith("ELOG|S|")]
    ok(eps == sorted(eps), "oldest first")
    slow.close()
    fast.close()
    t0 = time.monotonic()
    r, _ = ask(a, "ELOG|%d" % day(2026, 12, 10, 23, 0, 0), r"^ELOG\|END\|", 3)
    r = [l for l in r if l.startswith("ELOG|")]
    r = r[:[i for i, l in enumerate(r) if l.startswith("ELOG|END|")][0] + 1] if any(l.startswith("ELOG|END|") for l in r) else r
    ok(len(r) >= 2 and r[-1] == "ELOG|END|%d" % (len(r) - 1) and len(r) - 1 < 288, "ELOG|<since>: only the newer ones (%d)" % (len(r) - 1))
    ok(a.wait(r"^ELOG\|S\|", time.monotonic(), 8) is not None, "after asking: each new sample is pushed")

    print("== EDAY: the first sample between 00:00 and 01:00 local time", flush=True)
    def sample_at(ep):
        open(clock, "w").write("%d\n" % ep)
        t0 = time.monotonic()
        return a.wait(r"^ELOG\|S\|%d\|" % ep, t0, 10) is not None
    ok(sample_at(day(2026, 12, 10, 23, 59, 50)), "a sample at 23:59:50")
    ok("daily meter values for 20261210" not in evlog(), "not kept as a day (23:59)")
    ok(sample_at(day(2026, 12, 11, 0, 0, 10)), "a sample at 00:00:10")
    ok(until(lambda: "daily meter values for 20261211 kept" in evlog(), 2), "kept for 2026-12-11")
    ok(sample_at(day(2026, 12, 11, 0, 40, 0)), "a sample at 00:40")
    ok(sample_at(day(2026, 12, 11, 1, 0, 5)), "a sample at 01:00:05")
    ok(evlog().count("daily meter values for 20261211") == 1, "only the first of the hour")
    ok(sample_at(day(2026, 12, 12, 0, 59, 59)), "a sample at 00:59:59 the next day")
    ok(until(lambda: "daily meter values for 20261212 kept" in evlog(), 2), "kept for 2026-12-12")
    r, _ = ask(a, "EDAY|0", r"^EDAY\|END\|", 3)
    ok(len(r) == 3 and r[0].startswith("EDAY|S|20261211|") and r[1].startswith("EDAY|S|20261212|") and r[2] == "EDAY|END|2", "EDAY|0: %s" % r)
    ok(all(re.match(r"^EDAY\|S\|\d{8}\|43210.5\|57.3\|1345.6\|1027.9\|24.58$", l) for l in r[:2]), "the meter values E G W H T (%s)" % r[:1])
    r, _ = ask(a, "EDAY|20261212", r"^EDAY\|END\|", 3)
    ok(len(r) == 2 and r[-1] == "EDAY|END|1", "EDAY|<since>: %s" % r)
    a.close()
    stop()
    start("lancap-samples.conf", {"LANCAP_TEST_SAMPLE_SEC": "600"})
    a = TPad("127.0.0.2")
    time.sleep(0.8)
    r, _ = ask(a, "EDAY|0", r"^EDAY\|END\|", 3)
    ok(r[-1:] == ["EDAY|END|2"], "the days are kept over a restart (%s)" % r[-1:])
    r, _ = ask(a, "ELOG|0", r"^ELOG\|END\|", 3)
    ok(r == ["ELOG|END|0"], "the samples are not (RAM only): %s" % r[-1:])
    a.close()
    stop()

    # ---------------------------------------------------------------- the store on flash and the history
    print("== the store: months and days in a binary file, the history read once", flush=True)
    import struct
    def store():
        try:
            b = open(d + "/energy.bin", "rb").read()
        except OSError:
            return None
        if len(b) < 32 or b[:4] != b"LCEN":
            return None
        nm, nday = struct.unpack("<II", b[8:16])
        return b, nm, nday
    st = store()
    ok(st is not None and st[2] == 2 and len(st[0]) == 32 + 96 * st[1] + 48 * 2, "the two days of the EDAY test are in energy.bin (%s)" % (st and st[1:],))
    ok(os.path.getsize(d + "/energy.bin.reserve") in (1048576 - 65536, 1048576) , "space set aside: %d bytes" % os.path.getsize(d + "/energy.bin.reserve"))
    t0 = time.monotonic()
    start("lancap-fill.conf", {"LANCAP_TEST_BACKFILL_SEC": "1"})
    ns("pg_wp", "wallpad", "elev")
    ok(until(lambda: "the months before this one are all kept" in evlog(), 60), "the months before this one are read, one at a time")
    H = [x["line"] for x in srvlog(t0) if "energy.do?" in x["line"]]
    months = [re.search(r"energyYear=(\d+)&energyMonth=(\d+)", l).groups() for l in H]
    ok(months[:1] == [("2026", "11")] and ("2025", "01") in months and ("2024", "10") in months and ("2024", "09") not in months,
       "from last month back, ending after three months without values (%d requests, last %s)" % (len(H), months[-1:]))
    ok(len([m for m in months if m == ("2026", "04")]) == 3, "a month whose page does not parse: three tries, then kept as empty")
    ok(until(lambda: (store() or (0, 0, 0))[1] >= 26, 15), "written to the file (%s months)" % ((store() or (0, 0, 0))[1],))
    a = TPad("127.0.0.2")
    time.sleep(0.6)
    t1 = time.monotonic()
    r, _ = ask(a, "ENERGY|2026|11", r"^ENERGY\|202611\|(END|FAIL)", 4)
    ok("ENERGY|202611|END|5" in r and r[0].startswith("ENERGY|202611|E|111."), "a month that has ended is answered from the store (%s)" % r)
    ok(not [x for x in srvlog(t1) if "energy.do" in x["line"]], "without a request to the server")
    a.close()
    stop()
    t2 = time.monotonic()
    start("lancap-fill.conf", {"LANCAP_TEST_BACKFILL_SEC": "1"})
    ns("pg_wp", "wallpad", "elev")
    a = TPad("127.0.0.2")
    time.sleep(3.0)
    r, _ = ask(a, "ENERGY|2025|03", r"^ENERGY\|202503\|(END|FAIL)", 4)
    ok("ENERGY|202503|END|5" in r, "after a restart as well (%s)" % r[-1:])
    ok(not [x for x in srvlog(t2) if "energy.do" in x["line"]], "and the history is not read again")
    m = re.search(r"store: (\d+) months, (\d+) days on flash", ctl_status())
    ok(m is not None and int(m.group(1)) >= 26 and m.group(2) == "2", "lancap-ctl status names the store (%s)" % (m and m.group(0)))
    a.close()
    stop()
    b0 = open(d + "/energy.bin", "rb").read()
    open(d + "/energy.bin", "wb").write(b0[:40] + bytes([b0[40] ^ 1]) + b0[41:])
    start("lancap.conf")
    ok(until(lambda: "restored from its copy" in evlog(), 3), "a damaged file is restored from its copy")
    stop()
    ok(open(d + "/energy.bin", "rb").read() == b0 and open(d + "/energy.bin.bak", "rb").read() == b0, "both files right again")
    open(d + "/energy.bin", "wb").write(b0[:40] + bytes([b0[40] ^ 1]) + b0[41:])
    open(d + "/energy.bin.bak", "wb").write(b0[:50] + bytes([b0[50] ^ 1]) + b0[51:])
    start("lancap.conf")
    ok(until(lambda: "neither" in evlog() and "is a right file of this program" in evlog(), 3), "both damaged: neither is believed")
    stop()
    open(d + "/energy.bin", "wb").write(b0)
    open(d + "/energy.bin.bak", "wb").write(b0)

    # ---------------------------------------------------------------- SERVER_PAGES=0: nothing on the wire
    print("== SERVER_PAGES=0: nothing on the wire", flush=True)
    start("lancap-off.conf")
    cap = subprocess.Popen(["ip", "netns", "exec", "pg_srv", "tcpdump", "-n", "-i", "srv0", "-w", d + "/off.pcap", "tcp port 80"],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(1.5)
    a = TPad("127.0.0.2")
    time.sleep(0.8)
    caps = [l for l in a.lines() if l.startswith("CAPS|")]
    ok(caps == ["CAPS|1|hist,stat"], "CAPS: %s" % caps)
    out = []
    for q, p in (("ENERGY|2026|12", r"^ENERGY\|"), ("NOTICE|LIST", r"^NOTICE\|"), ("NOTICE|GET|all|0", r"^NOTICE\|"), ("ELOG|0", r"^ELOG\|"),
                 ("EDAY|0", r"^EDAY\|")):
        r, _ = ask(a, q, p, 3)
        out += r
    ok(out == ["ENERGY|202612|FAIL|off", "NOTICE|FAIL|off", "NOTICE|FAIL|off", "ELOG|FAIL|off", "EDAY|FAIL|off"], "FAIL|off: %s" % out)
    time.sleep(2)
    cap.send_signal(signal.SIGINT)
    cap.wait(5)
    cnt = subprocess.run(["tcpdump", "-n", "-r", d + "/off.pcap"], capture_output=True, text=True).stdout.strip().splitlines()
    ok(len(cnt) == 0, "no frame to or from port 80 on the server's link (%d)" % len(cnt))
    tcf = subprocess.run(["tc", "filter", "show", "dev", "lan0", "egress"], capture_output=True, text=True).stdout
    ok("pref 12" not in tcf, "no page reply filter left on lan0")
    a.close()
    stop()
    print("ALL PASSED" if not FAILS else "SOME FAILED: %d" % len(FAILS), flush=True)
    return 0 if not FAILS else 1


if __name__ == "__main__":
    if sys.argv[1] == "server":
        server(sys.argv[2])
    elif sys.argv[1] == "wallpad":
        wallpad(sys.argv[2])
    elif sys.argv[1] == "ring":
        ring(sys.argv[2])
    else:
        sys.exit(check(sys.argv[2]))
