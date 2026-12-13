# LANcap Wi-Fi 설정 망 `lancap-wifi-setup` (검토, 2026-12-08)

사용자 요청: "LANcap 장비에서 wifi 연결을 못할 때를 대비해서 lancap-wifi-setup 네트웍을 만들고 안드로이드 패드·P4 패드에서
여기에 연결해서 wifi 연결 프로필을 전달할 수 있어?" → LANcap 쪽 방법을 먼저 검토하고, 패드 쪽은 각 패드 세션에서 검토.

상태: **LANcap 쪽 구현·보드 배포 (2026-12-09, 사용자 "Implement it")**. 패드 쪽은 각 패드 세션. 구현 요약은 §5.

**2026-12-13 꺼짐 (사용자 "setup wifi는 끄는거지? 패드쪽에도 기능 disable하고, 해당 설정도 안보이게 해줘")**: 집 Wi-Fi가 끊기면 열리던 설정 망은
deauth로 강제로 열게 만들 수 있어 끔. `lancap.conf`의 `SETUP_NET=0`(C·Perl 둘 다, 1이면 다시 켜짐): 자동으로도, `lancap-ctl wifi setup`으로도
열리지 않음("switched off" 한 번 기록). 탭은 설정 화면·`WIFI|BEGIN…` 송신을 숨김(`WifiSetup.ENABLED=false`), P4에는 처음부터 없음.
패드가 집 망에서 보내는 프로필(`WIFI|…`)은 LANcap이 여전히 받지만 지금 보내는 패드는 없음. 집 Wi-Fi는 이미지(`local.env`)로, 앞으로는 §6의 SD 카드 설정 파일로.
시험: `test-wifi-netns.sh` 58개(Perl·C·ASan), 보드에서 `wifi setup 60` 거절·`MODE=sta` 유지 확인.


## 1. 지금 (보드에서 확인, 2026-12-08)

| 항목 | 값 |
|---|---|
| Wi-Fi | USB 동글 Archer T3U Plus (88x2bu), `wlan0`, 5 GHz 관리망(STA) |
| 지원 모드 (`iw list`) | IBSS, managed, **AP**, monitor, P2P-client, P2P-GO |
| 동시 모드 | `interface combinations are not supported` → **STA와 AP를 동시에 못 씀**(번갈아) |
| wpa_supplicant | v2.10, 바이너리에 `AP-ENABLED` 있음 → **mode=2(AP) 지원**. hostapd·dnsmasq 없음 |
| 망 설정 | systemd 255 networkd, `20-lancap-wlan.network`(DHCP 클라이언트) |
| 프로필 | `/etc/wpa_supplicant/wpa_supplicant-wlan0.conf`, 이미지 만들 때(`make-rootfs.sh`, `local.env`의 `WIFI_SSID`·`WIFI_PSK`) 들어감. 루트는 읽기 전용 → **지금은 바꾸려면 OTA나 rw 마운트** |
| 설정 파티션 | `/var/lib/lancap`(읽기 전용 마운트, `lancap-events`가 짧은 rw 창으로 씀) |
| 규제 국가 | `country US`(KR 아님, 확인 필요) |

## 2. 방법 (권장)

새 패키지 없이 지금 있는 것만으로:

1. **프로필을 설정 파티션으로**: `wpa_supplicant@wlan0`에 drop-in으로 `-I/var/lib/lancap/wifi.conf`(추가 설정 파일)를 붙임.
   이미지의 프로필은 그대로 두고(기본값), 패드가 준 프로필은 `wifi.conf`에 `priority`를 높여 넣음. 쓰기는 `save_file`(rw 창).
2. **설정 망 (AP)**: `lancap-wifi`(새 작은 스크립트 또는 `lancap-events` 안) 가 `wpa_cli`로 상태를 봄.
   - 부팅 뒤나 끊긴 뒤 **3분** 동안 연결 못 하면 → wpa_supplicant에 AP 네트워크(`mode=2`, SSID `lancap-wifi-setup`,
     2.4 GHz 1/6/11번 중, WPA2-PSK) 를 켬(`wpa_cli select_network`).
   - 동시 모드가 없으므로 **AP 5분 ↔ STA 1분 재시도**를 번갈아. AP에 패드가 붙어 있는 동안은 AP 유지.
   - 설정 망 비밀번호: `local.conf`의 `SETUP_PSK`(없으면 이미지에서 만든 기기별 값). 열린 망은 권하지 않음(아래 3의 키가 있어도
     누구나 붙어 DHCP·스캔은 가능해짐).
