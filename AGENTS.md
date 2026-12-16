# AGENTS.md — 이 저장소에서 일하는 사람과 AI 에이전트를 위한 지침

HomePanel: ESP32-P4 7인치 월패드 보조 패널(Arduino-ESP32 3.3.7). 개요는 [README.md](README.md),
확인된 사실·결정·이력은 [MEMORY.md](MEMORY.md), 구조는 [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md), 새로 만들 때의 순서·함정은 [docs/IMPLEMENTATION.md](docs/IMPLEMENTATION.md),
버스 규칙은 [docs/RS485_PROTOCOL.md](docs/RS485_PROTOCOL.md).

## 반드시 지킬 것

1. **월패드 버스 송신은 사용자 승인 범위 안에서만.** 현재 승인된 명령: 난방 켜기/끄기·설정 온도, 가스 잠그기,
   조명·콘센트 켜기/끄기, 환기. LANcap 중계의 공동현관 통화 받기·문 열기·끊기(`ANSWER`/`OPEN`/`HANGUP`, 음성 없음, 2026-12-08 승인).
   LANcap에서 걸려 온 통화는 누가 걸었든(경비실·관리사무소·다른 세대 포함) 받기·끊기(2026-12-10 승인; 문 열기는 `INTERCOM_DOORS`의 공동현관만, 패드에서 거는 통화는 미승인).
   LANcap이 월패드 대신 단지 서버의 공지·에너지 페이지를 조회(HTTP GET만, 패드가 요청할 때 + 이번 달 에너지 페이지의 주기 표본(시간차 사용량 탭용, 기본 10분), 2026-12-10 승인; 공지 삭제·보수 신청 등 서버 상태를 바꾸는 요청은 미승인).
   LANcap이 월패드 대신 단지 CCTV 카메라 서버에 사진 요청(HTTP GET만, 시작할 때와 1시간마다 채널 확인 + 패드가 보는 동안),
   월패드의 CCTV 요청에도 LANcap이 읽은 사진으로 답함(2026-12-12 승인; 사진은 어디에도 저장하지 않음).
   월패드가 꺼져 RS485 버스가 30초 넘게 조용하면 LANcap이 월패드의 폴링 한 바퀴(월패드가 보내던 조회·스캔 그대로, 월패드에서 배운 것)를
   대신 보냄, 월패드 패킷이 들리면 즉시 멈춤(2026-12-17 승인; 명령은 위 승인 목록 그대로).
   현관 스위치 흉내(엘리베이터 호출), 버스로 인터폰 문 열기, 미확인 헤더 탐색은 **사용자에게 먼저 물을 것**.
   새 명령은 `wallpad_link.cpp`의 빌더 함수로만 추가하고 `client.write`를 다른 곳에 두지 말 것.
2. **비공개 정보를 커밋하지 말 것.** EW11 주소·WiFi 이름/비밀번호·날씨 위치는 `HomePanel/local_config.h`(git 제외).
   버스 기록(`tools/rs485-logs/`), 플래시 백업, 제조사 ZIP, 빌드 산출물도 제외. 커밋 전 `git grep`으로 IP·이메일·MAC 확인.
   커밋 작성자 이메일은 GitHub no-reply 주소.
3. **모르는 값은 모른다고 표시**하고, 명령 성공은 장치 응답으로만 판단할 것.
4. **실기기에서 확인**: 화면은 `tools/screenshot.py`로 캡처해서 보고, 상태는 시리얼 `NET`/`DEV`/`ASSETS`/`PERF`로 확인.
   확인하지 못한 것은 확인하지 못했다고 보고.

## 빌드·업로드

```powershell
.\build.ps1 -Panel New -Upload
```

- 빌드는 오래 걸림(증분 2~3분, 전체 약 13분). 백그라운드로 돌리고 **빌드 중에는 스케치 소스를 고치지 말 것**(경쟁 상태).
- **빌드 중간에 멈추지 말 것**: 빌드 폴더가 무효화되어 다음이 전체 재빌드가 됨.
- 스케치 파일 추가·삭제는 전체 재빌드를 부름 → 묶어서 한 번에.
- `--build-property`를 쓰지 말 것(코어 캐시 무효화). 설정은 생성 헤더로.
- 업로드: `tools/upload_p4.py`(esptool 5.3.dev3, 921600bps, `--before usb-reset`). 자원 blob은 바뀌었을 때만 씀.
- **무선 업데이트(LANcap 경유)**: `py -3 tools\ota_pack.py pack` → 출력된 `padota_put.py` 명령으로 LANcap에 올림. 패널이 받아 서명 확인 후
  한가할 때(통화 없음, 재생기·CCTV 닫힘, 화면 꺼짐 또는 5분 무조작) 자동 적용·재시작. 60초 안에 멈추면 이전 앱으로 되돌림.
  서명 키: `.tools/ota_key.pem`(git 제외, **따로 백업**; 잃으면 새 키 + USB로 한 번 굽기), 공개 키는 `HomePanel/ota_key.h`.
