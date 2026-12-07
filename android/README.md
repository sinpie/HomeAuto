# HomePanel 안드로이드 탭 앱

P4 패널(`HomePanel/`)과 같은 화면·기능을 안드로이드 태블릿에서 실행하는 앱입니다. Kotlin + Jetpack Compose.
P4와 같은 EW11(월패드 RS485 버스)·LANcap에 접속하고, 같은 승인 범위의 명령만 보냅니다.

- 확인한 기기: Galaxy Tab A7 (SM-T500, Android 10, 2000×1200). 최소 Android 10(API 29).
- 가로·세로 모두 지원(기기 회전을 따름). 화면은 P4 설계 좌표(가로 1024×600, 세로 600×1024)로 그리고 화면 크기에 맞춰
  확대합니다(비율이 다르면 가운데 정렬). 그래서 글자·카드 배치가 P4와 같습니다.

## 빌드·설치

Android Studio(JDK 동봉)와 Android SDK가 필요합니다. `android/local.properties`에 `sdk.dir=...`(git 제외).

```powershell
cd android
$env:JAVA_HOME = "C:\Program Files\Android\Android Studio\jbr"
.\gradlew.bat assembleDebug testDebugUnitTest
adb install -r app\build\outputs\apk\debug\app-debug.apk
adb shell am start -n com.homepanel.tab/.MainActivity
```

## 자동 시작

탭이 부팅을 마치면(그리고 앱을 업데이트하면) 앱이 스스로 열립니다(`BootReceiver`). Android 10부터는 앱이 뒤에서 화면을
열려면 예외가 필요해서 **"다른 앱 위에 표시" 권한**을 한 번 켜야 합니다.

- 탭에서: 설정 → 애플리케이션 → HomePanel → 다른 앱 위에 표시 → 허용
- 또는 PC에서: `adb shell appops set com.homepanel.tab SYSTEM_ALERT_WINDOW allow`
- 확인: `py -3 tools\android_panel.py cmd AUTOSTART` → `AUTOSTART|ready`
- 화면 잠금은 "없음"으로(PIN 등이 있으면 잠금을 풀어야 부팅 완료 알림이 옴). PIN이 없는 탭은 PC에서
  `adb shell locksettings set-disabled true`(되돌리기 `false`).
- 실측(SM-T500): 삼성은 부팅 완료 알림을 일반 앱에 늦게 줌 → `adb reboot` 뒤 약 1분 30초에 패널 화면이 뜸.
  그 사이 화면이 꺼져 있으면 앱이 잠깐 깨우기 잠금(`ACQUIRE_CAUSES_WAKEUP`)으로 화면을 켬(`setTurnScreenOn`만으로는 안 켜졌음).
- `adb shell appops set`으로 바꾼 권한은 바로 저장되지 않아 곧바로 재부팅하면 사라짐 → `adb shell appops write-settings`.

## 설정 넣기 (비공개 값은 APK에 없음)

EW11 주소·LANcap 키·날씨 위치는 PC의 `HomePanel/local_config.h`(git 제외)에서 읽어 탭의 앱 전용 저장소로 보냅니다.

```powershell
py -3 tools\android_panel.py config
```

값 자체는 화면에 출력하지 않습니다(`CONFIG|show`도 EW11은 `set`/`none`으로만).

## 화면 밝기 규칙 (사용자 요구 2026-12-07)

- 화면은 **항상 켜져 있음**: 밝게 ↔ 어둡게만 바뀜.
- **마지막 터치 1분 뒤 어두워짐**: 창 밝기를 백라이트 최소(`dim` 0 = 최소, 0.0이 아닌 0.004 — 일부 기기는 0에서 꺼짐)로,
  화면 위에 88% 검은 막을 덮음(OLED 번인 방지).
- **어두운 상태의 첫 터치는 깨우기만** 하고 아무 동작도 하지 않음.
- **고스트 터치**: 깨운 뒤 3초 안에 깨운 자리 40 설계px 안을 다시 누르면 무시(카운터 `ghosts`). 다른 자리는 바로 동작.
- 방문 호출이 오면 100% 밝기로 깨움.
- 밝기(설정 화면)는 기기마다 따로(공유 안 함).