3. **주소**: networkd에 AP용 `.network` 하나 더: `[Match] WLANInterfaceType=ap` → `Address=10.77.0.1/24`, `DHCPServer=yes`
   (networkd 내장 DHCP 서버, 255에서 지원). STA로 돌아가면 지금 파일(DHCP 클라이언트)이 다시 맞음.
4. **전달 (프로토콜)**: 새 서버를 만들지 않고 **지금의 패드 링크**(TCP 8891, `HELLO`→`AUTH`(HMAC 공유 키)→암호화 줄)를 씀.
   - 비컨(`LANCAP|1|<port>`, UDP 8892)은 `wlan0` 서브넷으로 나가므로 AP 망(10.77.0.0/24)에서도 그대로 보임 → 패드는 평소처럼 찾아 붙음.
   - 새 줄(제안): 패드 → `WIFI|SET|<ssid hex>|<psk hex>`(psk: 8~63자 암호 또는 64자 hex PSK), LANcap → `WIFI|OK` / `WIFI|ERR|<이유>`.
     받으면 `wifi.conf`에 쓰고 STA로 바꿔 시도. 60 s 안에 연결 못 하면 그 프로필을 낮은 우선순위로 두고 다시 AP.
   - 같은 줄을 **평소 연결(집 Wi-Fi)** 에서도 받음 → 공유기 비밀번호를 바꾸기 전에 미리 넣을 수 있음.
   - 공유 키를 가진 패드만 바꿀 수 있음(키 없는 처음 설치는 범위 밖, 지금처럼 이미지/`local.env`).
   - 패드가 볼 상태: 기존 `WIFI|<dBm>` 옆에 `WIFI|MODE|sta|<ssid>` / `WIFI|MODE|setup` (제안).
5. **안전**: 유선 두 포트는 여전히 조용히(무음 포트 규칙). AP는 `wlan0`에서만. 설정 망에서는 비컨·패드 링크 말고 아무것도 안 엶
   (ssh는 지금처럼 wlan0에 열려 있음 → 설정 망에서도 열림, 키 인증만이라 괜찮다고 보지만 막을지 결정 필요).

### 2.1 줄 형식 (안드로이드 세션 검토 반영, 2026-12-08)

- 설정 망 주소는 **고정 10.77.0.1**(패드는 비컨 없이 10.77.0.1:8891로 바로 붙을 수 있음).
- 줄 길이: 패드 줄은 평문 63바이트까지(P4 `LANCAP_LINE` 64, LANcap `send` 63, LANcap 수신 원문 300). 한 줄 `WIFI|SET|…`은 최대 202자라
  안 들어감 → **나눠 보냄**(어느 쪽 한도도 안 바꿈, P4 세션 지적 2026-12-08):
  `WIFI|BEGIN` → `WIFI|SSID|<hex 조각>`(여러 번, 조각은 hex 48자 이하, 이어 붙임) → `WIFI|PSK|<hex 조각>`(여러 번) →
  `WIFI|APPLY|<ssid 바이트 수>|<psk 바이트 수>`. LANcap은 길이가 맞을 때만 받음, BEGIN 없이 온 조각·30 s 넘은 묶음은 버림.
- ssid 1~32바이트(UTF-8), psk 8~63자 또는 64 hex. **빈 psk(열린 망)는 거부**. LANcap은 항상 `scan_ssid=1`로 씀(숨은 SSID).
- `WIFI|OK` = "저장함, 이제 STA로 바꿈". 실제 성공은 패드가 집 망에서 `WIFI|MODE|sta|<ssid hex>`를 받는 것으로 판단.
- `WIFI|MODE|sta|<ssid hex>` / `WIFI|MODE|setup|<마지막 ssid hex>` (패드가 위치 권한 없이 SSID를 미리 채움). 63바이트 한도 때문에 ssid는 두 줄 모두 앞 23바이트(hex 46자)까지만(표시용; `WIFI|MODE|setup|` + 46 = 62).
- 실패 이유: 다시 AP가 된 뒤 붙은 패드에 `WIFI|LAST|fail|wrong_key` / `not_found` / `no_dhcp` (wpa_supplicant `CTRL-EVENT-SSID-TEMP-DISABLED reason=WRONG_KEY` 등).
- 기존 앱은 `WIFI|` 뒤가 정수가 아니면 무시 → 새 줄을 보내도 안전(안드로이드 확인).

## 3. 패드 쪽 (각 패드 세션에서 검토)

