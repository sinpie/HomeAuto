# LANcap USB Wi-Fi 드라이버 (TP-Link Archer TX20U / T3U Plus)

ECB41(RK3506, 커널 6.1.99, RAM 약 97 MB)에서 쓰는 USB Wi-Fi 어댑터 두 종의 리눅스 드라이버 정리.
커널(6.1)에 이 칩들의 USB 드라이버가 **없어서** 외부(out-of-tree) 모듈을 SDK 빌드에 끼워 넣어 빌드한다.

> 이 폴더는 보드 종류와 무관한 공용 위치다. 아래 빌드·경로는 현재 쓰는 ECB41(`LANcap/ebyte/`) 기준이며, 다른 보드에 쓰려면 SDK 커널 소스·툴체인만 바꿔 같은 방식(외부 모듈 빌드 + 메모리 패치)을 적용하면 된다(다른 보드에서는 시험하지 않음).
>
> 이 폴더는 **다른 CPU 프로젝트에도 가져다 쓸 수 있게 자기완결**로 만들었다(§9 "다른 CPU 프로젝트에서 쓰기"). `patches/`, `rootfs/`, `sources.lock`, `build-driver.sh`는 LANcap 원본(§2)의 복사본이며, 원본을 고치면 이쪽도 맞춰야 한다.

## 1. 어댑터와 드라이버

| 어댑터 | 칩 | USB ID | 모듈 | 소스(고정한 커밋) | 상태 |
|---|---|---|---|---|---|
| Archer TX20U | RTL8852AU (Wi-Fi 6) | ZeroCD `0bda:1a2b` → 모드 전환 후 `2357:013f` | `8852au.ko` | lwfinger/rtl8852au `865ab0fa91471d595c283d2f3db323f7f15455f5` | 메모리 패치 필요. 5 GHz 80 MHz에서 내려받기 189–281 Mbit/s, 보드→PC 123 Mbit/s 실측 (2026-12-06) |
| Archer T3U Plus | RTL8812BU | `2357:0138` | `88x2bu.ko` | morrownr/88x2bu-20210702 `418d71cc00cd18b4a671f8c49ecce9b19cbfd3c9` | 패치 불필요. 현재 보드에 장착, 5 GHz 연결 확인. 링크 속도 867 Mbit/s(신호 -33~-49 dBm)만 확인, **실제 처리량은 측정하지 않음** |

SDK: markbirss/rk3506-ubuntu (e-byte) `3a2e0ddf511bbcd3f2afc1ff6cb015f302248020`. 세 커밋 모두 `LANcap/ebyte/sdk.lock`에 고정되어 있다.

보드에서 확인한 값(T3U 장착 상태): `88x2bu` 2,218,066 B, `cfg80211` 178,007 B, 모듈 경로 `/lib/modules/6.1.99/extra/`, MemTotal 99,616 kB / MemAvailable 약 50 MB.
`modinfo`의 alias에는 TP-Link 외에 같은 칩의 다른 제조사 ID도 들어 있다.

## 2. 파일 위치 (원본)

| 무엇 | 경로 (`LANcap/ebyte/` 기준) |
|---|---|
| 소스 가져오기(커밋 고정) | `scripts/fetch-sdk.sh` (`fetch_ext rtl8852au …`, `fetch_ext 88x2bu …` → `work/extmod/`) |
| 소스 커밋 목록 | `sdk.lock` |
| TX20U 빌드 훅 | `sdk-overlay/device/rockchip/common/post-hooks/92-lancap-rtl8852au.sh` |
| T3U 빌드 훅 | `sdk-overlay/device/rockchip/common/post-hooks/93-lancap-88x2bu.sh` |
| TX20U 메모리 줄이는 패치 | `sdk-overlay/extmod/rtl8852au-lancap-memory.patch` |
| 커널 설정 조각 | `sdk-overlay/kernel-6.1/arch/arm/configs/lancap.config` (CFG80211/MAC80211 모듈, 대체용 in-tree MT76 계열) |
| ZeroCD 처리 | `rootfs/overlay/etc/modprobe.d/lancap-zerocd.conf`, `etc/udev/rules.d/81-lancap-zerocd.rules` |
| 인터페이스 이름·supplicant | `rootfs/overlay/etc/udev/rules.d/80-lancap-wlan.rules`; 이름 고정(wlan0)은 `rootfs/overlay/etc/systemd/network/20-lancap-wlan.link` |
| T3U 모듈 옵션 | 보드의 `/etc/modprobe.d/88x2bu.conf` (훅이 설치) |

## 3. 빌드 방법

드라이버는 **이미지 빌드의 일부**로 만들어진다. 따로 `make`를 돌릴 필요가 없다.