- **버전**: 저장소 루트 `VERSION`(MAJOR.MINOR.PATCH)을 P4와 탭 앱이 같이 씀(사용자 2026-12-13). 두 쪽에 같은 기능이 들어가면 올림.
  업데이트 비교는 빌드 시각(P4: `HPBUILD` 표식, YYYYMMDDhhmmss)으로 함. `HomePanel/app_version.h`는 build.ps1이 만듦(git 제외).
- 큰 데이터(이미지·글꼴)를 C 배열로 넣지 말 것. `tools/assets_pack.py` → `assets/assets.bin` → `ffat` 파티션.

## 코드 규칙

- 진입점은 `app.cpp`(`HomePanel.ino`는 비움). 그리기 함수는 `gfx`, 네트워크·버스는 `wallpad_link`, 인터넷은 `weather`.
- 태스크 ↔ UI는 **스냅샷 복사**로만 주고받음(임계 구역/뮤텍스). UI 루프에서 블로킹 네트워크 호출 금지.
- 화면은 내용이 바뀔 때만 다시 그림(서명 비교). 정지 화면을 주기적으로 다시 그리지 말 것(깜빡임).
- 무거운 계산·네트워크는 코어 0 작업에서(긴 계산은 `vTaskDelay(1)`로 양보). UI 루프(코어 1)는 그리기만.
- 터치 영역 44px 이상(7인치: 1px ≈ 0.15mm), 같은 종류 카드는 같은 크기, 강조색은 하나. UI 문구를 바꾸면 `py -3 tools\make_font.py`.
- `millis()` 비교는 뺄셈으로(랩어라운드 안전). 오래 지나는 시각(방문 호출 등)은 64비트.
- 쉘에서 C++ 소스를 고칠 때 heredoc 안의 `\n`이 실제 줄바꿈으로 바뀌는 사고가 있었음 → 패치는 파일로 작성한 스크립트나 편집 도구로.

## 확인 명령 (USB 시리얼 115200)

| 명령 | 응답 |
|---|---|
| `SHOT` | 화면 원시 RGB565 (도구: `tools/screenshot.py`) |
| `TAP|x|y` / `SCROLL|n` | 터치 흉내(엘리베이터 호출은 보내지 않음: `ELEV|debug_tap|not_sent`, `DEV`의 `debug_tap_blocked`) / 설정 탭 스크롤 위치(px) |
| `NET` / `NET SCAN` | 연결 방식·상태·패킷 수·WiFi 끊김 이유·LANcap 링크(연결·상대·줄 수·거절 수, 마지막 거절 이유: auth/long/bad/skip/unknown+줄 앞 32바이트)·LANcap 경유 버스(`NET|rs`: 사용 여부·상태·송신 허용·마지막 실패 이유)·날씨(`NET|weather`: 상태 0 망 대기·1 위치·2 받는 중·3 준비·4 오류, 마지막 예보 경과 초, 오류 문구; 위치 값은 출력 안 함)·WiFi 보조 칩(C6) 절전·PHY·펌웨어 버전 / + 주변 WiFi 개수(8개까지)·쓰는 SSID 신호 |
| `DEV` | 장치별 수신 상태, 마지막 명령 상태 |
| `ASSETS` | 자원 로드 결과 |
| `PERF` | 그리기 시간(구간별)·루프 멈춤·메모리·작업별 스택·지도 타일 통계 (최댓값 초기화), 마지막 재시작 이유·가동 시간, 재시작 직전 영상 작업·UI 단계(`before_reset`), 화면 절전 상태(`screen|awake/dim/off|idle_ms`) |
| `PAN|dx|dy` | 지도 드래그 한 프레임 흉내(측정용) |
| `WIFI` / `WIFI FORGET` | Wi-Fi 설정 화면 상태(방식·프로필 settings/build·연결·변경 진행·실패 이유·검색 수, SSID·비밀번호는 출력 안 함) / 화면에서 저장한 프로필 지우기(다시 시작하면 `local_config.h` 값) |
| `SOUND` / `SOUND TEST` | 벨소리: 코덱(ES8311) 응답·재생 중·시작/반복 수·샘플·오류, 켜짐·종류·크기·한 주기 길이·합성 시간 / + 한 번 재생 |
| `VIDEO` | 공동현관 영상: 연결·크기·그림 수·손상·해독 시간·오류(미지원 annex 포함) |
| `REC` / `CALLS` | LANcap 녹화: 상태(`o` 켜짐)·개수·용량·목록 쪽수·기록 수·썸네일 수, 재생 상태(id·위치·끝 이유) / 방문 기록 15건(종류·지난 초·통화 id·녹화 길이·이 패널 녹화) |
| `CLIP` | 방문 녹화(microSD): 카드·용량·영상/사진 수·녹화/저장 중·성공/실패·정리 삭제 수·마지막 결과, 단계별 내부 RAM, 최근 3건 |
| `CLIP TEST <초>` / `CLIP GET <id> mp4\|jpg` / `CLIP DELETE <id>` / `CLIP FILL <MB>` | 시험 녹화(합성 그림·음성, 통화 중 금지) / 파일 꺼내기(`tools/clip_get.py`) / 녹화 지우기 / 카드 채우기(정리 규칙 시험, 0이면 지움) |
| `CCTV` / `CCTV OPEN <채널>` / `CCTV CLOSE` / `CCTV TEST <id>` | 단지 CCTV: LANcap이 알린 채널 표시(`CCTV\|S`)·메뉴 표시 여부·보는 채널·상태·끝 이유·사진 수·크기·해독 시간 / 보기 열기·닫기 / SD 카드의 방문 사진(`/calls/c<id>.jpg`)을 CCTV 해독 경로로 띄우기(LANcap 없이 시험). `ELINE CCTV\|S\|0100`으로 채널 표시를 흉내 |
| `OTA` / `OTA CHECK` / `OTA APPLY` / `OTA DROP` / `OTA CUT` | 무선 업데이트: 이 펌웨어의 빌드·앱 칸·롤백 상태, LANcap이 알린 빌드·크기, 단계(idle/head/app/assets/ready/apply/failed)·받은 양·실패 이유·되돌린 빌드·버전·진행률·설치 시각 / 대기 시간 무시하고 다시 확인 / 준비된 것을 지금 적용(통화 중 아님) / 받은 것을 버리고 처음부터 다시 받기(시험) / 영상 링크를 한 번 끊기(이어받기 시험). 상태 끝의 `pieces`·`gap_max_ms`·`y`·`took_ms`는 이번 받기의 조각 수·조각 사이 최대 대기·거절 수·걸린 시간. `ELINE OTA\|S\|p4\|<build>\|<크기>`로 알림 흉내 |
| `ENERGY` / `ELINE <줄>` | 에너지 탭: LANcap 기능(CAPS)·요청 진행·보관 표본 수, 보관한 과거 달 수·묻는 달·실패 수·하루 한 번 갱신 판정, 항목별 오늘·속도·이번 달·일평균·월말 예상·지난달 / 시험: LANcap이 보낸 것처럼 `ELOG\|..`·`EDAY\|..`·`ENERGY\|..`·`CAPS\|..` 한 줄 넣기(`CAPS`를 넣으면 실제 LANcap에 요청을 보냄) |