- **안드로이드**: Android 10+는 `WifiNetworkSpecifier`로 앱만 쓰는 임시 연결 가능(인터넷 없음, 사용자 확인 대화상자 한 번).
  저장된 집 Wi-Fi 비밀번호는 앱이 읽을 수 없음 → 사용자가 입력(또는 지금 연결된 SSID만 채워 줌). 흐름: LANcap 없음 몇 분 →
  "LANcap Wi-Fi 설정" 버튼 → 임시 연결 → 비컨 → 링크 → `WIFI|SET` → 결과 → 임시 연결 해제.
  검토(안드로이드 세션): 탭 SM-T500 Android 10 → `WifiNetworkSpecifier` 가능, STA+STA 없음(임시 연결 동안 집 Wi-Fi 끊김,
  끝나면 자동 복귀). 링크 소켓만 `network.bindSocket()`, 10.77.0.1:8891 직접. `SETUP_PSK`는 `android_panel.py config`로.
- **P4**: Wi-Fi는 ESP32-C6(esp-hosted) 경유, SSID·비밀번호는 `local_config.h`에 **빌드 때 고정**(`WIFI_SSID` 비면 유선).
  화면에서 Wi-Fi를 바꾸는 기능 없음. 선택지: (a) 자동 — LANcap 링크가 몇 분 없고 스캔에 `lancap-wifi-setup`이 보이면 잠깐
  붙어서 자기 프로필(빌드 값)을 보내고 집 Wi-Fi로 돌아옴. (b) Wi-Fi 설정 화면(스캔·키보드·`Preferences` 저장) 추가 — P4 자신도
  다시 굽지 않고 Wi-Fi를 바꿀 수 있게. 유선으로 쓰는 P4는 (a)에서 C6를 잠깐 STA로 써야 함.

## 4. 모르는 것

- ~~동글이 실제로 비컨을 내보내는지~~ → 확인(2026-12-09): PC가 6번에서 봄, 안드로이드 탭이 붙어 DHCP 10.77.0.20, 링크·`WIFI|MODE|setup`·
  프로필 전달·`WIFI|OK`·저장·집 Wi-Fi 복귀(12 s, 안전장치 아님)까지 끝까지 통과(창 4). 탭이 처음 못 찾은 것은 삼성의 남은 "기기 없음" 대화상자
  때문이었음(다시 시도로 해결). AP의 `[WPS]` 표시는 `wps_disabled=1`로 끔(차이는 없었지만 유지).
- 동글 2.4 GHz AP의 안정성, 규제 국가(US → KR 설정 필요 여부).
- ~~networkd `WLANInterfaceType=ap` 매칭~~ → 확인: networkd를 다시 시작하면 `19-lancap-wlan-ap.network`가 맞고 10.77.0.1, 돌아오면 `20-…`로 DHCP.

## 5. 구현 (2026-12-09)

| 부분 | 내용 |
|---|---|
| `lancap-wifi` (+ `lancap-wifi.service`) | `wpa_cli`로 상태를 봄. 집 망 180 s 못 붙으면 설정 망(`wpa_cli`로만 추가, 파일에 안 씀) 300 s ↔ 집 망 시도 60 s. 패드가 붙어 있으면 유지. 상태 `/run/lancap-wifi.state` (`MODE=sta/setup/try`, `SSID=<hex>`, `LAST=ok/fail:<이유>`) |
| 안전 | 시작·종료·비정상 종료(`ExecStopPost=lancap-wifi cleanup`) 때 설정 망 제거·모든 프로필 다시 켬. wpa_supplicant를 다시 시작하면 언제나 집 프로필. 강제 설정 망은 최대 900 s |
| 패드 프로필 | `wifi.conf`(설정 파티션, 0600, `SSID=`/`PSK=` hex)에 저장, 시작 때 `priority 10`·`scan_ssid 1`로 추가(이미지의 프로필은 그대로). `-I` drop-in은 쓰지 않음 |
| 주소 | `19-lancap-wlan-ap.network`(`WLANInterfaceType=ap`, 10.77.0.1/24, DHCP .11–.50, 라우터·DNS 안 줌). 보드에 D-Bus가 없어 `networkctl`이 안 됨 → `systemctl restart systemd-networkd`(유선 포트는 unmanaged라 영향 없음) |
| `lancap-events` | §2.1의 `WIFI|…` 조각 수신 → `WIFI|OK` / `WIFI|ERR|nobegin·length·ssid·psk·nowifi·busy`(10 s 안에 또 오면 busy). `WIFI|MODE`·`WIFI|LAST|fail|wrong_key·not_found·no_dhcp·timeout`을 연결 때와 바뀔 때 모든 패드에. 프로필은 로그에 안 남김 |
| `lancap-ctl wifi` | 상태 보기 / `wifi setup <s>`(30–900) / `wifi sta` |
| 비밀번호 | `local.env`의 `SETUP_PSK` → 이미지 `panel.conf`(0600). 없으면 설정 망을 열지 않음 |
| 시험 | `scripts/test-wifi-netns.sh`(가짜 `wpa_cli`: `tests/fake_wpa_cli.pl`), 보드: 전환 3~5 s, 복귀 5~12 s, 탭 전 과정 통과 |
| 리뷰 반영 | 패드 프로필은 `id_str "lancap_pad"`로 찾아 바꿈(재시작해도 쌓이지 않음), wpa_supplicant가 잃으면 30 s 안에 다시 넣음, 패드가 붙어 있어도 한 번에 최대 900 s, 열려 있을 때 `setup`은 시간만 늘림, wrong_key는 시도 중 2 s마다 확인, 복귀 뒤 AP 종류·10.77.0.1이 남으면 정리, 명령 파일은 rename 뒤 읽음, `SETUP_PSK`는 그대로 읽음(`#`·`"` 허용), 저장 파일은 처음부터 0600 + fsync |