## LANcap 수신감도

설정 화면의 `LANcap … WiFi -54dBm`은 LANcap이 보내는 `WIFI|<dBm>` 줄로 표시합니다(모르면 `-dBm`, 링크가 끊기면 지움).
LANcap은 연결 직후와 3 dB 이상 바뀔 때 보내고, P4도 같은 줄을 설정 화면 LANcap 칸에 표시합니다.

## 설정 공유 (다른 탭·P4와 실시간 동기)

기기 고유 설정(밝기 등)을 뺀 모든 설정을 LANcap 연결로 주고받습니다. 지금 공유하는 설정은 **날씨 위치** 하나입니다.

- 이 기기에서 바꾸면 `SET|loc|<lat>|<lon>`을 LANcap 세션(암호화·인증)으로 보냄. 보낸 뒤 LANcap이 1초 넘게 지나 줄을 하나
  보낼 때까지(10초마다 PING) 보관하고, 그 전에 링크가 끊기면 새 링크로 다시 보냄(큐에 넣은 줄은 끊기면 사라지거나 죽은 링크에
  남을 수 있음). 연결이 없으면 보관했다가 연결되면 보냄.
- 위치 고르기에서 `OK`는 지금 저장된 값이 아니라 **지도를 연 위치**와 비교(그 사이 다른 패널 위치가 와도 `OK`가 옛 값으로 되돌리지 않음).
- 위치 고르기 지도는 저장된 위치에서 열림. 저장된 위치가 없을 때만 IP 추정 위치로 이동(IP 위치는 `IP 위치` 버튼용으로 열 때마다 요청).
  지도를 열린 위치에서 움직이지 않고 `OK`를 누르면 아무것도 바꾸거나 공유하지 않음(사용자 결정 2026-12-07).
- 받은 `SET|` 줄은 적용만 하고 다시 보내지 않음(메아리 방지).
- LANcap 브로커가 키마다 최신 값을 저장(재부팅 후 유지)하고 보낸 패널을 뺀 모든 패널에 전달, 새로 연결된 패널에는 1~2 s 뒤
  저장 값을 보냄(그 사이 그 패널이 보낸 키는 건너뜀: 연결 없을 때 바꾼 값이 옛 값으로 덮이지 않음). P4도 같은 줄을 주고받음
  (위치를 고르면 보내고, 받으면 적용만; 보관·재전송 규칙도 탭과 같음).
  규칙: [LANcap/ebyte/BROKER.md](../LANcap/ebyte/BROKER.md) §8.
- 실기기: P4 → 탭 확인(2026-12-07), PC 가짜 패널의 `SET|loc`도 탭 적용. 탭 → P4도 화면 조작으로 확인(2026-12-07).

## 공동현관 호출·차량 입차 (LANcap 1단계: 수신만, 2026-12-07)

LANcap이 공동현관 통화(H.323)와 단지 서버의 입차 알림을 보고 알려 줍니다. 형식: `lancap-events` 머리말 "Intercom", "Video".

- `RING|1`(1층 공동현관) 다음 `DOOR|ring|<장치>`: 화면이 밝아지고 가운데 호출 팝업. LANcap 목록에 없는 장치는 `DOOR|ring`만
  오며 "공동현관"으로 표시.
- 팝업 왼쪽(세로 화면은 위)에 호출 영상: LANcap TCP 8893에 패널 링크와 같은 키로 인증(이름표 `VP|`/`VL|`, 키 `venc|`/`vmac|`),
  암호화 레코드의 H.263 그림을 플랫폼 디코더(`video/3gpp`)로 풀어 그림. 울리는 동안만 연결, 아무것도 보내지 않음(AUTH 뒤).
