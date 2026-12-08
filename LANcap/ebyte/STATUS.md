# LANcap 작업 기록 (2026-12-07 기준)

확인한 사실, 결정, 해결한 문제의 기록입니다. 빌드 절차는 [BUILD.md](BUILD.md), 엘리베이터 프로토콜은
[ELEVATOR_PROTOCOL.md](ELEVATOR_PROTOCOL.md), 개요는 [README.md](README.md).

## 현재 상태 (2026-12-06 밤)

- 보드(ECB41, RK3506G2)는 아파트 망(eth0)과 월패드(eth1) 사이에 투명 브리지로 설치되어 동작 중.
  eth0/eth1 역할은 예상 기본값이고, 실행 중 들어오는 프레임으로 확인해 반대면 스스로 바꿈(`SIDES=auto`, [BROKER.md](BROKER.md) §8 "포트 방향").
- 관리용 Wi-Fi(wlan0): **Archer T3U Plus**(88x2bu), 5 GHz, 링크 867 Mbit/s. 유선 두 포트는 주소 없음, ARP 꺼짐, IPv6 없음.
- 서비스 4개 동작: `lancap-bridge`, `lancap-events`(패드 링크·이벤트·엘리베이터 조회/호출), `lancap-watch`, `lancap-elev-watch`.
  가동 1시간 넘게 실패 유닛 없음, MemAvailable 약 50 MB, `/run` 사용 2 MB(점검 2026-12-06).
- HomePanel이 비콘으로 찾아 인증 연결, 끊김 없이 이벤트 수신 중(패드 주소는 기록하지 않음).
- 엘리베이터: 30초마다 상태 조회, 층·상태가 바뀌거나 호출하면 그 뒤 60초 동안 1초마다(변화 때마다 60초 다시 시작).
  지하층 B1/B2 표시. 패드는 마지막 변화 뒤 경과 시간(`방금`/`N분 전`…)을 표시.
- 상태 브로커([BROKER.md](BROKER.md) §8) 동작 중(2026-12-06 밤 배포): 패널 최대 8대, 캐시 응답, 동시 push, 대기 중 호출에 합치기,
  `lancap-ctl`로 상태 확인. 패드는 아직 v1 줄만 씀.

## Wi-Fi 동글

- 사용자 장착 예정: Archer TX20U(RTL8852AU, USB 2357:013f, 처음엔 0bda:1a2b ZeroCD → `usb_modeswitch`), Archer T3U Plus(RTL8812BU, 2357:0138).
- 둘 다 커널 밖 드라이버로 이미지에 포함: lwfinger/rtl8852au, morrownr/88x2bu-20210702(커밋은 `sdk.lock`).
  SDK 후크 `92-lancap-rtl8852au.sh`, `93-lancap-88x2bu.sh`가 rootfs 단계 뒤에 빌드·설치.
- 시험용 MT7601UN은 보드와 Windows PC 모두 0.5~1.6 Mbit/s: 불량품으로 판단.
- 메모리 줄임 패치(`sdk-overlay/extmod/rtl8852au-lancap-memory.patch`):
  펌웨어 4MiB→512KiB, PHL 링 항목 4096→512, 수신 패킷 8192→1024, TX 링 4096→512, XMITFRAME 1256→256, RECVBUFF 128→32.
  결과: 여유 메모리 약 48MB, 속도 목표(실측 100Mbit/s 이상) 달성.

## 해결한 문제