보드 메모: `/run`이 20 MB라 `systemctl daemon-reload`가 16 MB 여유를 요구하며 거부됨(전부터). 그때만 `mount -o remount,size=40M /run`(재부팅하면 원래대로).

## 6. SD 카드 설정 파일 (설계, 2026-12-13 사용자 승인 "그래"; 아직 구현 안 함)

목표: 빌드 없이 공용 이미지를 굽고, PC에서 카드의 파일 하나로 집 Wi-Fi 등을 넣음(라즈베리파이 방식). 열린 설정 망 없음.

- **FAT 칸** `setup`(16 MB, vfat): Windows에서 드라이브로 보이는 유일한 칸. `lancap.txt`(설명 + 빈 칸 `WIFI_SSID=`·`WIFI_PSK=`·`PAIR_CODE=`·
  `SSH_KEY=`·`RESET_PAIR=`)와 결과 `lancap-result.txt`.
- **켤 때마다**(`lancap-config` 다음, `lancap-wifi`·`lancap-events` 전): FAT를 `fsck.vfat` 뒤 읽기 전용으로 읽음. 값이 적힌 줄만 검사해서 ext4 설정 파티션
  (`/var/lib/lancap`)에 반영(Wi-Fi 프로필은 `wifi.conf`, 0600). 반영한 줄은 값을 비우고(평문 암호를 카드에 남기지 않음) 결과를 `lancap-result.txt`에.
  잘못된 값(짧은 암호 등)은 그 줄만 거절, 기존 설정 유지. 패드에도 결과 줄.
- **비밀은 보드에서 만듦**: 패드 링크 키(`PANEL_KEY`)를 처음 켤 때 무작위로 만들어 설정 파티션에(이미지에 넣지 않음). `RESET_PAIR=1`이면 새로 만듦.
- **패드 연결**: 패드가 집 망에서 `PAIR_CODE`로 인증(짧은 코드의 대입 공격을 막는 PAKE 방식 또는 12자 이상) → LANcap이 패드 링크 키를 줌. 패드 화면은 각 세션.
- **ext4로 옮기는 이유**: 전원 끊김에 강함(저널), Windows에 꽂았을 때 평문이 바로 보이지 않음, 권한(0600), 기존 서비스가 그대로 읽음.

보드에서 확인한 것(2026-12-13):
- 커널에 vfat 있음(`CONFIG_VFAT_FS=y`, cp437·iso8859-1). 보드 이미지에 `mkfs.vfat`·`fsck.vfat`·`sfdisk`는 없음 → `dosfstools`·`fdisk`를 이미지에 넣어야 함.
- 파티션 종류 GUID가 Rockchip 고유값(예: config `80690000-…`)이라 Windows가 FAT로 보지 않을 것 → 첫 부팅에 `setup` 칸의 종류를
  Microsoft Basic Data(`EBD0A0A2-…`)로 바꾸고 포맷. 그래서 순서는 "굽기 → 한 번 켜기(준비) → 끄고 PC에서 `lancap.txt` → 다시 켜기".
  (`parameter.txt`로 종류를 정할 수 있는지는 모름, SDK에서 확인할 것.)
- 지금 카드: uboot·boot·rootfs·config(p4)·ota(p5, 9 GB)·rec(p6, 20 GB, 보드에서 손으로 만든 것). 이미지의 `parameter`에는 rec가 없음 →
  새 배치(…config, ota 고정, setup, rec:grow)로 바꾸고 칸은 번호 대신 이름으로 찾게(`lancap-config`는 지금 p4·p5 번호를 씀).
- 적용하려면 카드를 새로 구워야 함(녹화·설정 백업 후 복원). 그 시점은 사용자에게 따로 물음.

