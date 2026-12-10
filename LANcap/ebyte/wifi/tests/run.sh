#!/bin/bash
# Unit tests of lancap-wifi (wifi/*.c): parsers (test_parse) and the state machine on a virtual clock (test_sm), both
# with AddressSanitizer + UBSan. Needs gcc and perl (tests/fake_wpa_cli.pl). No root, no network namespace.
#   wifi/tests/run.sh
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
W=$HERE/..
TOP=$(cd "$W/.." && pwd)
OUT=$TOP/work/wifi-build/tests
mkdir -p "$OUT"
chmod 755 "$HERE"/bin/* 2>/dev/null || true
CC=(gcc -std=c11 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Werror -O1 -g -fno-omit-frame-pointer
	-fsanitize=address,undefined -fno-sanitize-recover=undefined)
LIB=()
for f in "$W"/*.c; do
	case $(basename "$f") in main.c|clock.c) ;; *) LIB+=("$f") ;; esac
done
"${CC[@]}" -o "$OUT/test_parse" "$HERE/test_parse.c" "${LIB[@]}" "$W/clock.c"
"${CC[@]}" -o "$OUT/test_sm" "$HERE/test_sm.c" "$HERE/clock_fake.c" "${LIB[@]}"
rc=0
"$OUT/test_parse" || rc=1
"$OUT/test_sm" "$HERE" "$TOP/tests/fake_wpa_cli.pl" || rc=1
[ $rc = 0 ] && echo "UNIT TESTS PASSED" || echo "UNIT TESTS FAILED"
exit $rc
