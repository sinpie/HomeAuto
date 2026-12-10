# 아키텍처

HomePanel은 7인치 ESP32-P4 보드(GUITION JC1060P470C_I_W_Y)에서 돌아가는 **월패드 보조 패널** 펌웨어입니다.
기존 삼성SDS EZON 월패드는 그대로 두고, 같은 RS485 버스를 EW11(RS485→TCP)로 듣고/제어하며,
인터넷에서 시간·날씨를 받아 한 화면에 보여 줍니다.

## 전체 구성

```
┌──────────── 집 안 ─────────────────────────────────────────────┐
│ 월패드(SHN-8070) ── RS485 9600 8E1 ── 각방 온도조절기(코텍), 가스, …   │
│                         │                                       │
│                       EW11 (RS485 ↔ TCP 서버, 포트 8899)         │
│                         │ WiFi/LAN                              │
│  HomePanel(ESP32-P4) ───┘          PC(선택): USB 시리얼 브리지     │
│   ├ WiFi: ESP32-C6 보조 칩(ESP-Hosted)  또는 유선 이더넷(IP101)     │
│   └ 인터넷: NTP(시간), Open-Meteo(날씨), ip-api(위치 추정),          │
│            Nominatim(지명·검색), Esri(지도 타일)                  │
└─────────────────────────────────────────────────────────────────┘
```

- **월패드 버스(RS485)**: 난방·가스·조명·콘센트·환기·에너지 미터·현관 스위치·인터폰 신호. 패널이 듣고, 승인된 명령만 보냄.
- **USB 시리얼(선택)**: PC의 `tools/ha_bridge.py`가 Home Assistant와 연결해 엘리베이터 층, 관리실 호출,
  출입문 호출을 전달. 현재 이 집에서는 엘리베이터·관리실·로비 호출이 월패드의 이더넷(단지 서버) 쪽이라 RS485로는 오지 않음.
- **LANcap(선택)**: 월패드↔아파트 망 이더넷 탭. 패널이 UDP 비콘(8892)으로 찾아 TCP로 접속, 공유 키 HMAC 상호 인증 뒤
  암호화·인증된 줄을 받음(`wallpad_link.cpp`의 lancap 태스크 → 큐 → UI). 받는 줄: `PING`, `ELEV`, `RING`, `OFFICE`,
  `WALLPAD`, `WIFI`(LANcap Wi-Fi 신호, 설정 화면 LANcap 칸), `DOOR`(공동현관 호출), `CAR`(차량 입차), `SET`(공유 설정), `ELEVERR`, `OFFICEERR`,
  `RES|ANSWER|..`·`RES|OPEN|..`(통화 명령 결과), `CAPS`(LANcap 기능 목록), `ELOG`·`EDAY`·`ENERGY`(에너지 탭). `NOTICE`·`STAT`·`CALLER`·`HIST`는
  받되 아직 쓰지 않음. 모르는 줄, 63바이트보다 긴 줄(259바이트까지 인증 확인, 더 길면 번호만 셈), 제어 문자·깨진 UTF-8 줄은
  건너뛰고 링크는 유지(번호·태그가 틀리면 끊음). 올바른 UTF-8은 받음. 큐(32칸)가 차면 lancap 태스크가 2초까지 기다림.
  새 연결마다 큐를 비우고 `@NEW` 표시 줄을 먼저 넣어 UI가 줄과 같은 순서로 새 연결을 앎(이전 연결의 CAPS·주소를 버림).
  `DOOR|idle`(진행 중인 호출 없음)은 남은 호출 팝업을 닫고, 화면에 있는 호출의 `DOOR|ring` 반복은 기록·녹화를 새로 만들지 않음.
  에너지 요청(`ELOG|<epoch>`, `EDAY|<yyyymmdd>`, `ENERGY|yyyy|mm` 이번 달·지난달)은 CAPS를 받은 뒤 하나씩, 날이 바뀐 뒤(01:05)와
  달이 바뀔 때 전부 다시, 빠진 것(오늘 EDAY, END가 안 온 달)만 30분마다 다시.
  반대 방향은 엘리베이터 호출 명령(`CALL|D`/`CALL|U`), 공동현관 통화 명령(`ANSWER|<호출기>`·`OPEN`·`HANGUP`, 2단계·음성 없음,
  사용자 승인 2026-12-08)과 공유 설정(`SET|loc|위도|경도`): UI → 명령 큐(2칸) → 같은 세션으로
  암호화해 보냄, 끊기면 버림(공유 설정은 보낸 뒤 LANcap이 1초 넘게 지나 줄을 보낼 때까지 보관했다가, 그 전에 끊기면 새 링크에 다시 보냄).