| 증상 | 원인 | 조치 |
|---|---|---|
| 읽기 전용 루트에서 서비스 실패 | `list-unit-files \| grep -q`가 `pipefail`에서 SIGPIPE로 거짓이 되어 `systemctl disable`이 조용히 건너뛰어짐 | 무조건 `systemctl mask`(apt-daily*, dpkg-db-backup, motd-news, e2scrub_all, fstrim, systemd-rfkill) |
| 첫 부팅 `ldconfig.service` 실패 | 리사이즈 도우미가 루트를 잠깐 rw로 바꾼 사이에 시작했다가 ro로 돌아감 | mask(캐시는 이미지 생성 때 만들어짐) |
| `systemd-backlight@` 매 부팅 실패 | DTS에 백라이트가 있으나 화면 없음, `/var/lib` 쓰기 불가 | mask |
| 풀 부하에서 캡처 패킷 0.26~6.8% 유실 | SSH(chacha20, 한 코어의 약 80%)가 eth0 IRQ 코어(CPU1)에 배치되어 tcpdump를 굶김 | `ssh.service.d/lancap-cpu.conf` `CPUAffinity=0 2`, `lancap-stream` 버퍼 4→16MiB. 이후 3/3회 유실 0 |
| 비콘이 안 나가 패널이 연결 못 함 | `ip -4 -o addr` 출력의 `metric` 필드 때문에 정규식 불일치 | `/inet (...)\/\d+ .*?brd (...)/`로 수정. 실제 패널 연결 확인 |
| 서비스 재시작 뒤 패널에 월패드 주소가 안 뜸 | 월패드 주소를 ARP 감시에서만 배웠음 | `set_wallpad($ip)`로 정리하고 월패드의 엘리베이터 질의 패킷에서도 호출 |
| LANcap 전원을 껐다 켠 뒤 월패드 주소가 아파트 망 게이트웨이(끝자리 .1) 등 다른 주소로 계속 바뀌고, 내 층이 0, 엘리베이터 조회 3번 모두 실패(2026-12-07) | 다시 꽂으면서 **두 케이블이 바뀜**: eth1(월패드 포트로 설정)에 아파트 망이 연결되어, 아파트 쪽 프레임의 출발 주소를 월패드로 배우고 조회를 월패드 쪽으로 보냄(포트 이름은 하드웨어 순서로 고정, 바뀌지 않았음을 확인). 브리지는 대칭이라 월패드 자체는 정상 | 케이블을 원래대로 꽂고 확인. 재발 방지: **포트 방향 자동 확인**(월패드·게이트웨이 MAC, 학습 전에는 게이트웨이 ARP 모양) — 확인 전·링크 변화 뒤 무송신, 반대면 스스로 바꾸고 응답 차단 필터 이동. 월패드 주소는 자신의 엘리베이터 요청에서 온 것만 **확정**, 확인된 월패드 포트에서 그냥 보인 주소는 확정 주소가 없을 때만. 시험 `test-sides-netns.sh`, `test-wallpad-addr-netns.sh` |

CPU 배치: eth0 IRQ→CPU1, eth1 IRQ→CPU2, CPU0은 Wi-Fi·캡처·SSH. 검증: 2회차 부팅에서 SD 쓰기 0.

## 엘리베이터 이벤트 (수신 전용)

- 월패드↔아파트 서버, TCP 7020. 13바이트 요청(마지막 바이트 0xff 상태 / 0x01 하행 호출 / 0x02 상행 호출),
  15바이트 응답(층 = 14번째 바이트, 상태 = 15번째). 자세한 필드와 확인 정도는 ELEVATOR_PROTOCOL.md.
- 층수는 월패드 화면과 대조해 15, 9, 1층으로 확인. 호출 방향 바이트는 실제 버튼 두 번으로 확인.
- 월패드가 화면을 열어 둔 동안 약 9초 간격으로 스스로 조회함(관측 기준, 월패드 펌웨어로 확인한 것은 아님).
- 우리 집 층: 월패드 IP의 세 번째 숫자로 추정(이 집에서는 실제 층과 같음을 사용자가 확인). 추정값임을 로그에 표시.
- 호출 표시는 180초 뒤 해제.

## 공동현관 호출·차량 입차 (수신 전용, 2026-12-07)

- 공동현관 장치 → 월패드 H.323: TCP 1720(TPKT + Q.931, H.245 터널), RTP 영상 H.263(형식 34)과 음성 G.723.1(형식 4).
  월패드는 울리자마자 Q.931 CONNECT를 보내 영상을 받고, 사용자가 받으면 INFORMATION 안의 글자 `CONNECT`, 문열림은 `OPEN`을 보냄
  (20:59 1층 공동현관 호출로 사용자 확인). 발신 번호는 `<동>*<장치>#`, 1층 공동현관 장치 번호는 local.conf `INTERCOM_DOORS`.
