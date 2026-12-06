# LANcap — 7인치 보드(ESP32-P4) 이더넷 브리지 + 패킷 모니터

기존월패드 ─ **[포트 A: 보드 RJ45]** 이 장치 **[포트 B: W5500]** ─ 아파트 서버.
두 포트를 promiscuous 모드로 켜고, 받은 프레임을 **바꾸지 않고** 반대 포트로 보냅니다. 통과한 프레임은 복사해 USB로 PC에 보내고(Wireshark에서 pcapng로 보기), 한 줄 요약도 함께 출력합니다.
IP 스택(lwIP/esp_netif)은 쓰지 않습니다. 쓰는 것은 ESP-IDF `esp_eth` 드라이버, FreeRTOS 태스크·링버퍼·뮤텍스뿐입니다.
HomePanel(Arduino)과는 **별도 펌웨어**이고, HomePanel 코드는 고치지 않았습니다.

---

## ⚠ 확인 필요 항목 (사용자 확인 전 기본값으로 구현함)

| # | 기본값 | 바꾸는 곳 |
|---|---|---|
| 1 | 두 번째 포트 = **W5500 SPI 모듈**(일반 모듈 기준, 모델 미정) | — |
| 2 | 핀: **SCLK 20, MOSI 32, MISO 33, CS 46, INT 47, RST 45** (확장 헤더 JP1) | `idf.py menuconfig` → LANcap → Port B |
| 3 | 장치 자체 MAC 설정 **끔**(브리지는 원본 프레임 그대로 전달). 켜면 입력한 MAC(예: 기존 월패드 MAC)을 두 포트에 설정 | menuconfig → LANcap → MAC address |
| 4 | 모니터 출력 = **칩 내장 USB-Serial-JTAG**로 pcapng 스트림 + 텍스트 요약. UART0(GPIO37/38)로 바꿀 수 있음 | menuconfig → LANcap → Monitor |
| 5 | 순수 ESP-IDF, **v6.x 기준**(W5500 = Registry `espressif/w5500`). v5.4/5.5도 컴파일 분기 있음(아래 표) | — |
| 6 | 배선: 포트 A(보드 RJ45) ↔ 월패드, 포트 B(W5500) ↔ 서버 쪽. 브리지는 대칭이라 바꿔 꽂아도 동작은 같음(이름만 다름) | menuconfig 포트 이름 |
| 7 | 보드에서 USB-Serial-JTAG가 **어느 USB 커넥터인지 확인 안 됨**(회로도에 Full Speed / High Speed USB 블록이 둘 있음) | 실물 확인 |

## ⚠ 미검증 항목 (실기기 확인 전)

- **빌드 미검증**: 이 PC 세션에는 ESP-IDF가 없어 펌웨어를 컴파일하지 못했습니다. 아래 API 이름·필드는 Espressif 문서와 검색 결과를 근거로 썼고, 컴파일하면 바로 드러납니다.
  - `esp_eth_phy_new_generic`(v6), `emac_dataif_gpio.rmii.*`, `smi_gpio.*`, W5500 v2의 `base.int_gpio_num`, `esp_eth_update_input_path` 콜백 형식
  - 이 프로젝트에서 실제로 검증한 것은 이식 가능한 C 코드(`frame.c`, `pkt_summary.c`)를 gcc로 돌린 시험과, Python 디코더·pcapng 시험(scapy로 읽힘 확인)뿐입니다.