1. `scripts/fetch-sdk.sh` — SDK와 두 드라이버 소스를 `sdk.lock`의 커밋으로 받는다(`work/extmod/rtl8852au`, `work/extmod/88x2bu`). 훅 `9x-lancap-*.sh`를 SDK에 복사한다.
2. SDK 이미지 빌드 중 커널·rootfs가 만들어진 뒤 post-hook이 실행된다. 각 훅이 하는 일:
   - 소스를 임시 위치로 복사(TX20U는 메모리 패치 적용)
   - SDK 커널 소스를 대상으로 외부 모듈 빌드:
     `make ARCH=$RK_KERNEL_ARCH CROSS_COMPILE=$RK_KERNEL_TOOLCHAIN KSRC=$KDIR KVER=$KREL modules`
   - `strip --strip-debug` 후 `lib/modules/$KREL/extra/*.ko`로 설치, `depmod`
3. 모듈은 이미지에 포함되므로 **갱신은 OTA 이미지**(`ota/lancap_ota.py update`)로 한다. 스크립트/설정 파일만 바꾸는 경우의 `lancap_deploy.py`는 드라이버(.ko)를 다루지 않는다.

주의
- 반드시 **SDK가 만든 커널 소스·설정**으로 빌드한다(`vermagic`이 같아야 로드됨). 다른 6.1 커널로 빌드한 .ko는 로드되지 않는다.
- 외부 모듈이라 로드할 때 `loading out-of-tree module taints kernel` 메시지가 난다(정상).
- 빌드 시간·캐시: 드라이버만 바뀌어도 이미지 재생성이 필요하다. 

## 4. TX20U(RTL8852AU) 메모리 줄이기

### 증상
순정 드라이버를 올리면 보드(RAM 약 97 MB)에서
- 드라이버가 약 **56 MB**를 잡아 `MemAvailable`이 **10 MB**까지 떨어졌다.
- 그 결과 `phl_register_tx_ring`의 order-6 `kmalloc`이 실패해 **연결(association)이 되지 않았다.**

### 원인
데스크톱용 기본값(버퍼·링 크기)을 그대로 쓰기 때문. 크기를 보드 용도(링크 하나, 주로 이벤트 몇 줄)에 맞게 줄인다.

### 패치 내용 (`rtl8852au-lancap-memory.patch`)

| 항목 | 순정 | 패치 | 비고 |
|---|---|---|---|
| `RTW_MAX_FW_SIZE` (펌웨어 버퍼) | 4 MiB (`0x400000`) | 512 KiB (`0x80000`) | 가장 큰 펌웨어 이미지 452,632 B보다 큼 |
| PHL tx/rx 링 | 4096 | 512 | 2의 거듭제곱 유지(나머지 연산에 쓰임) |
| rx 패킷 풀 | 8192 | 1024 | |
| 코어 tx 링 `MAX_TX_RING_NUM` | 4096 | 512 | |
| `NR_XMITFRAME` | 1256 | 256 | |
| USB `NR_RECVBUFF` | 128 | 32 | |

### 결과 (실측)
- 드라이버 사용량 약 56 MB → **약 20 MB**, `MemAvailable` 약 **48 MB**
- 5 GHz 80 MHz 연결, 내려받기 189–281 Mbit/s, 보드→PC 123 Mbit/s

### 조정 방법
- 값을 더 줄일 때는 링 크기를 **2의 거듭제곱**으로 유지한다(아닐 때 인덱스 계산이 어긋남).
- 펌웨어 버퍼(`RTW_MAX_FW_SIZE`)는 가장 큰 펌웨어 이미지보다 작게 하면 로드 실패. 펌웨어를 바꾸거나 업데이트하면 크기를 다시 확인할 것.
- 너무 줄이면 처리량이 떨어지고 패킷 손실이 생길 수 있다. 링 512/풀 1024는 현재 용도에서 여유가 있는지 **장시간 부하 시험은 하지 않았다.**
- 패치를 고친 뒤에는 소스를 새로 받아 적용되는지 확인(92 훅은 `patch` 적용 후 `RTW_MAX_FW_SIZE 0x80000`를 검사해 실패하면 빌드를 멈춘다).

## 5. T3U Plus(RTL88x2BU)

- 메모리 패치 없이 쓴다. 모듈 약 2.2 MB, 로드 후 `MemAvailable` 약 50 MB.
- 모듈 옵션은 드라이버가 설치하는 `/etc/modprobe.d/88x2bu.conf`: `options 88x2bu rtw_switch_usb_mode=0 rtw_led_ctrl=1` (USB 2.0 유지, LED 정상 점멸).
  - `blacklist rtw88_8822bu` 가 같이 들어 있다(커널 6.2 이상의 in-tree 드라이버와 충돌 방지; 6.1에는 없음).
  - USB 3 모드로 바꾸려면 `rtw_switch_usb_mode=1`. 보드 USB 컨트롤러(dwc2)에서는 시험하지 않았다.
- 사용 가능한 옵션 목록: `ls /sys/module/88x2bu/parameters/`, 현재 값: `grep . /sys/module/88x2bu/parameters/*`.

## 6. 보드에서 확인하는 법