- **공동현관 영상(LANcap, 받기만)**: `DOOR|ring`이 오면 video 태스크가 같은 LANcap의 TCP 8893에 접속(같은 키, 이름표만
  `VP|`/`VL|`/`venc|`/`vmac|`), 레코드(길이·순번·암호문·태그)를 태그 확인 → 복호 → H.263 그림을 `h263.cpp`로 풀어
  RGB565 버퍼 3개 중 비어 있는 것에 넣음(UI가 그리는 것·보이는 것과 겹치지 않음). UI는 새 그림이 올 때만 다시 그림.
  다른 기기가 받거나 끝나거나(`E` 레코드, `DOOR|talk/open/end`) 알림을 닫으면 끊음. 이 패널이 받은 통화는 계속 받음.
  영상 링크로 패널은 AUTH 뒤로 아무것도 보내지 않음(음성 `A` 레코드는 무시).
- **공동현관 통화(app.cpp)**: `받기` → `ANSWER` → `RES|ANSWER|OK`면 통화 중(`문 열기`·`끊기`). `RES|OPEN|SENT` 뒤 10초에
  `HANGUP`(다시 SENT면 다시 셈), `DOOR|end`면 취소. 결과 30초 없으면 끊기. 통화 중 LANcap 링크가 끊기면 10초 안에
  새 링크로 `RES|ANSWER|OK`가 다시 와야 계속(LANcap은 같은 주소의 재접속을 5초 기다림 → 10초 넘게 이어졌던 링크가
  끊기면 lancap 태스크가 다음 비콘에 바로 다시 붙음).
- **설정 공유**: 패널(P4·탭)에서 위치를 고르면 `SET|loc|위도|경도`를 보내고, LANcap 브로커가 최신 값을 저장(`SETTINGS_FILE`)해
  다른 모든 패널에 전달, 나중에 연결한 패널에도 보냄. 받은 값은 적용만 하고 다시 보내지 않음. P4 → 탭, 탭 → P4 둘 다
  실기기 확인. 실제 LANcap 보드와 패널 사이 인증·수신은 확인됨.
- **EW11 주소가 없으면**(`WALLPAD_EW11_HOST` 빈 값) 네트워크와 LANcap 링크는 그대로 시작하고 버스는 LANcap 경로로만 받음.
  방문 녹화 버퍼(PSRAM 약 4.5MB)는 녹화 시작부터 저장까지만, 재생 버퍼는 재생 화면이 열려 있는 동안만 잡음.
  SD 카드는 부팅 때 없으면 주기적으로 다시 마운트를 시도하고, 쓰기·지우기 실패 뒤에는 카드를 살펴 응답이 없으면 카드 없음으로 돌림.
- **에너지 리포트**: `energy.cpp`가 표본(ELOG)·날 시작(EDAY)·달 사용량(ENERGY)에서 일별·월별·연간·계절 값을 계산하고
  (`EnergyHist`: 과거 달, NVS), `app.cpp`의 `drawEnergy`가 보기 4개를 한 유리 판 안에 그림. 설정 탭은 `gfxClip`으로 판 안만
  그리는 행 목록(`SetRow`)이고 값은 `PanelConfig`(NVS). 벨소리는 `sound.cpp`가 자원의 멜로디 또는 음표 표로 합성한 한 주기를 반복.