- 세대 현관 벨은 아파트 망에 나타나지 않음(월패드에 직접 연결된 것으로 보임).
- 차량 입차: 단지 서버 → 월패드 TCP 7001, 32바이트(머리 16 + `YYYYMMDDhhmm` + 번호 끝 4자리). 18:32 입차와 맞음(사용자 확인).
- `lancap-events`가 패널에 `RING`/`DOOR`/`CAR` 줄과 `door`/`car` 토픽, 울리는 동안 영상(TCP 8893)을 보냄. 형식은 BROKER.md §8.
  시험 `scripts/test-intercom-netns.sh`.

## 패널 연동 프로토콜 (`lancap-events` ↔ HomePanel)

- 발견: LANcap이 wlan0에서 UDP 브로드캐스트 `LANCAP|1|<port>`를 포트 8892로 전송(패널이 없으면 3초, 있으면 5초마다). 패널이 보고 TCP 8891로 연결.
- 인증·암호화: 공유 키 `PANEL_KEY`(32바이트).
  `HELLO|LANcap|<nL>` → `AUTH|<nP>|<mac16>` → `OK|<mac16>`, 이후 `E|<seq>|<암호문>|<태그>` 프레임
  (HMAC-SHA256 키스트림 XOR + 잘린 HMAC-SHA256 태그, 상수 시간 비교, 인증 실패 시 그 IP에서 다음 접속을 연속 실패 수 × 2초(최대 30초) 동안 받지 않음).
- 패널 쪽 참고 구현: `tests/fake_pad.py`(시험 키만 사용; `--bad wrongkey|noauth|replay`, `--connect HOST`).
- 이벤트(v1): `PING`, `WALLPAD|<ip>`, `ELEV|<층>|<방향>|<호출>`, `ELEVERR`, `WIFI|<dBm>`, `SET|<키>|<값>`(공유 설정). 패널에 LANcap 주소와 월패드 주소를 모두 표시.
- 시험: 빌드 호스트 `lo`에서 정상·키 불일치·무인증 시간 초과 확인, 실제 패널로 인증·연결 확인.
- `libdigest-sha-perl`을 `rootfs/packages.txt`에 추가(기본 이미지에는 `perl-base`만 있어 `Digest::SHA` 없음).

## 설계 원칙

- 유선 포트로는 아무것도 내보내지 않음: 브리지에 주소·ARP·IPv6·STP·멀티캐스트 스누핑 없음, GRO/LRO 끔.
- 브리지 MAC은 월패드 MAC으로 바꾸지 않음(자기 MAC 앞 프레임을 로컬로 처리해 서버→월패드 전달이 멈춤).
- 루트 읽기 전용 + 로그는 RAM(`Storage=volatile`). SD에 쓰는 것은 설정 파티션(`/var/lib/lancap`)의 `learned.conf`(학습값)와
  `settings.conf`(공유 설정)뿐이며, 값이 바뀔 때만 짧게 rw로 바꿔 씀.
- 비공개 값(`PANEL_KEY`, Wi-Fi 정보)은 `local.env`에만. 채팅·로그·커밋에 출력하지 않음.

## 앞으로 확인할 것

- 패드 호출 버튼 → 실제 서버 접수 → 도착까지(로그: `/run/lancap-watch/elev.log`, `journalctl -u lancap-events`).
- 차량 출차 패킷: 2026-12-07 아침 출차 때는 아파트 망에 아무것도 없었음(입차만 알리는 것으로 보임). 지하 공동현관의 장치 번호.
- 공동현관 호출 2단계(패널에서 받기·문 열기·음성): A 방식 승인, 기반 구현·netns 시험 통과, **기본 꺼짐**
  ([INTERCOM_RELAY.md](INTERCOM_RELAY.md) §9). 켜기 전에: 실제 통화 캡처 확인, 월패드에서 받고 문을 연 통화 2번(틀 확인), 사용자 확인.
- 안정성 점검(2026-12-08): 종료가 tcpdump 자식을 기다리며 영원히 멈추던 문제(재시작 때 8891 포트 사용 중), 신호 경합,
  관리 소켓·캡처 지연·통화 중 플래시 쓰기 등으로 루프가 멈추던 곳을 고침. 전체 netns 시험(10종) 10번 반복: 고친 뒤 10번 모두 통과
  (릴레이 41개 포함, 남는 프로세스 없음). 한 번 실패는 시험이 너무 엄격했던 것(패널 음성 순번 이음매, INTERCOM_RELAY.md §9).
