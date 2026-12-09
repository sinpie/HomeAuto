# AGENTS.md — 이 저장소에서 일하는 사람과 AI 에이전트를 위한 지침

HomePanel: ESP32-P4 7인치 월패드 보조 패널(Arduino-ESP32 3.3.7). 개요는 [README.md](README.md),
확인된 사실·결정·이력은 [MEMORY.md](MEMORY.md), 구조는 [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md), 새로 만들 때의 순서·함정은 [docs/IMPLEMENTATION.md](docs/IMPLEMENTATION.md),
버스 규칙은 [docs/RS485_PROTOCOL.md](docs/RS485_PROTOCOL.md).

## 반드시 지킬 것

1. **월패드 버스 송신은 사용자 승인 범위 안에서만.** 현재 승인된 명령: 난방 켜기/끄기·설정 온도, 가스 잠그기,
   조명·콘센트 켜기/끄기, 환기. LANcap 중계의 공동현관 통화 받기·문 열기·끊기(`ANSWER`/`OPEN`/`HANGUP`, 음성 없음, 2026-12-08 승인).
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
| `TAP|x|y` | 터치 흉내 |
| `NET` / `NET SCAN` | 연결 방식·상태·패킷 수·WiFi 끊김 이유·LANcap 링크(연결·상대·줄 수·거절 수)·WiFi 보조 칩(C6) 절전·PHY·펌웨어 버전 / + 주변 WiFi 개수 |
| `DEV` | 장치별 수신 상태, 마지막 명령 상태 |
| `ASSETS` | 자원 로드 결과 |
| `PERF` | 그리기 시간(구간별)·루프 멈춤·메모리·작업별 스택·지도 타일 통계 (최댓값 초기화), 마지막 재시작 이유·가동 시간, 재시작 직전 영상 작업·UI 단계(`before_reset`), 화면 절전 상태(`screen|awake/dim/off|idle_ms`) |
| `PAN|dx|dy` | 지도 드래그 한 프레임 흉내(측정용) |
| `WIFI` / `WIFI FORGET` | Wi-Fi 설정 화면 상태(방식·프로필 settings/build·연결·변경 진행·실패 이유·검색 수, SSID·비밀번호는 출력 안 함) / 화면에서 저장한 프로필 지우기(다시 시작하면 `local_config.h` 값) |
| `VIDEO` | 공동현관 영상: 연결·크기·그림 수·손상·해독 시간·오류(미지원 annex 포함) |

## PC 도구

| 도구 | 용도 |
|---|---|
| `tools/rs485_log.py` | EW11에서 버스 수신 기록·분석(송신 안 함), `--mark`로 동작 시점 표시 |
| `tools/screenshot.py` | 화면 캡처, 터치 흉내 |
| `tools/assets_pack.py`, `make_font.py`, `make_assets.py`, `make_moon.py` | 화면 자원 생성 (달 지도 미리보기: `make_moon.py`가 로컬에 만드는 `tools/preview/moon_map.png`, git 제외) |
| `tools/upload_p4.py` | 업로드(자원 포함) |
| `tools/ha_bridge.py` | 선택: Home Assistant ↔ 패널 USB 브리지(엘리베이터·관리실·방문 호출) |
| `tools/android_panel.py` | 안드로이드 탭 앱: 설정 넣기(`config`), 디버그 명령(`cmd`), 캡처, 터치 (adb forward 127.0.0.1:8890) |
| `tools/make_android_assets.py` | 탭 앱 화면 자원(아이콘 PNG·달 지도·배경) |

테스트: `py -3 -m unittest discover -s tools -p "test_*.py"`
H.263 해독기(`HomePanel/h263.cpp`)를 고치면: `py -3 tools\h263_ref.py` (ffmpeg 해독 결과와 비교, WSL g++ 필요)

안드로이드 탭 앱(`android/`, [android/README.md](android/README.md)): `gradlew assembleDebug testDebugUnitTest`.
버스 송신은 `link/WallpadLink.kt`의 빌더로만(P4와 같은 승인 범위). 비공개 값은 APK에 넣지 말고 `android_panel.py config`로.