- **RS485 버스를 LANcap으로(EW11 없이)**: LANcap의 `CAPS`에 `rs`가 있으면 패널은 `RS|SUB|1`을 보내고 EW11 소켓을 닫음.
  `RS|P|<질의>|<응답>` 쌍을 질의·응답 순서로 같은 패킷 해석 코드에 넣고, 명령은 같은 빌더·대기열을 거쳐 `RS|C|<id>|<본문 hex>`로
  한 번만 보냄(버스 타이밍·다시 보내기·승인 범위 재검사는 LANcap). 성공은 `RS|R|<id>|ok`(장치가 확인함)로만, 20초 안에 답이 없으면 실패 표시.
  `RS|S`가 `quiet`(포트는 열렸으나 조용)이면 "LANcap 버스 응답 대기". `RS|S`가 `down`/`off`이거나 45초 동안 RS 줄이 없거나, `rs`가 없거나
  LANcap 링크가 끊기면 EW11 경로로 돌아가고, `up`/`quiet`가 다시 오면 RS 경로로. 두 경로로 동시에 보내지 않음.
  줄 해석은 `lancap_proto.cpp`(PC 테스트 포함). 규격: `LANcap/ebyte/WALLPAD_PROXY.md` 7.4. LANcap이 읽기 전용(`RS|S`의 tx 0)이면 버스는 계속
  LANcap으로 읽고 명령은 보내지 않고 바로 실패 처리. 설정 화면 첫 칸은 `RS485 LANcap` / `LANcap 경유 · 패킷 n`.
  실제 보드에서 확인(2026-12-10): 난방 값 수신, 설정 온도 명령 2건이 각각 1.5초 안에 `ok`. 조명·콘센트·환기·가스 명령과 `quiet`/`down` 전환은 실기기 미확인.
- **안드로이드 탭(선택, `android/`)**: 같은 화면을 태블릿에서. EW11·LANcap에 P4와 나란히 접속(EW11은 두 클라이언트에
  같은 버스 데이터를 줌, 실측). 디버그는 127.0.0.1:8890 + `adb forward`. 자세한 것은 [android/README.md](../android/README.md).
- **디버그**: 같은 USB 시리얼로 화면 캡처(`SHOT`), 터치 흉내(`TAP|x|y`), 상태 조회(`NET`, `DEV`, `ASSETS`),
  측정(`PERF`, 지도 드래그 흉내 `PAN|dx|dy`).

## 펌웨어 모듈 (`HomePanel/`)