- 성능 측정(2026-12-08, 보드): `lancap-events` 쉴 때 CPU 0.43 %·초당 약 1.5번 깨어남, RSS 7.9 MB(+ tcpdump 4개 11 MB), 사용 가능 메모리 42 MB.
  감시(`lancap-watch`·`lancap-elev-watch`)와 tcpdump가 16.6 MB·꾸준한 CPU의 절반 이상이지만 구현이 끝날 때까지 켜 둠(사용자 결정).
  고친 것: 패널·영상 링크 암호화 키스트림을 한 번에 XOR(10 KB 그림 7.5 → 5.9 ms/시청자, 바이트는 같음: 패널 쪽 변경 없음),
  릴레이 체크섬 C 합산, `%not_wallpad` 64개 제한, MAC 표가 찼을 때 5분 지난 것부터 정리. netns 10종 통과, 배포 후 실제 패널 2대 재접속 확인.
- 구현이 끝나면 감시를 수동 실행으로 전환(`WATCH=0`, `lancap_deploy.py`로 배포).
- T3U Plus 실제 처리량, 장시간 안정성.

## 엘리베이터 상태 조회 송신 (2026-12-06, 사용자 승인: 읽기 전용만)

- 이유: 월패드가 엘리베이터 화면을 열지 않으면 층 정보가 선로에 오지 않아, 수신만으로는 상태를 알 수 없음.
- 동작·안전장치·시험은 ELEVATOR_PROTOCOL.md "상태 조회(송신)" 절. 기본 꺼짐(`ELEV_POLL=0`), 커널 tc 옵션 5개와 응답 차단 필터가 있어야만 송신.
- 학습값(월패드·서버 주소, 다음 홉 MAC, 상태 요청 13바이트)은 `/var/lib/lancap/learned.conf`에 저장(바뀔 때만, 저장하는 동안만 루트 rw). "SD에 쓰지 않는다"의 의도적 예외.
- 패널 월패드 주소 문제: 패널은 첫 PING 전에 온 줄을 버림 → LANcap이 연결 직후 PING을 먼저 보냄. 패널은 주소가 60초 넘게 비면 재연결(`lancapRedial`).
- 시험은 WSL 네임스페이스(`scripts/test-elev-poll-netns.sh`)까지. **실제 보드·단지 서버, 읽기 전용 루트의 rw 전환 저장은 미시험.** 호출 송신은 미승인(코드 없음).
  (이 항목을 쓴 시점 기준. 호출 송신은 같은 날 승인·구현됨: 아래 "엘리베이터 호출".)
- 교훈: 이 파일(`lancap-events`)을 두 세션이 동시에 고쳐 한 번 덮어쓰기가 생김(`set_wallpad` 호출 유실, 복구함). 같은 파일은 한 세션씩.

## 엘리베이터 호출 (2026-12-06)
- 패드 올림/내림 버튼 → `CALL|U`/`CALL|D`(암호화·인증 링크) → LANcap이 학습한 요청의 마지막 바이트만 `02`/`01`로 바꿔 서버에 보냄.
  10초 안 재호출 거부, 자동 재시도 없음, 킬 스위치, 응답 차단 필터 필요. 접수는 응답 13바이트·인덱스 9=01로 판단, 아니면 `ELEVERR`.
- netns 시험 통과. **실제 서버**: 2026-12-06 23:29 KST와 23:44 KST에 패드의 내림 호출이 접수됨(첫 실제 호출).
  23:29에는 엘리베이터가 우리 층에 상태 `01`로 서 있다 내려가서 도착을 놓침(패드가 180초 동안 "호출됨") → 도착 규칙에 "우리 층 4번 연속" 추가.
  23:44에는 도착 `ELEV|<우리 층>|0|2`를 보냄.
- 지하층 표기는 모름: 층 바이트가 0이거나 0x60 이상인 응답을 로그에 남김(`journalctl -u lancap-events | grep basement`).
- 남은 일: 지하층 값 수집, 거절·고장 응답 관찰.

## 2026-12-06 오후~밤

