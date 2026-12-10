# LANcap 빌드 방식

README.md의 "빌드 순서"를 실제로 돌린 절차와 함정까지 합친 기록입니다. 대상: EBYTE ECB41-PGE1N2-N(RK3506G2),
호스트: Windows 11 + WSL2 Ubuntu-22.04.

## 구성

| 위치 | 내용 |
|---|---|
| `D:\Project\HomeAuto\LANcap\ebyte\` | 키트(원본, git). 여기서 고치고 WSL로 복사해 빌드 |
| WSL `/home/builder/lancap-ebyte/` | 빌드용 복사본(`rsync`). `work/`(SDK 약 1.6GB, 외부 드라이버, rootfs)와 `local.env`는 여기서만 유지 |
| `work/sdk/output/firmware/update.img` | 결과 이미지(WSL 쪽) |
| `D:\Project\HomeAuto\LANcap\ebyte\work\sdcard\update.img` | SD 카드에 쓸 사본(`SDDiskTool` 폴더와 같이 있음) |

**빌드는 반드시 WSL 안에서.** `/mnt/d`(NTFS)에서 SDK를 돌리면 대소문자·속도 문제로 실패합니다.

## 비공개 값 (git 제외)

`local.env`에 둡니다. 예시는 `local.env.example`.

- Wi-Fi 이름·비밀번호
- `PANEL_PORT=8891`
- `PANEL_KEY`: 패널과 공유하는 64자리 16진수(32바이트) 키.
  생성: `od -An -N32 -tx1 /dev/urandom | tr -d ' \n'`
  `make-rootfs.sh`가 형식과 "예시값(0만) 그대로" 여부를 검사하고, 이미지의 `/etc/lancap/panel.conf`(모드 600)에 씁니다.
- 키 값은 채팅·로그·커밋에 출력하지 않습니다. 패널 쪽에는 값이 아니라 위치(파일·항목 이름)만 알립니다.

## 전체 이미지 빌드 (커널·rootfs를 바꿨을 때)

1. 키트를 WSL로 동기화(`work/`와 `local.env`는 제외하고 `local.env`는 모드 600으로 따로 복사):
   ```bash
   K=/home/builder/lancap-ebyte
   rsync -a --delete --exclude work --exclude local.env /mnt/d/Project/HomeAuto/LANcap/ebyte/ $K/
   install -m 600 /mnt/d/Project/HomeAuto/LANcap/ebyte/local.env $K/local.env
   cd $K
   ```
2. SDK 준비(여러 번 돌려도 안전): `scripts/fetch-sdk.sh`
   - `sdk.lock`의 고정 커밋으로 SDK, Realtek 드라이버(rtl8852au = TX20U, 88x2bu = T3U Plus) 받기
   - 오버레이 복사(`sdk-overlay/`), 패치 적용(`0001` WSL2 허용, `0002` rootfs 크기), 예전 `9[0-9]-lancap-*.sh` 훅 제거 후 새 훅 복사
   - TX20U는 메모리 줄임 패치(`sdk-overlay/extmod/rtl8852au-lancap-memory.patch`) 적용
3. 보드 설정 다시 읽기: `cd work/sdk && ./build.sh chip:rk3506:lancap_ebyte_rk3506g_sdmmc_defconfig`
   - 커널 조각 목록이 `lancap.config lancap-trim.config`인지 `output/.config`에서 확인(아니면 중단).
4. rootfs: `sudo scripts/make-rootfs.sh` (root 비밀번호를 두 번 묻습니다. 한/영 키가 영문인지 먼저 확인. 약 5분)
   - 실패하면 SDK 빌드를 하지 않습니다.
5. 펌웨어: `cd work/sdk && sudo ./build.sh > ~/full-build.log 2>&1`
   - 커널 설정이 바뀌면 커널 전체 재빌드(약 15분), 아니면 약 2분.
   - **SDK `build.sh`는 실패해도 종료 코드 0**: 로그의 `build_all succeeded`로 판단합니다.
   - 빌드 중에는 키트 소스를 고치지 말고 중간에 멈추지 않습니다.
6. 이미지 검사(아래 목록)를 **최종 `rootfs.img`에** 합니다(`debugfs -R "cat ..."`).
7. 통과하면 `update.img`를 `LANcap\ebyte\work\sdcard\update.img`로 복사하고 sha256을 비교합니다.

### 이미지 검사 항목

- 테스트 빌드 표시(`/etc/lancap/TEST-BUILD`) 없음, root 비밀번호 설정됨, SSH 공개키 일치
- 루트 읽기 전용(fstab `ro`), `/var/log` tmpfs, journald `Storage=volatile`
- `lancap-stream`(tcpdump 버퍼 16MB), `lancap-events` 서비스·활성화, `panel.conf` 존재(내용은 출력 안 함), `perl`·`Digest::SHA`
- SSH `CPUAffinity=0 2`, 브리지 GRO 개별 끄기, SD 캡처 서비스 없음
- 드라이버: `8852au.ko`(별칭 2357:013f), `88x2bu.ko`(별칭 2357:0138), mt7921u/mt76x2u/mt76x0u, usb_modeswitch·ZeroCD 규칙
- 막아 둔(mask) 유닛: apt-daily(+upgrade), dpkg-db-backup, motd-news, e2scrub_all, fstrim, systemd-rfkill, ldconfig, systemd-backlight@
- 커널: DRM·SOUND·BT 등 꺼짐, `scripts/check-kernel-config.sh` 통과

### 알려진 함정

- 읽기 전용 루트와 안 맞는 서비스는 `systemctl disable`이 아니라 **`mask`**로 막습니다.
  `list-unit-files | grep -q`를 `pipefail` 아래에서 쓰면 조용히 건너뜁니다.
- `ldconfig.service`: 첫 부팅 리사이즈 중 루트가 잠깐 rw였다가 ro로 돌아가 실패 → mask.
- 검사 스크립트에서도 `cmd | grep -q`는 조기 종료가 파이프를 깨뜨릴 수 있어 `-q` 없이 `/dev/null`로 보냅니다.
- `--build-property`류로 코어 캐시를 건드리는 설정은 쓰지 않습니다.
- 큰 파일은 이미지에 넣을 때 `make-rootfs.sh` 안에서 고정 해시로 받습니다(펌웨어 등).

## SD 카드 쓰기

`work\sdcard\SDDiskTool`로 `update.img`를 기록(사용자가 직접). 첫 부팅에 `resize-all.service`가 rootfs를 SD 크기로 늘립니다.
이미지를 만든 것만으로 카드가 바뀌지는 않습니다.

## 무선 갱신 (이미지 재기록 없이)

가능: 스크립트, 서비스 파일, `panel.conf`, 커널 모듈, perl 모듈. 불가: 커널 자체와 rootfs 이미지(SD 재기록 필요).

1. 바꾼 파일만 담은 tar를 만듭니다(경로는 `/` 기준, 소유자 root). `panel.conf`는 `local.env`의 `PANEL_` 줄만 뽑아 모드 600으로 넣고,
   키가 들어 있으므로 tar는 스크래치 폴더에만 두었다가 업로드 후 지웁니다.
2. 보드에 올려 풉니다(SSH 키 `~\.ssh\lancap_root`, Wi-Fi 주소는 `ip -br addr show wlan0`):
   ```sh
   mount -o remount,rw /
   tar -C / -xf /tmp/deploy.tar
   sync
   mount -o remount,ro /
   systemctl daemon-reload && systemctl restart lancap-events
   ```
3. `journalctl -u lancap-events`와 `lancap-ctl`로 동작 확인(지금 도는 것은 C 바이너리 `lancap-events-c`; Perl 스크립트를 고쳤다면 `perl -c`로 문법 확인).
4. 무선으로 올린 변경도 키트 소스에 이미 있어야 하고, 다음 전체 이미지에 같은 내용이 들어갑니다.

## C 프로그램 빌드·시험 (2026-12-10)

`lancap-events`·`lancap-ctl`(`events/`), `lancap-wifi`(`wifi/`), `lancap-relay`(`relay/`)는 C입니다. 공용 코드는 `common/`. 산출물은 `work/`(git 제외).

| 스크립트 | 모드 | 산출물 |
|---|---|---|
| `scripts/build-events.sh` | (없음)=보드, `host`, `asan`, `test`(단위 시험 실행) | `work/events-build/lancap-events`, `lancap-ctl`, `-host`, `-asan` |
| `scripts/build-relay.sh` | (없음)=보드, `host`, `asan`, `unit`(단위 시험 실행) | `work/relay-build/lancap-relay`, `-host`, `-asan` |
| `scripts/build-wifi.sh` | (없음)=보드, `host`, `asan` | `work/wifi-build/lancap-wifi`, `-host`, `-asan` |

- 보드용은 SDK 툴체인(armhf, 정적 링크)으로 만들고 **WSL의 builder 사용자로** 돌립니다: `su builder -c "bash scripts/build-events.sh board"`.
  root로 돌리면 새 바이너리가 생기지 않습니다(전에 낡은 바이너리를 배포한 적 있음).
- EUC-KR 표(`events/euckr.c`용)는 빌드 때 `scripts/gen-euckr.py`가 파이썬 cp949 코덱에서 만듭니다(저장소에 두지 않음).
- 시험: `scripts/test-*-netns.sh` 26개(WSL root, `flock /tmp/lancap-netns.lock` 아래에서 하나씩). `EVENTS_CMD`·`CTL_CMD`·`WIFI_CMD`로 시험할
  구현(Perl, C, ASan)을 고릅니다. 예: `EVENTS_CMD=$PWD/work/events-build/lancap-events-asan CTL_CMD=$PWD/work/events-build/lancap-ctl-host bash scripts/test-pages-netns.sh`.
  시험 도중에 다시 빌드하면 돌던 시험이 깨집니다.
- 배포: `ota/lancap_deploy.py`가 오버레이 파일과 함께 위 보드용 바이너리 4개를 올립니다(`lancap-events-c`, `lancap-ctl-c`, `lancap-wifi-c`, `lancap-relay`).
  `scripts/make-rootfs.sh`도 같은 4개를 이미지에 넣습니다(빌드되어 있을 때).
- 배포 뒤: 서비스 재시작(`lancap-relay`를 다시 시작하면 월패드 통신이 몇 초 끊김), `mount -o remount,ro /`, `journalctl -u lancap-events`와 `lancap-ctl`로 확인.
  `/var/lib/lancap`은 별도 파티션(읽기 전용)이라 `local.conf`를 손으로 고칠 때는 그 파티션을 잠깐 rw로.
- Perl로 되돌리기: `touch /run/lancap-use-perl` 뒤 서비스 재시작.

## 확인 (보드에서, 읽기 전용)

- `systemctl --failed`(비어 있어야 함), `ip -br addr show wlan0`
- 유선 무송신: `/sys/class/net/eth0|eth1|br0/statistics/tx_packets`가 상대 포트 rx 이상으로 늘지 않고 `br0` 송신은 0
- 부하 시험: 풀 부하에서 `lancap-stream` 드롭 0(SSH를 CPU0/2에 고정하고 tcpdump 버퍼 16MB로 해결)

## 엘리베이터 상태 조회(`ELEV_POLL`)

사용자가 2026-12-06 채팅에서 **읽기 전용 상태 조회만** 승인했습니다(호출 송신은 승인 전이라 코드 없음 — 쓴 시점 기준, 같은 날 승인·구현됨: 아래 "엘리베이터 호출"). 그래서 `lancap-events`·`lancap-bridge`·
`lancap.conf`·`lancap.config`의 해당 코드는 이미지에 들어갑니다. 이미지 기본값은 `ELEV_POLL=0`(꺼짐)이고, 켜는 것은 보드의 `lancap.conf`에서 합니다.
범위·안전장치는 [ELEVATOR_PROTOCOL.md](ELEVATOR_PROTOCOL.md)의 "상태 조회(송신)" 절.

- 커널에 `NET_SCHED`·`NET_CLS_ACT`·`NET_SCH_INGRESS`·`NET_CLS_U32`·`NET_ACT_GACT`가 필요합니다(`lancap.config`). 이 항목이 들어간 이미지부터 포함됩니다.
- 학습값은 `/var/lib/lancap/learned.conf`에 저장됩니다(월패드 요청이 바뀔 때만, 저장하는 동안만 루트를 잠깐 rw). 위 "동작 중 SD에 쓰지 않는다"의 의도적 예외입니다.
- 바뀐 파일만 있을 때의 지름길(2026-12-06 사용, `make-rootfs.sh`의 비밀번호 입력 없이): `work/rootfs`에 바뀐 파일만 같은 모드로 덮어쓰고
  `make-rootfs.sh`와 같은 명령(`tar -C work/rootfs --numeric-owner -czpf work/sdk/ubuntu/ubuntu_24.04.3.tar.gz .`)으로 묶은 뒤 `sudo ./build.sh`.
  패키지·드라이버·root 비밀번호·`panel.conf`는 직전 `make-rootfs.sh` 결과 그대로입니다. 그 외 변경(패키지, 비밀번호, 키)은 정식 절차로.
- 이전 이미지는 `work\sdcard\update.prev.img`로 남겨 두었습니다(되돌리기용).
- 시험: `scripts/test-elev-poll-netns.sh`(WSL, 네임스페이스). 실제 보드·서버: 2026-12-06 밤 브로커 이전 코드로 상태 조회가 응답을 받고 호출이 접수되어
  도착을 봤습니다([ELEVATOR_PROTOCOL.md](ELEVATOR_PROTOCOL.md)). 지금 코드의 실제 서버 동작은 미확인([BROKER.md](BROKER.md) §8 "아직 확인하지 못한 것").

### 엘리베이터 호출(`ELEV_CALL`) — 사용자 요청 2026-12-06
- 이미지 기본값은 꺼짐(`ELEV_CALL=0`). 켜려면 보드의 `/etc/lancap/lancap.conf`에서 `ELEV_CALL=1`(그리고 `ELEV_POLL=1`) 후 `lancap-events` 재시작.
- 패드→LANcap 명령 채널(`C|seq|ct|tag`)이 추가되어 패드 펌웨어도 같이 올려야 호출 버튼이 동작합니다.
- 시험: `scripts/test-elev-call-netns.sh`, `scripts/test-elev-poll-netns.sh`. 두 스크립트는 netns 이름을 공유하므로 **순서대로** 실행.
- 실제 단지 서버: 2026-12-06 밤 브로커 이전 코드로 패드의 호출이 접수되고 도착을 봤습니다. 지금(브로커) 코드로는 실제 서버에서
  미확인입니다([BROKER.md](BROKER.md) §8).