| 파일 | 역할 |
|---|---|
| `HomePanel.ino` | 비어 있음(진입점은 `app.cpp`; Arduino 자동 프로토타입 회피) |
| `app.cpp` | UI 상태, 페이지(홈·날씨·보일러·제어·방문 호출·설정), 터치, USB 시리얼 프로토콜, `setup()`/`loop()` |
| `gfx.cpp/.h` | 소프트웨어 렌더러: RGB565 알파 블렌딩, 안티앨리어싱 둥근 사각형(SDF), 4비트 글꼴·아이콘, 공용 색 |
| `sound.cpp/.h` | 스피커: ES8311 코덱(I2C 0x18, 터치와 같은 버스)·I2S·앰프(GPIO11). 공동현관 호출이 울리는 동안만 켜고 `sound` 작업(코어 0, 우선순위 5)이 `assets.bin`의 벨소리를 반복 재생 |
| `panel.cpp/.h` | MIPI-DSI(JD9165) 패널, 프레임 버퍼 2개 + vsync 전환, 백라이트(0 = 끔, 화면 절전은 `app.cpp`), GT911 터치(I2C) |
| `assets.cpp/.h`, `assets_data.h`, `font_data.h` | `ffat` 파티션의 화면 자원(배경·아이콘·글꼴)을 mmap. `assets_data.h`는 생성 파일(아이콘 ID) |
| `wallpad_link.cpp/.h` | 네트워크(WiFi/이더넷), EW11 TCP 연결, SDS 패킷 해석, 장치 상태, 명령 송신(화이트리스트, 장치별 마지막 값 대기열, 간격·횟수 제한), LANcap 링크(비콘 발견, HMAC-SHA256 인증·암호화, 이벤트 줄 수신, 엘리베이터 호출 명령 송신), Wi-Fi 설정(검색, 새 프로필 30초 시도 → 저장 또는 이전으로 복귀, Preferences `wifi`) |
| `weather.cpp/.h` | 위치(저장값 → 설정값 → IP 추정), NTP, Open-Meteo 예보(ECMWF, 실패 시 2→30분 간격), 지명·장소 검색, 일식·월식 탐색, 해·달 경로(뜰 때~질 때 한 번, 72점: 해는 오늘, 달은 지금/다음) |
| `astro.cpp/.h` | 해·달(Meeus 저정밀 급수)·행성(JPL 근사 요소, 세차 보정) 위치, 방위·고도, 뜨고 지는 시각, 달 위상, 일식·월식 탐색과 그리기용 기하 |
| `clip.cpp/.h` | 방문 녹화: 영상 작업이 넘기는 그림(H.263 해독 결과)을 하드웨어 H.264로, 'A' 음성(G.723.1)을 8kHz로 모아 30초까지 PSRAM에 담고, `clip` 작업(코어 0, 우선순위 1)이 JPEG(하드웨어)·AAC·MP4로 SD 카드(SDMMC 4비트, 핀 43/44/39~42, LDO 4번)에 씀. 카드 정리 규칙, 목록, 사진 보기·재생(tinyh264) |
| `lancap_proto.cpp/.h` | LANcap 링크 틀(아두이노 없음, PC 테스트 `tools/test_lancap_proto.py`): 줄 조립(TCP 조각과 무관, 너무 긴 줄 버림), `E|` 줄 확인·복호(번호·태그 확인 뒤; 길거나 제어 문자·깨진 UTF-8인 진짜 줄은 건너뜀, 링크 유지), `C|` 명령 봉인, HELLO/AUTH/OK, 영상 기록 머리·태그·키스트림 |
| `energy.cpp/.h` | 에너지 탭 자료(아두이노 없음, PC 테스트 `tools/test_energy.py`): `ELOG`/`EDAY`/`ENERGY` 줄 해석·보관(PSRAM), 한국 시각 달력, 오늘 사용·최근 속도(서버 값이 바뀐 두 시각)·이번 달·일평균(최근 8일 키)·월말 예상·그래프 점, 요청 순서(하나씩, 15초 무응답 다음, busy 10초 뒤 한 번). 안드로이드 앱과 같은 정의 |
| `mp4.cpp/.h` | MP4 쓰기(ftyp·mdat·moov, avc1+mp4a)·읽기(영상 표본 표). 아두이노 없이 PC에서도 빌드(`tools/mp4_ref.py`) |
| `src/g723/` | G.723.1 해독기(FFmpeg, LGPL 2.1, 안드로이드 앱과 같은 코드). C++에서는 `g723_pcm.h`만 씀 |
| `h263.cpp/.h` | H.263 기본형 해독기(I·P 그림, 반화소 움직임, GOB 머리말; sub-QCIF~4CIF). annex(UMV·SAC·AP·PB·H.263+)는 "미지원"으로 알림. 아두이노 없이 PC에서도 빌드(`tools/h263_ref.py`가 ffmpeg 결과와 비교) |
| `geo_map.cpp/.h` | 위치 설정 지도: Esri 도로(≤13단계)/위성(14~17) 타일 JPEG를 하드웨어로 풀고, 위성 위에 도로·지명 PNG(ROM miniz로 해제)를 합성, PSRAM 40장 캐시. TLS 연결 재사용 |
| `board_config.h` | 화면·핀 상수, `local_config.h`(비공개) 포함 |
| `panel_variant.h`, `panel_select.h` | 패널 New/Old 선택(`panel_select.h`는 `build.ps1`이 생성, git 제외) |
| `src/lcd/` | 제조사 JD9165 드라이버(Apache-2.0). v3 칩용 DSI 클럭 수정 포함 |

## 태스크와 데이터 흐름

```
코어 0: wallpad(우선순위 4), weather(1), map(1), lancap(1), video(1, 공동현관 호출 중에만) — 코어 1: UI 루프(Arduino loopTask)만.

[wallpad 태스크]  EW11 TCP 수신 → 패킷 분리(체크섬) → 상태(shared) 갱신 ─┐   (명령은 30ms 조용한 빈 슬롯에 송신,
                                                                       │    우리 패킷 직후의 응답만 성공으로 인정,
                                                                       │    UI는 기다리지 않음: 대기열에 장치별 마지막 값)
[weather 태스크]  NTP(부팅 즉시) → 해·달 경로(지면 다음 것) → 위치 → Open-Meteo → WeatherData ┤
                 (검색·IP·위치 변경 요청 처리, 하루 한 번 일식·월식 3년치 탐색)        │
[lancap 태스크]  UDP 비콘 → TCP 접속 → HMAC 인증 → 프레임 태그·순번 확인·복호 → 이벤트 줄만 큐(16줄) ┤
[map 태스크]     지도 화면이 요청한 타일 → HTTPS(연결 재사용) → JPEG/PNG → 캐시 ──────┤
[loop (UI)]  250ms마다 스냅샷 복사 → 서명(signature) 비교 → 바뀌었으면 dirty ─────────┘
             터치/시리얼 처리 → dirty일 때만 render()
```

