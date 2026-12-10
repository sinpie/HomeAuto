# LANcap / ebyte — ECB41-PGE1N2-N 최소 Ubuntu 포팅

EBYTE ECB41-PGE1N2-N(RK3506G2)에 **LANcap에 필요한 것만 든 Ubuntu**를 올리는 빌드 키트와, 그 위에서 도는 LANcap 프로그램
(투명 브리지, 이벤트 전달, 엘리베이터 상태 조회·호출, 감시)입니다. 보드에 설치되어 동작 중입니다.

문서: [작업 기록(STATUS.md)](STATUS.md) · [빌드(BUILD.md)](BUILD.md) · [무선 업데이트·배포(OTA.md)](OTA.md) ·
[엘리베이터 프로토콜](ELEVATOR_PROTOCOL.md) · [상태 브로커](BROKER.md) · [Wi-Fi 드라이버](../drivers/README.md) · [케이스](../case/README.md)

## 무엇을 쓰고 무엇을 쓰지 않나

| 구성 | 출처 | 비고 |
|---|---|---|
| U-Boot, 커널 6.1 소스, 보드 DTS, 파티션·빌드 스크립트 | [markbirss/rk3506-ubuntu](https://github.com/markbirss/rk3506-ubuntu) `e-byte` 브랜치, 커밋 고정(`sdk.lock`) | **커뮤니티 저장소(공식 아님)**, README상 비상업용 |
| 루트 파일 시스템 | **Ubuntu 공식 Ubuntu Base 24.04.5 armhf** (cdimage.ubuntu.com, SHA256 검증) | 커뮤니티 저장소의 미리 만든 Ubuntu 압축 파일은 **쓰지 않음** |
| 추가 패키지 | `rootfs/packages.txt` (공식 저장소 apt, 권장 패키지 제외) | systemd, udev, kmod, iproute2, ethtool, wpasupplicant, iw |

## LANcap 동작 (사용자 요구사항 2026-12-05)

```
아파트 서버 ── [이더넷1 = WAN_IF] LANcap [이더넷2 = LAN_IF] ── 기존 월패드(홈오토)
                                  │ Wi-Fi(USB 동글, Archer T3U Plus 사용 중)
                                  └── HomePanel (이벤트 전달, 엘리베이터 호출)
```

| 단계 | 내용 | 상태 |
|---|---|---|
| 1 | **투명 브리지 + 전체 패킷 모니터링**으로 프로토콜 분석 | 보드에서 동작 확인 |
| 2 | 패킷에서 정보를 모아 Wi-Fi로 HomePanel에 전달(`lancap-events`): 월패드 주소, 엘리베이터 층·방향·호출 | 보드·패드에서 동작 확인 |
| 2a | 엘리베이터 상태 조회(읽기 전용, 30초 / 변화·호출 뒤 60초 동안 1초)와 패드의 호출 송신 | 보드에서 동작. 실제 서버에서 호출 접수·도착 확인(2026-12-06, 브로커 이전 코드). 지금 코드로는 실제 서버 미확인([BROKER.md](BROKER.md) §8) |
| 2b | 상태 브로커: 여러 패널, 캐시 응답, 동시 push, 호출 합치기([BROKER.md](BROKER.md)), 확인은 `lancap-ctl` | 동작 중(패드는 v1 줄) |
| 감시 | `lancap-watch`(모든 프레임, 새 종류, 차량 번호 검색), `lancap-elev-watch`(엘리베이터 바이트), RAM 로그 | 부팅 때 자동 시작(`WATCH=1`) |

**월패드 MAC 사용 방식.** 월패드가 보낸 프레임을 바꾸지 않고 그대로 넘기므로 아파트 서버는 원래 월패드 MAC만 봅니다.
LANcap 자체는 유선 쪽에 **프레임을 만들어 보내지 않습니다**(주소 없음, ARP 끔, IPv6 커널에서 끔, STP 끔).
브리지 MAC을 월패드 MAC으로 **바꾸지 않습니다**. 리눅스 브리지는 자기 MAC으로 오는 프레임을 자기 것으로 받아
서버→월패드 전달이 끊기기 때문입니다.
LANcap이 월패드 주소로 서버에 **직접 송신**하는 것은 사용자가 승인한 두 가지뿐입니다: 엘리베이터 상태 조회(읽기 전용)와
패드의 엘리베이터 호출(2026-12-06 승인). 서버의 응답은 커널 필터로 월패드 쪽에 가지 않게 막습니다(ELEVATOR_PROTOCOL.md).

| 파일 | 역할 |
|---|---|
| `rootfs/overlay/etc/lancap/lancap.conf` | 포트 이름(WAN_IF/LAN_IF). 보드에서 eth0/eth1 확인됨 |
| `.../sbin/lancap-bridge` + `lancap-bridge.service` | 부팅 초기에 br0 생성(주소 없음, 멀티캐스트 스누핑 끔, LLDP·802.1X 전달, GRO 끔), 포트 인터럽트를 CPU1/CPU2로 분산 |
| `.../sbin/lancap-stream` | 월패드 포트의 모든 프레임을 pcap으로 **표준 출력에** 보냄(보드에 저장 안 함). PC에서 SSH로 실행 |
| `10-lancap-wired.link`, `11-lancap-bridge.network` | 포트 이름을 커널 이름(eth0/eth1)으로 고정, networkd가 br0를 건드리지 않음 |
| `80-lancap-wlan.rules` | Wi-Fi 동글이 나타나면(부팅 중이든 나중에 꽂든) wpa_supplicant@wlan0 시작 |
| `.../sbin/lancap-events` + `.service` | 패널 링크(비콘·인증·암호화), 이벤트 전달, 엘리베이터 상태 조회·호출 |
| `.../sbin/lancap-config` + `.service` | 설정 파티션(`/var/lib/lancap`: 학습값·`local.conf`·차량 번호) 준비, 없으면 포맷 |
| `.../sbin/lancap-watch`, `lancap-elev-watch`, `lancap-watch-run` + `.service` | 읽기 전용 감시, `/run/lancap-watch`(RAM)에 기록. `WATCH=0`이면 시작 안 함 |
| `ota/lancap_ota.py`, `lancap-ota`, `ota-init` | 무선 이미지 업데이트(암호화 패키지, A/B 없이 p5 영역 경유) |
| `ota/lancap_deploy.py` | 스크립트·설정만 SSH로 복사하고 재부팅(이미지 업데이트 불필요할 때) |

**SD/NAND에는 아무것도 쓰지 않습니다(사용자 요구 2026-12-05).** 루트는 읽기 전용으로 마운트하고
`/tmp`, `/var/tmp`, `/var/log`, 시간 동기화 상태는 RAM(tmpfs), 시스템 로그도 RAM에만 둡니다(재부팅하면 사라짐).
소프트웨어를 고칠 때만 `mount -o remount,rw /` 후 작업하고 재부팅합니다.

**PC에서 실시간 보기(Wi-Fi, SSH root 키 로그인만):**

```powershell
cmd /c "ssh -c chacha20-poly1305@openssh.com -i %USERPROFILE%\.ssh\lancap_root root@<보드 IP> lancap-stream | ""C:\Program Files\Wireshark\Wireshark.exe"" -k -i -"
```

`-c chacha20-poly1305@openssh.com`: 이 보드에서는 chacha20이 AES보다 빠릅니다(SSH 123 대 91 Mbit/s).
PC 유선이 LANcap 브리지 뒤(100 Mbit/s)에 있으면 SSH가 그쪽으로 갈 수 있으니, 전체 선로를 볼 때는 PC의 Wi-Fi 주소로
나가게 `-b <PC Wi-Fi IP>`를 더합니다.

(PowerShell 파이프는 바이너리를 바꿀 수 있어 `cmd /c`로 넘깁니다.) PC에 저장하려면 `... lancap-stream > wallpad.pcap`.
사용법: `lancap-stream [-c 개수] [-s 앞부분 바이트] [tcpdump 필터]`, 예: `lancap-stream -s 128 not arp`.
보드 자신의 주소(Wi-Fi)로 오가는 프레임은 기본으로 뺍니다(PC가 브리지 뒤에 있을 때 스트림이 자기 자신을 다시 잡는 것 방지).

**성능 (2026-12-06 실측, NAS → 보드 → PC):**

| 항목 | 결과 |
|---|---|
| 브리지 전달 | 94.0 Mbit/s(7,786 pps, 1514바이트 프레임), 드롭 0 — 100 Mbit/s 선로 한계 |
| 그때 CPU | 수신 포트 담당 코어 약 18%, 나머지 거의 0 (남는 CPU를 dd로 측정) |
| 보드 안 전체 캡처(tcpdump → /dev/null) | 170,363개 캡처, 커널 드롭 0, 코어당 추가 5~14% |
| Wi-Fi(MT7601UN) 보드 ↔ PC | 0.7~1.6 Mbit/s — 동글 불량(PC에 꽂아도 같음) |
| Wi-Fi(Archer TX20U, 8852au + 메모리 패치) | 5 GHz 80 MHz, -42 dBm. 인터넷 → 보드 189~281 Mbit/s, 보드 → PC(Wi-Fi) TCP 156, SSH chacha20 123 Mbit/s |
| 브리지 94 Mbit/s + 전체 캡처를 Wi-Fi로(TX20U) | 스트림 약 96 Mbit/s, **커널 드롭 0**(3회 중 3회), 60초 ping 손실 0 (평균 6 ms) |
| 그때 병목 | 스트림의 SSH 암호화(코어 하나의 약 80%). SSH가 eth0 인터럽트 코어(CPU1)에 앉으면 드롭 0.3~6.8% → SSH를 CPU0/2로 고정, tcpdump 버퍼 16 MB |
| TX20U 드라이버 메모리 | 약 20 MB(원본 약 56 MB는 할당 실패로 접속 불가), 로드 후 MemAvailable 48 MB |

TX20U면 선로 전체(약 94 Mbit/s)를 Wi-Fi로 실시간 전송할 수 있습니다. 그래도 tcpdump가 끝날 때 알려주는 드롭 수는 확인하세요.

**Wi-Fi 동글 드라이버** (USB에 꽂으면 자동 로드, 안 꽂으면 메모리 사용 없음):

| 동글 | USB ID | 드라이버 | 상태 |
|---|---|---|---|
| TP-Link Archer TX20U | 처음 0bda:1a2b(드라이버 CD) → usb_modeswitch → 2357:013f | `8852au`(lwfinger/rtl8852au + `sdk-overlay/extmod/rtl8852au-lancap-memory.patch`) | 보드에서 확인 |
| TP-Link Archer T3U Plus | 2357:0138 | `88x2bu`(morrownr/88x2bu-20210702) | **사용 중**: 5 GHz, 링크 867 Mbit/s, -33~-49 dBm(실제 처리량 미측정) |
| MT7601U/MT76x0U/MT76x2U/MT7921U | | 커널 내장 | MT7601UN만 보드에서 확인(불량) |

**주의:** 보드가 꺼지거나 재부팅되면 브리지가 없으므로 **월패드와 아파트 망 연결이 끊깁니다**(바이패스 회로 없음).

## 프로그램과 소스 위치 (2026-12-10)

| 폴더 | 내용 |
|---|---|
| `events/` | `lancap-events`(C): 캡처, 패드 링크, 엘리베이터 조회·호출, 공동현관·차량 이벤트, 통화 기록, 단지 서버 페이지. `lancap-ctl.c` |
| `relay/` | `lancap-relay`(C): 두 유선 포트 사이의 L2 중계와 브로커 링크(엘리베이터 캐시, 등록, 공동현관 통화 응답) |
| `wifi/` | `lancap-wifi`(C): 집 Wi-Fi에 못 붙을 때 설정용 망 |
| `common/` | 공용 코드(SHA-256, 버퍼, 설정 파일, 자식 프로세스, 저장, 로그, TCP 조립) |
| `rootfs/overlay/` | 보드에 그대로 올라가는 파일. `usr/local/sbin`의 Perl `lancap-events`·`lancap-ctl`·`lancap-wifi`는 C 바이너리가 있으면 넘겨주는 예비 구현 |
| `scripts/` | 빌드(`build-*.sh`), 이미지(`make-rootfs.sh`), netns 시험(`test-*-netns.sh`) |
| `tests/` | 시험용 가짜 패드·서버·검사 스크립트 |
| `ota/` | 전체 이미지 OTA와 파일 배포(`lancap_deploy.py`) |

문서: 현재 상태·이력 [STATUS.md](STATUS.md), 빌드·배포 [BUILD.md](BUILD.md), 패드 줄 형식 [WALLPAD_PROXY.md](WALLPAD_PROXY.md),
브로커 [BROKER.md](BROKER.md), 공동현관 통화 [INTERCOM_RELAY.md](INTERCOM_RELAY.md), 엘리베이터 [ELEVATOR_PROTOCOL.md](ELEVATOR_PROTOCOL.md),
Wi-Fi 설정 망 [WIFI_SETUP.md](WIFI_SETUP.md), 전력 [POWER.md](POWER.md), OTA [OTA.md](OTA.md).

## SDK 코드에서 확인한 사실 (커밋 3a2e0ddf)

- 보드 DTS `rk3506g-ebyte-sd-v10-sdmmc.dts`: `model = "EBYTE RK3506G(QFN128) V10 Board"`.
  - `gmac0`, `gmac1` 모두 `phy-mode = "rmii"`, PHY는 각각 MDIO 주소 1, 2. DTS가 JLSemi PHY 헤더를 씁니다.
  - USB: `usb20_otg0`(OTG), `usb20_otg1`(host).
- 커널 기본 설정 `rk3506_luckfox_defconfig`: `PACKET=y`, `BRIDGE=y`, `STMMAC_ETH=m`, `DW_WATCHDOG=y`,
  **`IPV6` 꺼짐**, **무선 드라이버 전부 꺼짐**. 블루투스·사운드·DRM 화면은 켜짐.
  JLSemi PHY 전용 드라이버 설정은 보이지 않음 → 일반 PHY 드라이버로 동작할 것으로 보이나 **확인 안 됨**.
- SDK의 Ubuntu 단계(`mk-ubuntu.sh`)는 `ubuntu/ubuntu_24.04.3.tar.gz`를 풀고 후처리 훅(모듈 설치, fstab, 소유자 정리)을 돌린 뒤
  ext4 이미지를 만듭니다. → 이 자리에 공식 Ubuntu Base로 만든 최소 rootfs를 넣습니다(파일 이름은 SDK가 고정).
- EBYTE용 보드 설정은 U-Boot 설정·호스트 이름·파티션 파일을 Luckfox Lyra 것에서 가져다 씁니다.

## 이 키트가 바꾸는 것

1. 보드 설정 `lancap_ebyte_rk3506g_sdmmc_defconfig`: EBYTE 설정 복사본. 호스트 이름 `lancap`,
   화면 커널 조각(`rk3506-display.config`) 대신 `lancap.config`.
2. 커널 조각 `lancap.config`: 지우는 것 없이 **추가만**(설정 확인용 `/proc/config.gz`, systemd 요구 항목, Wi-Fi 공통 스택).
   커널 내장 동글 드라이버는 `CONFIG_MT7601U/MT76x0U/MT76x2U/MT7921U=m`(펌웨어는 make-rootfs가 고정 해시로 설치).
   Realtek 동글(TX20U, T3U Plus)은 커널 밖 드라이버: `sdk-overlay/device/rockchip/common/post-hooks/92-*`, `93-*`가
   rootfs 단계 뒤에 SDK 커널로 빌드해 넣습니다(소스는 `sdk.lock`에 커밋 고정, fetch-sdk가 받음).
   `lancap-trim.config`(블루투스·사운드·화면 제거)는 2단계에서 선택.
4. SDK 패치 `sdk-overlay/patches/*.patch`(fetch-sdk가 적용, 다시 돌려도 안전): `0001` WSL2 빌드 허용(WSL1과 `/mnt/<드라이브>`는 거부),
   `0002` Ubuntu rootfs 이미지 크기 계산(작은 파일이 많은 최소 rootfs에서 SDK 계산이 모자라 `mkfs.ext4`가 실패함).
3. rootfs: 문서·man·로캘 제외, 권장 패키지 제외. 유선 포트는 networkd가 **관리하지 않음**(DHCP·주소 없음),
   Wi-Fi(`wlan0`)만 DHCP. IPv6는 커널에서 꺼져 있어 유선 포트로 IPv6 자동 패킷이 나가지 않습니다.

## 빌드 순서 (x86_64 Linux 호스트 필요)

Windows에서는 **WSL2 + Ubuntu 22.04**(SDK dockerfile과 같은 버전)를 씁니다. 처음 한 번 `scripts/wsl-setup.sh`로
빌드 사용자(`builder`)와 SDK dockerfile의 패키지를 설치합니다(권장 패키지 제외, `nano`·`p7zip-rar` 제외).

```powershell
wsl -d Ubuntu-22.04 -u root -- bash /mnt/d/Project/HomeAuto/LANcap/ebyte/scripts/wsl-setup.sh builder
wsl --terminate Ubuntu-22.04
```

**작업 폴더는 WSL 안(`~/`)에 둡니다.** `/mnt/d`(NTFS)는 대소문자를 구분하지 않고 느려서 SDK 빌드에 쓰지 않습니다.
아래 명령은 WSL에서 이 키트를 `~/lancap-ebyte`로 복사한 뒤 그 안에서 실행합니다.

```bash
cp local.env.example local.env          # Wi-Fi 이름·비밀번호 입력 (git 제외)
scripts/fetch-sdk.sh                    # SDK 고정 커밋 받기(약 1.6GB) + 오버레이 복사 + 패치
sudo scripts/make-rootfs.sh             # 공식 Ubuntu Base → 최소 rootfs → SDK 위치 (root 비밀번호 입력)
cd work/sdk
./build.sh chip:rk3506:lancap_ebyte_rk3506g_sdmmc_defconfig   # 보드 설정 선택 (처음 한 번)
sudo ./build.sh                         # U-Boot·커널·rootfs·펌웨어 (Ubuntu rootfs는 root 권한 필요)
../../scripts/check-kernel-config.sh    # 커널 설정 확인 (보드에서는: scripts/check-kernel-config.sh /proc/config.gz)
```

**SDK `build.sh`는 실패해도 종료 코드 0을 돌려줄 때가 있습니다.** 로그의 `build_all succeeded`와 출력 파일로 판단하세요.
개발 PC의 WSL2에서 처음 빌드는 커널 약 10분, 이후 전체 빌드 약 2분.

출력(`work/sdk/output/firmware/`, 묶음은 `output/update/`):

| 파일 | 내용 |
|---|---|
| `update.img` | 전체 펌웨어 묶음(약 170MB). SD 카드 기록용 |
| `MiniLoaderAll.bin`, `uboot.img`, `boot.img`, `rootfs.img`, `parameter.txt` | 개별 이미지와 GPT 배치(rootfs는 `grow`: 첫 부팅 `resize-all.service`가 SD 크기로 늘림) |

SD 카드 기록은 EBYTE 공식 페이지에 이름이 나온 SDDiskTool로 합니다(`update.img`). 도구 절차는 보드 받은 뒤 확인합니다.

## 아직 확인 안 된 것

- 지금(브로커) 코드에서 패드의 엘리베이터 호출이 실제 단지 서버에서 끝까지(접수 → 도착) 동작하는지, 호출 직후 1초 조회와 30초 복귀.
  (브로커 이전 코드로는 2026-12-06 밤 실제 서버에서 접수·도착을 확인: [ELEVATOR_PROTOCOL.md](ELEVATOR_PROTOCOL.md).)
- 지하층 표기(0xff = B1, 0xfe = B2)가 실제 엘리베이터 위치와 맞는지(값의 순서로는 매우 유력).
- 차량 입·출차 알림 패킷: 아직 선로에서 못 봄(감시 중).
- T3U Plus 실제 처리량, 두 동글의 장시간 안정성.
- 시리얼 콘솔 로그인(`ttyFIQ0`). 비루트 사용자가 SDK를 돌릴 때 setuid 유지 여부(root 로그인만 쓰므로 영향 작음).

(보드 부팅, 포트 이름 `eth0`/`eth1`, SD 카드 기록, MT7601UN 인식은 확인됨 — STATUS.md)