- **3.3V 전류 여유**: 헤더 JP1의 VCC3V3이 W5500 모듈 전류를 감당하는지 확인하지 않았습니다. 레귤레이터 용량은 회로도에서 확인하지 않았습니다.
- **처리량**: W5500 SPI(기본 20MHz, GPIO 매트릭스 경유)와 USB 출력 속도를 측정하지 않았습니다. 트래픽이 많으면 `fail`, `ring_drop`, `tx_short` 카운터가 늘어납니다.
- **원본 MAC 그대로 송신**: EMAC `esp_eth_transmit`, W5500 MACRAW 모두 출발지 MAC을 바꾸지 않을 것으로 보고 구현했지만 확인하지 않았습니다. 확인 방법은 아래 "시험 3"을 보세요.
- **W5500 promiscuous**: ESP-IDF W5500 드라이버가 MAC 필터(MFEN)를 끄는 방식인 것은 소스로 확인했습니다. ESP32-P4에서 시험한 공식 자료는 찾지 못했습니다.
- **v6의 IP101**: v6에서 `esp_eth_phy_new_ip101()`이 IDF에서 빠져 범용 802.3 PHY 드라이버를 씁니다. IP101에서의 동작은 확인하지 않았습니다. Registry의 ip101 컴포넌트는 지원 대상이 ESP32만이라는 제3자 기록이 있지만 확인 안 됨입니다.
- **칩 리비전**: 보드는 ESP32-P4 v3.2(MEMORY.md)입니다. 사용하는 IDF 버전의 menuconfig에서 리비전 선택이 v3.x를 지원하는지 확인이 필요합니다.

---

## 보드 근거 (제조사 회로도 `JC1060P470C_I_W_Y-V1.0.pdf`)

- 포트 A: 내장 EMAC + IP101(U4). MDC 31, MDIO 52, PHY 리셋 51, RMII 클럭 입력 50, TXEN 49, TXD0 34, TXD1 35, CRS_DV 28, RXD0 29, RXD1 30, PHY 주소 1.
  - PHY 주소 1은 동작 중인 HomePanel `wallpad_link.cpp`의 값과 같습니다.
- 확장 헤더 JP1에 나온 GPIO: 1, 2, 3, 4, 5, 20, 32, 33, 45, 46, 47.
  - 제외한 것: GPIO5(HomePanel 코드가 LCD 리셋으로 구동), GPIO2~5(데이터시트가 JTAG 핀으로 주의 표시).
  - GPIO45는 TF 카드 전원 쪽 R10(NC, 미실장)에만 연결됩니다.

### 배선 (W5500 모듈 → 보드 헤더 JP1)

| W5500 | JP1 핀 | GPIO |
|---|---|---|
| SCLK | 17 | 20 |
| MOSI | 19 | 32 |
| MISO | 21 | 33 |
| CS(SCS) | 12 | 46 |
| INT | 10 | 47 |
| RST | 14 | 45 |
| 3.3V | 1, 3 또는 18 | VCC3V3 (전류 여유 확인 필요) |
| GND | 5, 6 또는 16 | GND |

JP1 핀 번호는 회로도 Expand IO 블록 기준입니다.
- 1·3 = VCC3V3, 2·4 = **VOUT-BAT(3.3V 아님, 연결 금지)**, 5·6·16 = GND, 8 = NC
- 홀수 7~21 = GPIO1, 2, 3, 4, 5, 20, 32, 33
- 짝수 10·12·14 = GPIO47, 46, 45

**연결 전에 실물 실크 인쇄와 대조하세요.** 1번 핀 위치는 회로도만으로는 알 수 없습니다.

---

## 구조

```
esp32p4/
  CMakeLists.txt, sdkconfig.defaults
  main/
    main.c          포트 A/B 초기화, promiscuous, MAC 옵션, 링크 이벤트
    bridge.c/.h     수신 콜백 → 반대 포트 esp_eth_transmit → 모니터 복사 (포트별 카운터)
    monitor.c/.h    링버퍼(드롭 시 카운트) → 프레임 인코딩 → USB/UART, ESP_LOG를 텍스트 프레임으로
    frame.c/.h      스트림 형식 (A5 5A | type | len | payload | CRC16)
    pkt_summary.c/.h  한 줄 요약 (MAC, VLAN, ARP, IPv4/IPv6, TCP/UDP/ICMP)
    Kconfig.projbuild 핀·MAC·출력 설정
    idf_component.yml v6에서 espressif/w5500 의존성
  tools/
    lancap_rx.py    PC: 스트림 → pcapng(포트별 인터페이스) → Wireshark/파일, 텍스트 출력
    test_lancap_rx.py, host/host_harness.c   시험
```