- **스냅샷 방식**: 태스크는 공유 구조체를 임계 구역(`portENTER_CRITICAL`) 또는 뮤텍스로 갱신하고,
  UI는 복사본만 읽습니다. UI는 네트워크를 직접 기다리지 않습니다.
- **다시 그리기 조건**: 내용 서명(방 상태·장치 상태·날씨 갱신 시각 등)이 바뀌거나, 분이 바뀌거나, 터치/알림이 있을 때.
  정지 화면은 다시 그리지 않습니다(PSRAM 대역폭 → 깜빡임 방지).
- **화면 그리기**: `panelAcquireBack`(이전 화면이 아직 나가는 중이면 그때만 대기) → 페이지별 "배경+유리 카드" 저장
  그림을 AXI DMA로 복사(`glassBegin`; 카드 구성이 바뀌면 그 프레임만 직접 그리고 저장) → 글자·값·아이콘 → 오버레이
  (가스 확인, 방문 호출, 알림) → 누름 표시 → `panelPresent`(기다리지 않음).
- **하늘 상태**: 해·달·행성·식 상태는 `skyNow()`가 1초에 한 번 계산해 홈 카드와 날씨 탭이 같이 씁니다.
  해·달 경로와 뜨고 지는 시각은 weather 태스크(코어 0)가 미리 계산합니다(UI 코어에서는 체험 모드 날짜만, 한 번).
- **측정**: 시리얼 `PERF`(그리기 구간별 시간, 루프 멈춤, 메모리, 스택, 지도 타일 통계).

## 화면 자원 파이프라인

```
tools/make_assets.py (배경 사진 처리, 아이콘 그리기) ─┐
tools/make_font.py   (UI 문구 → Noto Sans KR 4비트, 입력용 한글 전체) ─┤
tools/make_moon.py   (달 표면 지도 + 기복, 256~16px 밉맵) ────────────┤
LANcap/ebyte/relay/make_ring.py (공동현관 벨소리, 48kHz 모노) ────────┴→ tools/assets_pack.py → assets/assets.bin (+ HomePanel/assets_data.h)
tools/upload_p4.py → 바뀌었을 때만 ffat 파티션(0x610000)에 기록 → 부팅 시 assets.cpp가 mmap
```

큰 데이터를 C 배열로 컴파일하지 않아 빌드가 빠르고 펌웨어가 작습니다(약 1MB).

## 외부 서비스와 개인정보

| 서비스 | 보내는 것 | 비고 |
|---|---|---|
| ip-api.com (HTTP) | 공인 IP(요청 자체) | 위치를 지정하지 않았을 때, 그리고 위치 설정 지도를 열 때마다(`IP 위치` 버튼용). 통신사 위치가 나오는 경우가 많음 |
| NTP (pool.ntp.org 등) | 없음 | 시간 동기화 |
| api.open-meteo.com (HTTPS, 인증서 검증 생략) | 반올림 좌표 | 키 불필요, 30분마다 |
| nominatim.openstreetmap.org (HTTPS) | 지도에서 고른 좌표, 검색어 | 위치를 바꿀 때 한 번(지역 이름), 검색할 때 |
| server.arcgisonline.com (Esri, HTTPS) | 지도 타일 번호(보는 지역) | 위치 설정 화면을 열었을 때만. 화면에 `© Esri` 표기 |

안드로이드 탭 앱도 같은 서비스를 같은 방식으로 씁니다. 비공개 값은 `tools/android_panel.py config`로 앱 전용 저장소에만 넣습니다.

비공개 값(EW11 주소, WiFi 이름·비밀번호, 날씨 위치)은 `HomePanel/local_config.h`에만 두며 git에 올리지 않습니다.
패널에서 고른 위치는 기기 플래시(NVS `location`)에 저장되고, LANcap(집 안 망)을 거쳐 다른 패널과 LANcap의
`settings.conf`에도 갑니다(인터넷으로는 나가지 않음).