```sh
lsmod | grep -E '88x2bu|8852au|cfg80211'     # 로드된 모듈
modinfo 88x2bu | grep -E 'filename|alias'    # 경로와 지원 USB ID
grep -E 'MemTotal|MemFree|MemAvailable|Slab|VmallocUsed' /proc/meminfo
dmesg | grep -iE '8852au|88x2bu|rtl8852|RTW'  # 드라이버 메시지, 오류
ip link show wlan0; iw dev wlan0 link         # 연결 상태(iw가 있을 때)
```

TX20U는 처음에 USB 저장장치(ZeroCD `0bda:1a2b`)로 보인다. udev 규칙이 `usb_modeswitch -K -v 0bda -p 1a2b`로 어댑터 모드로 바꾸고,
`usb-storage`가 먼저 붙잡지 않게 `options usb-storage quirks=0bda:1a2b:i`를 둔다. 전환이 끝나면 `2357:013f`로 나타난다.
(보드에 `lsusb`가 없으므로 `/sys/bus/usb/devices/*/idVendor,idProduct`를 읽는다.)

## 7. 문제 해결

| 증상 | 확인 |
|---|---|
| `wlan0`이 안 생김 | `dmesg`에서 USB 인식/모드 전환, `lsmod`에서 모듈 로드 여부. TX20U면 ZeroCD가 전환됐는지(`0bda:1a2b` 그대로인지) |
| 연결이 안 되고 `kmalloc`/`page allocation failure` | 메모리 부족. `MemAvailable` 확인, TX20U에 메모리 패치가 적용됐는지(순정 모듈이 아닌지) |
| 로드 시 `Invalid module format` | 커널과 `vermagic`이 다름. SDK 커널로 다시 빌드 |
| 이름이 `wlan0`이 아님 | `etc/systemd/network/20-lancap-wlan.link`와 udev 규칙 확인 |
| 5 GHz가 안 보임 | 국가 코드(`rtw_country_code=KR` 등) 및 AP 채널 확인 |

## 8. 확인하지 못한 것

- T3U Plus의 실제 처리량(링크 속도만 확인).
- TX20U/T3U 장시간(수 일) 안정성, 재연결 시 메모리 누수 여부.
- 패치 값(링 512 등)을 더 줄였을 때의 한계, USB 3 모드 동작.
- 이 문서의 소스 커밋은 `sdk.lock` 기준이며, 이후 상위(upstream) 변경은 반영하지 않았다.

## 9. 다른 CPU 프로젝트에서 쓰기

SDK 없이 **커널 소스 트리 하나**만 있으면 된다.

```sh
./build-driver.sh rtl8852au --ksrc /path/to/linux --arch arm64 --cross aarch64-linux-gnu-
./build-driver.sh 88x2bu    --ksrc /path/to/linux --arch arm64 --cross aarch64-linux-gnu-
```

- 소스는 `sources.lock`의 커밋으로 `work/`에 받는다(인터넷 필요). 결과는 `out/*.ko`(strip 됨).
- `--ksrc`는 **보드가 실제로 돌리는 커널**을 빌드한 트리(또는 같은 `.config`로 `make modules_prepare`한 트리). 버전·설정·컴파일러가 다르면 `Invalid module format`.
- 커널에 필요한 설정: `CONFIG_CFG80211`(+`MAC80211`), `CONFIG_USB`, `CONFIG_WIRELESS`, `CONFIG_WEXT_*`는 드라이버가 요구하는 대로(빌드 오류가 나면 메시지의 심볼을 켠다). 이 프로젝트의 조합은 원본 `lancap.config` 조각 참고.
- 설치: `.ko`를 `/lib/modules/<커널버전>/extra/`에 넣고 `depmod -a`. 88x2bu는 `out/88x2bu.conf`를 `/etc/modprobe.d/`에.
- TX20U는 `rootfs/`의 파일도 필요하다: `modprobe.d/lancap-zerocd.conf`(usb-storage 양보), `udev/rules.d/81-lancap-zerocd.rules`(usb_modeswitch), 선택으로 `80-lancap-wlan.rules`·`20-lancap-wlan.link`(wlan0 고정, 연결 시 wpa_supplicant 시작; systemd 전제). `usb_modeswitch` 패키지가 필요하다.
- **RAM이 넉넉한 보드(약 256 MB 이상)**는 저메모리 패치를 빼도 된다(`build-driver.sh`의 patch 단계를 지우고 `grep` 검사도 같이 제거). 처리량이 약간 높아질 수 있으나 측정하지 않았다.
- 어떤 아키텍처에서든 시험한 것은 **ARM32(RK3506, 커널 6.1.99)뿐**이다. `build-driver.sh`는 문법만 확인했고, 패치가 고정 커밋에 적용되는 것까지만 확인했으며(드라이 런), 이 스크립트로 실제 .ko를 만들어 보지는 않았다(보드에서 쓴 .ko는 SDK 훅으로 빌드).
- 커널이 더 새로우면(6.2+) 드라이버 소스가 컴파일되지 않을 수 있다. 그때는 해당 저장소의 최신 브랜치를 쓰고 패치가 맞는지 다시 확인한다(커널 6.2부터 RTL8822BU는 in-tree `rtw88_8822bu`가 있음).