- 첫 그림은 그 호출의 사진으로 저장(`files/calls/v<시각>.jpg`). 팝업을 먼저 닫아도 첫 그림까지는(최대 20초) 받음.
- `DOOR|talk|<장치>|wallpad`(월패드가 받음)·`DOOR|open|…`(문 열림): 팝업을 닫고 알림. `DOOR|end`: 팝업 닫기.
- `CAR|in|<hh:mm>|<번호 끝 4자리>`: 기록에 "차량 입차"로 추가(팝업 없음, 메뉴 점 표시).
- "방문 호출" 페이지: 방문 호출·차량 입차를 최신순으로 쌓음(앱 재시작 뒤에도 유지, 최대 100개, 페이지 넘김).
  사진이 있는 줄을 누르면 크게 봄. 월패드에서 받음/문 열림이면 줄에 표시.
- **아직 없음(LANcap 2단계)**: 탭에서 받기·문 열기·음성(G.723.1). 그 전까지 통화·문열림 버튼은 숨김("통화·문 열림은 월패드에서").
- 실기기 확인(2026-12-07): PC 가짜 영상 서버(시험 H.263 CIF 15fps, `adb reverse`)로 팝업 영상(6초 144장)·사진 저장·
  `DOOR|talk` 팝업 닫기·`CAR|in` 기록·사진 크게 보기·재설치 뒤 기록 유지, 가로·세로. **실제 공동현관 호출로는 아직 확인 못 함.**

## 디버그 포트 (P4의 USB 시리얼 대신)

앱은 **127.0.0.1:8890에서만** 듣습니다(네트워크에서는 접속 불가). PC에서 `adb forward`로 연결합니다.

```powershell
py -3 tools\android_panel.py cmd NET DEV STATE
py -3 tools\android_panel.py tap 512 300
py -3 tools\android_panel.py shot shot.png
```

| 명령 | 응답 |
|---|---|
| `NET` | `NET|mode|android`, `NET|lancap|…`, `NET|state|…`, `NET|ip|<탭 IP>|rssi|…|ew11|…`, `NET|done`. P4와 형식이 다름(`NET SCAN`·WiFi 끊김 이유·`NET|loc` 없음) |
| `DEV` / `ASSETS` | P4와 같은 형식 |
| `AUTOSTART` | `ready` 또는 `needs_overlay_permission` |
| `PERF` | 그리기 시간(마지막·최대)·프레임 수·힙 |
| `STATE` | `page`·`demo`·`elev`·`dir`·`calling`·`pending`·`ring`·`weather`·`place`·`wallpad_addr`·`lancap_rssi`·`bridge`·`lancap`·`dimmed`·`wakes`·`ghosts`·`ring_station`·`video`(IDLE/CONNECTING/LIVE/ENDED/FAILED)·`frames`·`photo`·`calls` |
| `CALLS` | 최근 기록 8개(`CALLS|V|<epoch ms>|<문>|<장치>|<talk/open>|<사진>`, `CALLS|C|<epoch ms>|in|<hh:mm>|<4자리>`)와 영상 상태 |
| `VIDEOHOST|host:port` | 시험용: 영상 접속 주소를 바꿈(빈 값 = LANcap). 앱을 다시 시작하면 사라짐 |
| `PAGE|HOME` 등 | 페이지 이동 |
| `TAP|x|y` | 설계 좌표 터치(손가락과 같이 깨우기·고스트 규칙을 거침), `TAP|done`/`TAP|ignored` |
| `PAN|dx|dy` | 지도 끌기 |
| `CONFIG|ew11|host|port`, `CONFIG|lancap|<64hex>|port`, `CONFIG|place|이름|lat|lon`, `CONFIG|dim|<0..100>`, `CONFIG|show` | 설정 |
| `PING`, `ELEV|…`, `RING|…`, `OFFICE|…`, `DOOR|…`, `CAR|…` | `tools/ha_bridge.py`와 같은 브리지 줄(`DOOR`·`CAR`는 시험용) |
| `SHOT` | 대신 `adb exec-out screencap -p` |

## 구조 (`app/src/main/java/com/homepanel/tab/`)