- 전달 경로: 포트의 RX 태스크 안에서 바로 반대 포트로 송신합니다. 큐가 없어 지연이 가장 짧습니다. 각 포트의 송신은 반대 포트의 RX 태스크 한 곳에서만 일어납니다.
- 모니터는 전달을 막지 않습니다. 링버퍼가 차면 모니터 복사만 버리고(`ring_drop`) 전달은 계속합니다.
- Wireshark에서 포트 A/B는 별도 인터페이스로 보입니다. 전달에 실패한 프레임에는 패킷 주석("NOT forwarded…")이 붙습니다.

## ESP-IDF v6.x / v5.x 차이

| 항목 | v6.x (기준) | v5.4 / v5.5 |
|---|---|---|
| W5500 드라이버 | Registry `espressif/w5500` ^2 (자동 설치, `idf_component.yml`) | IDF 내장, `CONFIG_ETH_SPI_ETHERNET_W5500=y` |
| W5500 INT 핀 필드 | `w5500.base.int_gpio_num` | `w5500.int_gpio_num` |
| 포트 A PHY | `esp_eth_phy_new_generic()` | `esp_eth_phy_new_ip101()` |
| 헤더 | `esp_eth_mac_w5500.h`, `esp_eth_phy_w5500.h` | `esp_eth.h`에 포함 |

v5.3 이하는 지원하지 않습니다(`idf: ">=5.4"`). 분기는 `ESP_IDF_VERSION` 매크로로 자동 처리됩니다.

## 빌드·업로드 (ESP-IDF 터미널)

```powershell
cd D:\Project\HomeAuto\LANcap\esp32p4
idf.py set-target esp32p4
idf.py menuconfig          # 필요 시: LANcap bridge (7-inch board)
idf.py build
idf.py -p COMx flash       # 보드는 HomePanel과 같은 장치: 플래시하면 HomePanel 펌웨어가 지워짐
```

HomePanel로 돌아가려면 저장소 루트의 `.\build.ps1 -Panel New -Upload`를 실행합니다.
`idf.py monitor`는 바이너리 프레임이 섞여 보기 어렵습니다. 아래 PC 도구를 쓰세요.

## PC에서 보기

```powershell
py -3 -m pip install pyserial
py -3 tools\lancap_rx.py COMx --wireshark                 # Wireshark 실시간
py -3 tools\lancap_rx.py COMx --out cap.pcapng            # 파일 저장
py -3 tools\lancap_rx.py COMx --wireshark --out cap.pcapng
```

콘솔 출력 예:

```
A-onboard> 02:..:55 > ff:..:ff ARP who-has 192.168.0.1 tell 192.168.0.10 (60 B)
STAT A-onboard link=up rx=120 bytes=... fwd=120 fail=0 nolink=0
```

## 시험

1. **PC 시험(펌웨어 없이)**: `py -3 -m unittest discover -s LANcap\esp32p4\tools -p "test_*.py"`.
   gcc가 있으면 펌웨어의 `frame.c`와 `pkt_summary.c`도 컴파일해 시험하고, tshark가 있으면 pcapng를 tshark로 읽어 봅니다.
2. **부팅·링크**: 케이블 없이 부팅해 `bridge running` 로그를 확인합니다. 포트별로 케이블을 꽂아 `LINK … up 100M full`을 확인합니다.
3. **투명성(원본 MAC)**: 실제 월패드 전에 PC 2대(또는 PC + 공유기)를 A와 B에 연결합니다.
   - 양쪽에서 ping과 큰 파일 전송을 해 봅니다.
   - 받는 PC의 Wireshark/`arp -a`에서 출발지 MAC이 **보낸 PC의 MAC**인지 확인합니다. 이 장치 MAC이면 투명하지 않은 것입니다.
4. **처리량**: 같은 구성에서 iperf 등으로 측정합니다. STAT의 `fail`, `ring_drop`, `tx_short`가 늘어나는지 봅니다.
5. 그다음 월패드와 서버 사이에 연결합니다.