## PC 도구

| 도구 | 용도 |
|---|---|
| `tools/rs485_log.py` | EW11에서 버스 수신 기록·분석(송신 안 함), `--mark`로 동작 시점 표시 |
| `tools/screenshot.py` | 화면 캡처, 터치 흉내 |
| `tools/assets_pack.py`, `make_font.py`, `make_assets.py`, `make_moon.py` | 화면 자원 생성 (달 지도 미리보기: `make_moon.py`가 로컬에 만드는 `tools/preview/moon_map.png`, git 제외) |
| `tools/upload_p4.py` | 업로드(자원 포함) |
| `tools/ota_pack.py` | 무선 업데이트 패키지: `keygen`(한 번), `pack`(앱+자원, 서명), `show <파일>` |
| `tools/fetch_media_libs.py` | 녹화용 Espressif 부품(esp_h264·esp_audio_codec, 버전·SHA-256 고정)을 `.arduino/libraries`에 배치. **처음 빌드 전에 한 번** |
| `tools/clip_get.py` | 패널 SD 카드의 녹화(mp4·jpg)를 USB 시리얼로 꺼내기(손상된 부분은 다시 요청) |
| `tools/ha_bridge.py` | 선택: Home Assistant ↔ 패널 USB 브리지(엘리베이터·관리실·방문 호출) |
| `tools/android_panel.py` | 안드로이드 탭 앱: 설정 넣기(`config`), 디버그 명령(`cmd`), 캡처, 터치 (adb forward 127.0.0.1:8890) |
| `tools/make_android_assets.py` | 탭 앱 화면 자원(아이콘 PNG·달 지도·배경) |

테스트: `py -3 -m unittest discover -s tools -p "test_*.py"`
H.263 해독기(`HomePanel/h263.cpp`)를 고치면: `py -3 tools\h263_ref.py` (ffmpeg 해독 결과와 비교, WSL g++ 필요)
LANcap 링크 틀(`HomePanel/lancap_proto.cpp`)·에너지 계산(`HomePanel/energy.cpp`)은 위 테스트에 포함(`test_lancap_proto.py`·`test_energy.py`, WSL g++ 필요).
MP4 쓰기·읽기(`HomePanel/mp4.cpp`)를 고치면: `py -3 tools\mp4_ref.py` (ffmpeg로 만든 H.264+AAC를 담아 ffprobe·ffmpeg로 확인, WSL g++·ffmpeg 필요)

안드로이드 탭 앱(`android/`, [android/README.md](android/README.md)): `gradlew assembleDebug testDebugUnitTest`.
버스 송신은 `link/WallpadLink.kt`의 빌더로만(P4와 같은 승인 범위). 비공개 값은 APK에 넣지 말고 `android_panel.py config`로.