| 파일 | 내용 (P4 대응) |
|---|---|
| `core/PanelController.kt` | 화면 상태·동작·밝기 규칙·디버그 명령 (`app.cpp`) |
| `link/WallpadLink.kt` | EW11 버스 수신·명령 빌더·대기열·응답 확인 (`wallpad_link.cpp`). 버스 송신은 이 파일에만 |
| `link/LancapLink.kt` | LANcap 비콘·HMAC 인증·암호화 줄 (`wallpad_link.cpp`의 lancap) |
| `link/VideoLink.kt` | LANcap 호출 영상(TCP 8893, 수신만)·H.263 디코딩 |
| `core/CallLog.kt` | 방문 호출·차량 입차 기록(파일, 사진) |
| `weather/Weather.kt`, `weather/MapTiles.kt` | Open-Meteo·IP 위치·지명 검색, Esri 지도 타일 (`weather.cpp`, `geo_map.cpp`) |
| `astro/` | 해·달·행성·식 계산 (`astro.cpp`) |
| `ui/Painter.kt`, `ui/Screens.kt`, `ui/MapView.kt`, `ui/MoonRender.kt` | 그리기 (`gfx.cpp`, 화면 함수들) |
| `ui/PanelScreen.kt` | Compose 캔버스·터치(탭은 손을 뗄 때, 끌기·두 손가락 확대) |
| `DebugServer.kt`, `MainActivity.kt` | 디버그 포트, 창(화면 켜짐·막대 숨김·밝기)·WiFi 잠금 |

- 화면 자원(아이콘 128px 흰색 알파 PNG, 달 지도 `moon.bin`, 배경)은 `py -3 tools\make_android_assets.py`로 P4와 같은
  그리기 코드에서 만듭니다.
- 스레드: 버스·LANcap·날씨·지도는 각자 스레드, 화면은 메인 스레드에서 250ms마다 스냅샷을 읽고 바뀌었을 때만 다시 그림.
- WiFi: 멀티캐스트 잠금(LANcap 비콘이 UDP 방송), `WIFI_MODE_FULL_LOW_LATENCY` 잠금(아래 "명령 확인").

## 명령 확인 (탭 WiFi 지연)

탭의 WiFi 왕복이 30~100ms라 장치 응답이 다른 월패드 조회 **뒤에** 도착하는 경우가 많았습니다(실측 2026-12-07:
설정 온도 23→24가 5번째 시도에 완료, 24→23은 실패로 표시됐지만 실제로는 바뀜). 그래서:

- 응답 종류가 명령에만 나오는 것은 늦게 와도 인정: 설정 온도(`B0 7F` + 우리 그룹·값), 난방 켜기/끄기(`B0 7D` + 그룹·값),
  가스 잠그기(`B0 78`). 조명·콘센트·환기는 응답 형식이 일반 조회와 같아 늦은 응답을 인정하지 않음(단위 시험 있음).
- WiFi 저지연 잠금.

수정 뒤 실기기 설정 온도 ±1 6회: 모두 완료, 시도 1~3회, 1.0~3.7초.

## 실기기 확인 (2026-12-07, SM-T500)

- 가로 6페이지·세로 6페이지 화면, 실데이터(버스 연결·난방 4방·LANcap·월패드 주소), 사이드바·하단 탭 이동.
- 1분 뒤 어두워짐, 첫 터치 깨우기, 같은 자리 고스트 무시, 다른 자리 동작.
- 체험 모드: 보일러 ±·켜기, 조명, 가스 확인·잠금, 환기(풍량 2단→3단→자동, 끄기·켜기), 방문 호출 시험, 엘리베이터 움직임.
- 브리지 `PING`/`RING`, 지도(가로·세로): 끌기·확대(위성+글자)·검색·결과 선택·취소.
- 실제 버스: 난방 설정 온도 ±1(위 참고). LANcap 전원 재시작 뒤 자동 재연결.
- **확인 못 함(일부러)**: 실제 가스 잠그기(원격으로 못 엶), 실제 조명·콘센트·환기(이 집은 응답 없는 장치), 
  엘리베이터 호출(수동 시험 항목). 설정 동기는 양방향 확인(위 "설정 공유").