### 무선 업데이트(OTA)와 설정 파티션
- 이미지 전체를 Wi-Fi로 올리는 `ota/lancap_ota.py update`(LOTA 패키지, AES-256-GCM, scrypt 키) — 보드에서 여러 번 끝까지 확인.
- 설정 파티션 p4(64 MB, `/var/lib/lancap`, 평소 읽기 전용): `learned.conf`(학습값), `local.conf`(덮어쓸 설정), `plates.conf`(차량 번호).
  OTA 뒤에도 유지됨을 확인. `lancap-config`가 라벨이 다르면(예전 OTA 영역이 남은 경우) 포맷.
- **스크립트·설정만 바뀌면 OTA 대신 `ota/lancap_deploy.py --host <보드>`**(SSH 복사 → 해시 확인 → 재부팅). 루트는 복사하는 동안만 rw.
  OTA는 커널·드라이버·바이너리·패키지가 바뀔 때만(사용자 결정).

### 엘리베이터
- 지하층: 층 바이트 0xff = B1, 0xfe = B2(부호 있는 바이트). 실제 순서 1 → ff → fe → ff → 4가 관측되어 유력, 실제 위치 대조는 안 함.
- 조회 주기: 기본 30초, 층·상태 변화·호출 접수·월패드 호출 관측 뒤 60초 동안 1초(`ELEV_POLL_FAST/HOLD`).
  1초 조회에서 출발 포트 16개로는 서버 쪽 TIME_WAIT과 겹쳐 실패 → **64개(40000~40063)**, 응답 차단 필터 마스크 0xffc0. 부하 시험 0 실패.
- 조회 실패 시 대기 시간이 2배씩 늘어남(최대 300초). 상한 코드가 주석 안에 들어가 있던 버그를 브로커 작업 중 발견해 수정.

### 상태 브로커 (2026-12-06 밤 ~ 12-07)
- `lancap-events`를 브로커로 다시 씀: 패널 여러 대, 토픽 저장소(`elev`/`call`/`wallpad`/`link`), v2 줄(`SUB`/`GET`/`ST`/`RES`), 호출 합치기,
  non-blocking 송신 큐, monotonic 시계, `lancap-ctl`. 자세한 내용은 [BROKER.md](BROKER.md) §8.
- 고친 것: 부팅 직후 타이머가 "방금 일어난 것"처럼 보이던 문제(초기값을 "한 번도 없음"으로), 재시작 뒤 월패드 주소·내 층을 모르던 문제,
  패드가 30~31초 조회 간격에 잠깐 흐려지던 문제(v1 패널에 마지막 값을 20초마다 다시 보냄), SSH로 `lancap-ctl`을 부를 때 Perl 로캘 경고.
- 배포는 `lancap_deploy.py --no-reboot` + `systemctl restart lancap-events`(월패드 링크는 끊기지 않음).

### 패드 링크
- 패드가 LANcap을 끊김으로 표시: 이벤트가 계속 오면 PING을 안 보내던 문제 → 이벤트와 관계없이 10초마다 PING. 패드도 모든 인증된 줄을 생존 신호로 셈.
- LANcap 링크가 끊기면 패드는 엘리베이터·월패드 주소 표시를 모두 `-`로(패드 쪽 수정).

### 감시 (읽기 전용)
- `lancap-watch`: 모든 프레임의 종류 집계(`census.txt`), 처음 보는 종류(`new.log`), 차량 번호 검색(UTF-8/CP949/UTF-16, `hits.log`).
- `lancap-elev-watch`: 엘리베이터 응답 바이트의 새 값(`elev.log`, 1 MB 회전). 우리 조회의 응답은 필터로 막혀 여기 안 보임.
- 둘 다 부팅 때 자동 시작(`WATCH=1`), 기록은 `/run/lancap-watch`(RAM).
- 지금까지 아파트 망에서 본 것: ARP, SSDP, 월패드↔서버 UDP 1719(6분마다 127/92바이트, 카운터 증가), TCP 7020. 차량 관련 패킷은 아직 없음.

### Wi-Fi 동글
- T3U Plus로 교체(88x2bu, 패치 없이 약 2.2 MB). 드라이버 정리와 다른 CPU용 빌드 스크립트: [../drivers/README.md](../drivers/README.md).
