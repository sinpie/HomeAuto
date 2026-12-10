# HomePanel 안드로이드 탭 앱

P4 패널(`HomePanel/`)과 같은 화면·기능을 안드로이드 태블릿에서 실행하는 앱입니다. Kotlin + Jetpack Compose.
LANcap에 접속하고, 월패드 RS485 버스는 LANcap(`RS|…` 줄) 또는 EW11로 읽으며, P4와 같은 승인 범위의 명령만 보냅니다.

- 확인한 기기: Galaxy Tab A7 (SM-T500, Android 10, 2000×1200). 최소 Android 10(API 29).
- 가로·세로 모두 지원(기기 회전을 따름). 화면은 P4 설계 좌표(가로 1024×600, 세로 600×1024)로 그리고 화면 크기에 맞춰
  확대합니다(비율이 다르면 가운데 정렬). 그래서 글자·카드 배치가 P4와 같습니다.

## 빌드·설치

Android Studio(JDK 동봉)와 Android SDK가 필요합니다. `android/local.properties`에 `sdk.dir=...`(git 제외).
앱 내장 코덱 때문에 SDK에 NDK 27.3.13750724와 CMake 3.22.1도 있어야 합니다(SDK Manager 또는
`sdkmanager "ndk;27.3.13750724" "cmake;3.22.1"`). APK는 ARM 기기용(`arm64-v8a`, `armeabi-v7a`)만 만듭니다.

```powershell
cd android
$env:JAVA_HOME = "C:\Program Files\Android\Android Studio\jbr"
.\gradlew.bat assembleRelease testDebugUnitTest
adb install -r app\build\outputs\apk\release\app-release.apk
adb shell am start -n com.homepanel.tab/.MainActivity
```

탭에는 **release** 빌드를 씁니다(디버그 키로 서명: debug 빌드 위에 그대로 깔리고 설정·기록 유지). debug 빌드는 Android가
최적화를 거의 끄고 돌려 그리기가 약 2배 느립니다(날씨 페이지 약 40ms → 약 20ms). release 빌드는 `run-as`가 안 되므로
앱 파일을 직접 만져야 할 때만 잠깐 `app-debug.apk`를 깔고 끝나면 release를 다시 깝니다.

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
LANcap 설정 망 비밀번호(`SETUP_PSK`)는 `LANcap/ebyte/local.env`(git 제외)에 있으면 함께 보냅니다(`CONFIG|setup|<hex>`).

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

## LANcap Wi-Fi 설정 (2026-12-09, 사용자 요청)

LANcap에 집 Wi-Fi 이름·비밀번호를 넘김(`LANcap/ebyte/WIFI_SETUP.md` §2.1, `core/WifiSetup.kt`). 버스 송신과 무관.

- 설정 화면 "LANcap Wi-Fi" 버튼(LANcap이 3분 넘게 없으면 강조) → 이름·비밀번호 입력 → 보내기.
- 탭이 저장한 Wi-Fi 비밀번호는 Android가 앱에 주지 않으므로 **비밀번호는 입력**. 이름은 LANcap이 알려 준 마지막 이름
  (`WIFI|MODE|…|<ssid hex>`, 23바이트 미만일 때)으로 미리 채우고, "목록"으로 주변 Wi-Fi(같은 이름은 한 줄, 가장 센 신호,
  센 순서, 숨은 망·33바이트 이상·`lancap-wifi-setup` 제외, 5줄 높이를 손가락으로 끌어 스크롤)에서 고를 수 있음. 목록은 위치 권한(처음 열 때 묻음)과
  위치 기능 켜짐이 필요(Android 10 규칙). 없으면 직접 입력.
- LANcap이 연결돼 있으면 지금 링크로, 없으면 설정 망 `lancap-wifi-setup`(WPA2, `SETUP_PSK`)에 앱만 잠깐 붙어
  (`WifiNetworkSpecifier`, Android 확인 창 한 번) 10.77.0.1:8891로 링크(같은 키) → 보낸 뒤 망을 놓아 집 Wi-Fi로 복귀.
  SM-T500(Android 10)은 Wi-Fi 두 개를 동시에 못 쓰므로 그동안 집 Wi-Fi(EW11·날씨)가 끊김.
- 줄: `WIFI|BEGIN`, `WIFI|SSID|<hex ≤48자>`…, `WIFI|PSK|<hex>`…, `WIFI|APPLY|<ssid 바이트>|<psk 바이트>`(한 줄 63바이트 한도).
  `WIFI|OK`는 "저장함"일 뿐이고, **성공은 집 망에서 `WIFI|MODE|sta|<그 이름>`을 받았을 때**(2분). `WIFI|ERR|이유`,
  `WIFI|LAST|fail|wrong_key/not_found/no_dhcp`는 화면에 이유로 표시.
- 확인(2026-12-09): 단위 시험, PC 가짜 LANcap으로 지금 링크 경로 끝까지(조각 5줄 → 같은 이름·길이로 복원 → OK →
  링크 끊김 → 다시 붙어 `MODE|sta`(23바이트로 잘린 이름) → 완료), 입력 화면·키보드 배치, 위치 권한 창, 주변 목록(중복 정리·스크롤·고르면 비밀번호 칸으로).
  설정 망 경로(실기기, 2026-12-09 09:49): 탭 스캔에 보임(2437 MHz, 약 -70 dBm) → 확인 창 "연결" → 결합 → DHCP 10.77.0.x
  (서버 10.77.0.1) → 링크 → `WIFI|MODE|setup` → 보냄 → `WIFI|OK` (망이 붙고 0.8초) → 망 놓음 → LANcap이 집 망으로
  돌아가 `MODE|sta|<그 이름>` → 완료.
- **Android 확인 창 주의(SM-T500, Android 10)**: 확인 창은 누가 닫을 때까지 남고, 다음 요청은 새 창 대신 **남아 있던 창을
  다시 띄움**("No devices found"나 "application has cancelled"가 바로 보이고 망이 있어도 못 찾음). 그럴 땐 "Try again"을
  누르면 다시 찾음(실기기 확인). 앱은 요청에 Android 시간 제한을 두지 않고 75초 뒤 스스로 거둠(창은 "취소됨"으로 남으니 확인을 누름).
  앱이 남의 창을 닫을 방법은 없음. 처음에는 `CHANGE_NETWORK_STATE` 권한이 빠져 요청이 바로 거절됐음(추가함).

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
  암호화 레코드의 H.263 그림을 플랫폼 디코더(`video/3gpp`)로, 없으면 앱 내장 디코더로 풀어 그림. 울리는 동안만 연결.
  AUTH 뒤에 보내는 것은 음성뿐이고, 그것도 LANcap이 이 탭에 상대 음성(`A`)을 보낸 뒤(이 탭이 통화를 받은 경우)에만 보냄(아래 "앱 내장 코덱").
- 첫 그림은 그 호출의 사진으로 저장(`files/calls/v<시각>.jpg`). 팝업을 먼저 닫아도 첫 그림까지는(최대 20초) 받음.
- `DOOR|talk|<장치>|wallpad`(월패드가 받음)·`DOOR|open|…`(문 열림): 팝업을 닫고 알림. `DOOR|end`: 팝업 닫기.
- `CAR|in|<hh:mm>|<번호 끝 4자리>`: 기록에 "차량 입차"로 추가(팝업 없음, 메뉴 점 표시).
- 홈 화면의 방문 호출 카드는 문마다 마지막 호출 시각을 기록 파일에서 읽음(앱을 다시 시작해도 "기록 없음"이 되지 않음, 2026-12-10).
- "방문 호출" 페이지: 방문 호출·차량 입차를 최신순으로 쌓음(앱 재시작 뒤에도 유지, 최대 2000개(2026-12-09 사용자 요청, 사진 약 22 MB), 페이지 넘김, 페이지 번호를 누르면 첫 페이지).
  시작할 때 기록이 가리키지 않는 사진·녹화·`.tmp`는 지움(기록 파일을 전부 읽었을 때만).
  사진이 있는 줄을 누르면 크게 봄. 월패드에서 받음/문 열림이면 줄에 표시.
- **벨소리(사용자 요구 2026-12-08, 멜로디 2026-12-09)**: 방문 호출 팝업이 떠 있는 동안 LANcap 브로커가 공동현관에 보내는 것과
  **같은 멜로디**(기분 좋고 몽환적인 D장조 5음 종소리 아르페지오, 한 번 4.2초)가 반복. 원본은 코드로 만듦(녹음 없음):
  `py -3 LANcap/ebyte/relay/make_ring.py android/app/src/main/res/raw/ring.wav 24000` → `res/raw/ring.wav`(모노 16비트
  24000 Hz, 약 200 KB; 가장 높은 배음이 약 5 kHz라 24 kHz로 충분). 멜로디를 바꾸면 이 명령으로 다시 만들 것(`make_ring.py`는 LANcap 세션 관리).
  `Chime.kt`가 읽어 끝없이 반복(끝이 0으로 페이드돼 이음새 딸깍 없음); 파일을 못 읽으면 예전 "딩동"(코드로 만든 E5→C5). 탭의 벨소리 음량·무음 모드를 따름(`USAGE_NOTIFICATION_RINGTONE`). "통화"를 누르면 멈추고 그 호출에는 다시 울리지
  않음(받기가 실패해도), 닫기·확인·`DOOR|end`·다른 곳에서 받음·팝업 시간 초과에도 멈춤. 앱이 뒤로 가면 멈춤.
  확인: 탭에서 `STATE`의 `ringtone`과 `dumpsys audio`의 재생기(`USAGE_NOTIFICATION_RINGTONE`, started)로. 귀로 들은 음량·음색은 미확인.
- **탭에서 받기·문 열기(LANcap 통화 중계, 사용자 승인 2026-12-08)**: 팝업의 "통화" → `ANSWER|<station>`, `RES|ANSWER|OK`면
  통화 중(음성은 영상 링크로). "문 열기" → `OPEN`, `RES|OPEN|SENT`(공동현관 TCP가 받음, 실제로 열렸는지는 모름)를 받으면
  **10초 뒤 스스로 `HANGUP`**(남은 초를 표시, 다시 열면 마지막 SENT부터 10초, OPEN은 3초에 한 번). "끊기"·팝업 시간 초과도 `HANGUP`.
  `DOOR|end`가 오면 타이머 취소하고 닫음. 끊는 것은 패드의 일(사용자 결정: LANcap은 중간에서 끊지 않음, 실제 월패드는 문 연 뒤 약 2.5초에 끊음).
  `RES|ANSWER|FAIL|…`·`LOST|…`·`RES|OPEN|DENY|…`는 팝업에 이유 표시. 10초 안에 답이 없거나 LANcap 링크가 6초 넘게 끊기면 통화 종료로 봄.
  명령 문자열은 `LancapLink`의 `answerCommand`·`OPEN_COMMAND`·`HANGUP_COMMAND`로만 만듦.
- 확인(2026-12-08): PC 가짜 LANcap(`LANCAPHOST`, 실제 키로 같은 핸드셰이크·암호화)으로 받기 → 문 열기 → 10.3초 뒤 `HANGUP`,
  4.5초 뒤 다시 열기 → 두 번째 SENT부터 10.3초 뒤 `HANGUP`, 3초 안 다시 누르기는 버튼이 꺼져 안 보냄, `DENY` 표시와 "끊기", 가로·세로.
  실제 LANcap(중계 꺼짐)에는 `ANSWER`에 `RES|ANSWER|FAIL|off`가 와서 "통화 중계가 꺼져 있습니다" 표시.
  **실제 공동현관 통화·문 열림은 아직 확인 못 함**.
- **LANcap 추가 줄(2026-12-10, LANcap 세션과 합의, 모두 하위 호환: 모르는 LANcap에는 안 옴)**:
  - `CAPS|1|<기능,..>`(접속 직후): `relay`가 없으면 "통화" 버튼이 "통화 불가"로 꺼짐. `hist`가 있으면 접속마다 한 번 `HIST|<epoch초>` 요청.
  - `HIST|V|<epoch>|<국번>|<miss|talk|open>|<by>|<발신 주소>`, `HIST|C|<epoch>|<in|?>|<4자리>`, `HIST|END|<n>`: 탭이 꺼져 있던 동안의
    호출을 시간 순서 자리에 넣음. 같은 국번 90초 안의 기록은 같은 호출로 보고 빈 칸(발신 주소, 결과)만 채움. epoch 0(보드 시계 동기 전)은 건너뜀.
  - `CALLER|<국번>|<주소>`(`DOOR|ring` 다음): 그 호출 기록에 발신 주소를 남기고 기록 줄에 "발신 …"으로 표시. 기록 파일의 V 줄 8번째 칸.
  - `STAT|<가동 초>|<월패드>|<브로커>`: 보관만(디버그 `NET`의 `stat`).
  - `DOOR|idle`(접속 직후, LANcap에 통화가 없을 때 한 번): 이전 링크에서 남은 LANcap 호출 팝업·통화를 닫음
    (버스로 온 세대 현관 벨 팝업은 그대로). 단위 시험으로 확인, 실제 남은 팝업으로는 미확인.
  - 실제 LANcap이 보낸 CAPS(2026-12-10): `relay,video,hist,stat,anycall,energy,notice,elog,eday`.
  - 받기는 문 번호 없는 호출(경비실 등)도 가능, **문 열기는 RING 번호 1·2(공동현관)일 때만**. 국번 `?`는 받기 안 보냄.
  - "통화"를 누르면 영상 링크(음성이 지나감)가 LIVE가 된 뒤 `ANSWER`를 보냄. 3초 안에 안 되면 보내지 않고 "영상 연결이 안 되어 받을 수 없습니다".
    `ANSWER`에 10초 동안 답이 없으면 `HANGUP`을 보내고 포기(늦은 OK로 공동현관이 빈 탭에 연결되지 않게).
  - 통화 중 다른 벨(세대 현관 등)은 기록과 알림만(통화 화면·음성 유지).
- **에너지 페이지(사용자 요청 2026-12-10, CAPS의 `elog`·`eday`·`energy`, 자료는 `core/EnergyLog.kt`)**: 메뉴 "에너지".
  LANcap이 월패드 대신 단지 서버의 에너지 페이지를 읽어(읽기만, 승인 2026-12-10) 10분마다 표본을 보냄.
  - 위: 항목(전기·가스·수도·온수·난방) 선택, 오늘 사용(자정 전 마지막 표본 대비), 최근 속도(서버 값이 바뀐 마지막 두 시각 사이의 증가 ÷ 시간,
    **서버 갱신 시각 기준**, 같은 값이 다시 오면 0이 아니라 "갱신 없음"), 검침값과 새 값을 처음 본 시각.
  - 아래: 이번 달 누적 선그래프(1일 0시 = `ENERGY|<이번 달>`의 검침량 − 사용량, 날마다 `EDAY` 첫 검침량, 지금 = 최신 `ELOG`).
    1일~첫 EDAY는 회색 점선(추정). 월말 예상(주황 점선) = 지금 누적 + 일평균 × (말일 24시 − 지금, 일 단위 소수).
    일평균 = 오늘부터 7일 전까지의 EDAY 중 가장 새것과 가장 오래된 것의 차이 ÷ 그 날 수(2일 이상, 아니면 "자료 부족"). 지난달 사용량은 회색 가로선.
    그래프 위 요약: "이번 달 <누적> · 월말 예상 <값> · 지난달 <값>".
  - 난방 단위는 "㎥?"(미확인).
  - 요청 규칙:
    - 접속(CAPS)마다 `ELOG|<가진 최신 epoch>`. 그 뒤 새 표본은 LANcap이 스스로 보냄.
    - 접속 직후와 그 뒤 30분마다(링크가 며칠씩 유지됨) 빠진 것만 물음: 오늘의 EDAY가 없으면 `EDAY|<가진 최신 날>`,
      이번 달·지난달 ENERGY가 없으면 그 달.
    - 지난달 값을 그 달이 끝나기 전에 받았으면(그때까지의 사용량일 뿐) 달이 바뀐 뒤 다시 물음.
    - ENERGY는 한 번에 하나(답 END/FAIL 또는 15초 뒤 다음). `FAIL|busy`는 10초 뒤 한 번만 다시. 기다리는 달이 아닌 답은 버림.
  - 검침량이 줄어든 구간(계량기 교체 등)에서는 일평균·월말 예상을 내지 않고, 그래프 선은 축 아래로 내려가지 않음.
  - 자료는 메모리에만 둠(표본 600개, 날 70개): 앱을 다시 시작하면 LANcap에서 다시 받음.
  - 체험 모드를 끄면 LANcap에 다시 접속함(체험 중에는 LANcap 줄을 버리므로 CAPS·표본·통화 상태를 새로 받음, 실기기 확인 2026-12-10).
  - 디버그: `ELOG`(상태), `DEMO|1`(체험 자료로 화면 보기).
  - "오늘 사용"은 자정 전 표본이나 오늘의 EDAY가 없으면 첫 표본부터 세고 "hh:mm 이후 (기록 시작)"으로 표시.
  - 공지(`NOTICE|…`)는 화면이 아직 없음: 디버그 `NOTICE|LIST`, `NOTICE|GET|all|<id>`, `NOTICES`(받은 원문)로만 확인.
  - 실제 LANcap 자료로 확인(2026-12-10, 가로 화면): ELOG 실시간 표본, ENERGY 두 달, NOTICE 목록·본문, 몇 시간 연결 유지 동안 거절 0줄.
  - **확인 못 함**: EDAY와 월말 예상(LANcap이 2026-12-11 00시부터 쌓음, 2일 이상 필요), 30분 갱신과 달이 바뀐 뒤 재조회(단위 시험만),
    세로 화면 배치.
  - 관찰(2026-12-10): 단지 서버의 전기 검침값이 06:49~14:02 동안 그대로였음(서버가 드물게 갱신) → 그동안 "오늘 사용 0.0", "갱신 없음".
- 시험: `link/LancapPeerTest`, `CallFlowTest`, `VideoPeerTest`가 127.0.0.1의 가짜 LANcap(`FakeLancap.kt`, 시험 키)과 실제 TCP로
  조각난 줄·폭주·순번 오류·재생·긴 줄·다른 키·재접속·받기/문 열기/끊기·재접속 중 통화 유지·새 줄들을 확인.
- 가상 연동 시험(2026-12-08): LANcap 작업 트리의 `lancap-events`(브리지 방식, `INTERCOM_RELAY=1`)를 WSL 네트워크 네임스페이스에서
  돌림. 가짜 월패드·가짜 공동현관(실제 H.263 그림 + G.723.1 음성)·가짜 엘리베이터 서버를 두고, 실제 탭을
  `adb reverse` → WSL 포워더로 붙임(시험 키). 7가지 모두 통과.
  - 월패드가 받는 학습 통화 2번
  - 탭이 받기: 약 2.4초 안에 `RES|ANSWER|OK`. 영상 약 15장/초, 양방향 음성(공동현관에 탭 음성 640패킷, ffmpeg로 풀림)
  - 문 열기 → `SENT` → 10.3초 뒤 자동 `HANGUP`
  - 발신자가 끊음 → 2.5초 안에 팝업 닫힘
  - 월패드가 먼저 받음 → 팝업 닫힘
  - 링크 끊김 → LANcap이 "is back"으로 통화 유지, 음성 이어짐
  - "끊기" 버튼
  이 시험에서 찾아 고친 것:
  - 끊긴 링크를 `RETRY_MS`(5초) 뒤에 다시 붙여 LANcap의 5초 유예를 넘김 → 방금 끊긴 LANcap에 바로 다시 붙음.
  - 통화 중 영상(=음성) 링크가 다시 연결되지 않음 → 2초마다 다시 붙음.
  - 링크가 끊긴 동안 `DOOR|end`를 놓치면 팝업이 남음 → 다시 붙은 뒤 3초 안에 `RES|ANSWER|OK`가 없으면 끝난 통화로 닫음.
  울리기만 하는 팝업(받기 전)에서 링크가 끊겨 `DOOR|end`를 놓친 경우: 다시 붙은 뒤 `DOOR|idle`이 오면 닫음(2026-12-10).
  `DOOR|idle`을 보내지 않는 옛 LANcap에서는 팝업 시간 초과(180초)까지 남음.
- 실기기 확인(2026-12-07): PC 가짜 영상 서버(시험 H.263 CIF 15fps, `adb reverse`)로 팝업 영상(6초 144장)·사진 저장·
  `DOOR|talk` 팝업 닫기·`CAR|in` 기록·사진 크게 보기·재설치 뒤 기록 유지, 가로·세로. **실제 공동현관 호출로는 아직 확인 못 함.**

## 공동현관 통화 녹화 (2026-12-09, 사용자 요청)

- 공동현관 호출마다 처음 **30초**(통화가 일찍 끝나면 거기까지)를 영상+음성 MP4 하나로 저장: `files/calls/c<epoch ms>.mp4`.
  - 영상: 해독한 그림을 태블릿 **하드웨어 H.264 인코더**(SM-T500: `OMX.qcom.video.encoder.avc`) 입력 면에 그대로 그림.
    352×288, 300 kbit/s 목표, 키 프레임 2초. 하드웨어 인코더가 없으면 소프트웨어 인코더.
  - 음성: **양방향**. 방문자 음성(G.723.1 해독)과 이 탭 마이크를 같은 8 kHz 트랙에 시각대로 더해 AAC-LC 16 kbit/s.
    방문자 음성은 통화를 가진 패널에만 오므로, 받기 전(울리는 동안)은 영상만 있음.
  - 그린 영상은 메모리에 모았다가(약 1 MB) 끝날 때 별도 스레드에서 파일로 씀(받는 스레드는 디스크를 기다리지 않음).
  - 호출 하나에 한 번만(통화 중 영상 링크가 다시 붙어도 다시 녹화하지 않음). 팝업을 닫아도 30초까지는 영상 링크를 유지.
- 크기(실측, 가짜 LANcap, CIF 15fps): 30초 **837 KB**(영상 206 kbit/s + 소리 16 kbit/s), 10초 237 KB → 1 GB에 약 1200개.
- **1 GB 규칙**: 녹화 파일 합이 1 GB(`CallLog.CLIPS_MAX`)를 넘으면 오래된 녹화부터 지움(사진은 남김).
  기록 자체가 2000개(`CallLog.MAX`)를 넘으면 그 기록의 사진·녹화도 함께 지워짐. 30초 녹화 약 1200개가 1 GB이므로 보통 1 GB 규칙이 먼저 걸림.
- 보기: 방문 호출 목록에서 사진을 누르면 큰 사진 창에 "영상 재생"(녹화가 있을 때) → 같은 자리에 재생(TextureView,
  "사진 보기"로 되돌림). VideoView(SurfaceView)는 이 탭에서 재생 중 나머지 화면이 비어 쓰지 않음.
- 확인(2026-12-09, SM-T500, 가짜 LANcap + 가짜 영상·음성 서버): 45초 호출 → 29.9초 파일(그림 448장, AAC 8 kHz), ffmpeg 해독
  오류 없음. 방문자 음성(시험음)과 마이크 소리가 같은 트랙에 들어 있음. 10초 호출 → 9.8초 파일. 탭에서 재생 확인.
  1 GB 지우기는 단위 시험만(실기기에서 1 GB를 채워 보지는 않음). **실제 공동현관 호출로는 아직 확인 못 함.**

## 앱 내장 코덱 (NDK, ARM 태블릿만, 2026-12-08)

안드로이드에는 G.723.1이 없고 H.263 디코더는 기기마다 있을 수도 없을 수도 있어서, 앱이 C 코덱을 직접 넣어 둡니다
(`app/src/main/cpp` → `libhomecodec.so`, `arm64-v8a`·`armeabi-v7a`만, NDK 27.3.13750724·CMake 3.22.1).

| 코덱 | 출처 | 용도 |
|---|---|---|
| G.723.1 인코더·디코더 (`cpp/g723/`) | FFmpeg 7.1 코드(**LGPL 2.1**, `cpp/g723/COPYING.LGPLv2.1`), 필요한 FFmpeg 함수는 `shim/ffshim.h` | 상대 음성 재생, 탭 마이크 음성 보내기. 인코더는 6.3 kbit/s(24바이트), 디코더는 6.3k·5.3k·무음 프레임 |
| H.263 디코더 (`cpp/h263/`) | 앱용으로 새로 작성(ITU-T H.263), 부호 표는 FFmpeg | 플랫폼 디코더가 없을 때. 기본(I·P 그림, 서브QCIF~16CIF, GOB 머리)과 Annex D. Annex E/F/G·H.263+ 머리는 거절 |

- Kotlin 쪽: `link/NativeCodecs.kt`(`G723Decoder`, `G723Encoder`, `AppH263`). 라이브러리를 못 읽으면(PC 단위 시험 등)
  `NativeCodecs.loaded = false`이고 영상은 플랫폼 디코더만, 음성은 없음.
- 음성: LANcap이 이 탭에 `A`(상대 음성)를 보내면 = 이 탭이 통화를 받았으면, 8 kHz로 풀어 스피커(`USAGE_VOICE_COMMUNICATION`)로
  재생하고, 처음 `A`를 받은 때부터 마이크(`VOICE_COMMUNICATION` 소스, 8 kHz, 안 되면 16 kHz를 반으로)를 30 ms마다 인코딩해
  위 방향 레코드(`U` 키 스트림, `VUP|` 태그, 머리말 "Intercom relay")로 보냄. 마이크 권한(`RECORD_AUDIO`)은 앱 시작 때 한 번 물음,
  권한이 없으면 재생만(`mic|no_permission`). 재생 버퍼가 0.3초 넘게 밀리면 프레임을 버림(받는 스레드를 막지 않음).
- 앱의 LGPL 부분은 공유 라이브러리로 따로 들어 있어 바꿔 넣을 수 있음. APK를 남에게 줄 때는 `cpp/g723`의 소스와 라이선스를 같이 줄 것.
- PC 확인: `py -3 tools\native_codecs_ref.py` (WSL gcc·ffmpeg). G.723.1 인코딩·디코딩은 ffmpeg와 **비트 단위로 같음**,
  H.263은 ffmpeg 인코더로 만든 8가지 흐름(서브QCIF~4CIF, GOB 머리, P 그림 300장 연속 등)에서 ffmpeg 출력과 PSNR 62~69 dB
  (차이는 IDCT 반올림, 최대 화소 차 2). 손상 입력(비트 뒤집기·잘림·쓰레기)을 ASan/UBSan으로 돌려 충돌 없음.
  PC 속도: H.263 CIF 2.6 Mbit/s 약 2.4 ms/장(정수 IDCT), G.723.1 인코딩 약 0.7 ms/30 ms.
- 손상 시험에서 찾아 고친 것(2026-12-08): FFmpeg G.723.1 인코더가 꽉 찬(잘린) 입력에서 32비트 `FFABS(INT_MIN)`(정의되지 않은 동작)
  → `ffshim.h`의 `hp_abs32`로 8곳 바꿈(ffmpeg와 출력 같음 유지). H.263 IDCT가 손상 계수에서 int 넘침 → 64비트 곱·16비트 자름
  (정상 흐름 출력은 그대로). 고친 뒤 G.723.1 300가지 손상 시드, H.263·G.723.1 10회 반복 모두 경고 없음.
- 디코더 고르기: 플랫폼 디코더를 먼저 쓰고, 만들 수 없으면 앱 디코더. 플랫폼 디코더가 그림을 30장 연속 내지 않으면 그 호출은
  앱 디코더로 바꿈. 둘 다 없으면 그림은 건너뛰고 음성은 계속. 마이크는 링크가 닫히면 멈춤(`mic|ended:…`).
- **확인 못 한 것**: Annex D(긴 움직임 벡터)는 ffmpeg H.263 인코더가 만들지 못해 대조 시험 없음. 실제 공동현관 카메라의 H.263 선택
  사항과 실제 G.723.1 음성(통화를 아직 잡지 못함), 귀로 듣는 음질·에코, 말소리 크기.
- 실기기(SM-T500, 2026-12-08): 가짜 LANcap(`adb reverse`, CIF 512 kbit/s 15fps + G.723.1 음성 30 ms마다)으로
  `VIDEOSOFT|1` 앱 디코더 180장 오류 0, 상대 음성 367프레임 재생, 마이크 355레코드를 30 ms 간격으로 보냄(가짜 LANcap에서 태그·순서
  모두 맞음, ffmpeg로 풀림). 통화 중 앱 CPU(한 코어 기준) 앱 디코더 61~67%, 플랫폼 디코더(`OMX.qti.video.decoder.h263sw`) 57~75%.
  최종 코드로 10회 반복(앱·플랫폼 디코더 번갈아, 회마다 120장 + 음성 234프레임): 매번 위 레코드 214~221개 손상 0, 앱 재시작·충돌 기록 없음.

## RS485 버스를 LANcap으로 (2026-12-10, 사용자 요청: EW11은 떼어낼 예정)

LANcap 보드가 버스를 직접 읽고 패드의 명령을 대신 보냅니다(규격: `LANcap/ebyte/WALLPAD_PROXY.md` §7.4).

- **경로 고르기**(P4와 같은 규칙): LANcap의 CAPS에 `rs`가 있고 `RS|S`가 `up`·`quiet`이면 EW11 소켓을 닫고 이 경로만 씀.
  `RS|S`가 `down`·`off`이거나, 45초 동안 `RS|S`·`RS|P`가 없거나, LANcap 접속이 끊기거나, CAPS에 `rs`가 없으면 EW11(주소가 설정돼 있을 때).
  다시 `up`·`quiet`가 오면 이 경로로 돌아옴. 두 경로로 동시에 보내지 않음(같은 버스 빈틈에서 충돌).
  경로가 바뀌면 보내던 명령은 실패 처리하고 대기열을 비움.
- **받기**: CAPS마다 `RS|SUB|1`. `RS|S|<up/quiet/down/off>|…`가 버스 상태(`up`·`quiet` = 연결됨, 화면의 "연결됨"은 `up`일 때),
  `RS|P|<질의>|<응답 또는 ->`의 두 패킷은 체크섬을 확인한 뒤 질의·응답 순서로 EW11 때와 같은 해석 코드에 넣음.
  체크섬이 틀리거나 질의·응답 자리가 바뀐 줄은 버림. 값 만료(난방 15초, 그 밖 30초)는 그대로.
- **명령**: 빌더·대기열·장치별 간격 제한은 EW11 때와 같고(한 번에 하나), 보내는 부분만 `RS|C|<id>|<본문 hex>` 한 줄.
  버스 빈틈 찾기와 다시 보내기는 LANcap이 하므로 앱은 다시 보내지 않음. `RS|R|<id>|ok|<응답>`이면 완료(응답을 장치 상태에 반영),
  `fail|<이유>`면 실패(이유는 `DEV`의 `reason`), 20초 동안 답이 없으면 실패(`timeout`), LANcap 접속이 끊기거나 경로가 바뀌면 실패(`link`)하고 대기열을 비움.
  실패한 카드의 문구는 이유에 따라 "연결 끊김"(`link`·`replaced`), "명령 꺼짐"(`tx`·`off`·`down`), "버스 혼잡"(`busy`·`full`), "허용 안 됨"(`form`), 그 밖은 "응답 없음".
  EW11 경로의 실패도 같은 말로 남김: 빈틈을 못 찾으면 `busy`, 보냈으나 확인이 없으면 `noreply`.
  LANcap도 허용 명령 목록을 다시 검사함.
- 화면: 설정의 "RS485" 칸이 `LANcap`과 "읽기·명령"/"읽기만"(LANcap의 tx)을 보여 줌. 포트가 안 열리면 "LANcap RS485 포트 열리지 않음".
- 디버그: `NET|rs|<CAPS에 있음 0/1>|live|<이 경로 사용 중 0/1>|state|<상태>|tx|<0/1>`.
- **실기 확인(2026-12-10 밤, SM-T500, 보드 UART1 + RS485 모듈)**: CAPS에 `rs`, `NET|rs|1|live|1|state|up|tx|1`, 난방 값이 LANcap 경로로 들어옴.
  화면에서 거실 설정 온도를 올렸다 내림(원래 값으로 되돌림): `RS|C` → 1~3초 안에 완료, 난방 응답의 설정 온도가 따라 바뀜.
  도중에 LANcap 접속이 다시 맺어진 순간의 명령 하나는 실패로 끝났고(다시 누르니 성공), 그 뒤 실패 이유 `link`를 남기도록 고침.
- LANcap이 송신 시점을 바꾼 뒤(한 바퀴 끝의 100 ms 쉬는 틈, 15초 제한은 `RS|C` 도착부터) 다시 잼: 거실 설정 온도 올리기·내리기 각 1건이 누른 뒤 약 4.1초에 완료
  (디버그 포트로 0.1초마다 물어 본 값, 원래 값으로 되돌림). 줄 형식은 그대로라 앱은 고치지 않음. 앱은 `RS|R`을 20초 기다리므로 LANcap의 약 16.5초 안에 듦.
- 경로 순서: CAPS에 `rs`가 있고 `RS|S`가 `up`/`quiet`이면 곧바로 LANcap 경로. EW11은 `rs`가 없거나 `down`/`off`·조용할 때만 쓰는 후순위(사용자 2026-12-10).
  EW11 경로의 송신 시점은 예전 규칙(응답 없는 `5A` 스캔 뒤 30 ms) 그대로: LANcap이 실제 버스에서 이 규칙이 다음 스캔과 겹친다고 알려 왔으나 EW11로는 다시 재 보지 않음.
- **확인 못 함**: `down`/`off`·45초 조용함으로 EW11에 되돌아가는 것은 단위 시험만(실기에서 포트를 내려 보지 않음). 난방 외 명령(가스·조명·콘센트·환기), `fail` 이유별 문구,
  인터폰·현관 스위치 소식 패킷(이 집 버스에서는 이 경로로 아직 못 봄), 하루 이상 연속 동작.

## 디버그 포트 (P4의 USB 시리얼 대신)

앱은 **127.0.0.1:8890에서만** 듣습니다(네트워크에서는 접속 불가). PC에서 `adb forward`로 연결합니다.

```powershell
py -3 tools\android_panel.py cmd NET DEV STATE
py -3 tools\android_panel.py tap 512 300
py -3 tools\android_panel.py shot shot.png
```

| 명령 | 응답 |
|---|---|
| `NET` | `NET|mode|android`, `NET|lancap|…|lines|…|rejected|…|sessions|…|caps|<기능 목록>|stat|…|hist_added|…`, `NET|state|…`, `NET|ip|<탭 IP>|rssi|…|ew11|…`, `NET|done`. P4와 형식이 다름(`NET SCAN`·WiFi 끊김 이유·`NET|loc` 없음) |
| `DEV` / `ASSETS` | P4와 같은 형식 |
| `AUTOSTART` | `ready` 또는 `needs_overlay_permission` |
| `PERF` | 그리기 시간(마지막·최대)·프레임 수·힙·구간별 최대(`PERF\|section\|이름\|max_us\|n`: nav, page_*, sun_moon, hourly, weekly, moon, ring ..). 최댓값 초기화 |
| `STATE` | `page`·`demo`·`elev`·`dir`·`calling`·`pending`·`ring`·`weather`·`place`·`wallpad_addr`·`lancap_rssi`·`bridge`·`lancap`·`dimmed`·`wakes`·`ghosts`·`ring_station`·`video`(IDLE/CONNECTING/LIVE/ENDED/FAILED)·`frames`·`photo`·`calls`·`ringtone`(벨소리 울림)·`talk`(NONE/ANSWERING/TALKING)·`hangup_s`(자동 끊기까지 초, -1 없음)·`talk_error`·`wifi_lock`(WiFi 저지연 잠금 잡음) |
| `CALLS` | 최근 기록 8개(`CALLS|V|<epoch ms>|<문>|<장치>|<결과>|<사진>|<녹화>`, `CALLS|C|<epoch ms>|in|<hh:mm>|<4자리>`)와 영상 상태, `CALLS|decoder|<platform:이름/app>|forced_app|…|codecs|<라이브러리 읽힘>|no_picture|<그림 없이 끝난 수>|voice_in|<재생 프레임>|voice_out|<보낸 프레임>|mic|<-/on/no_permission/failed/ended:…>|clip|<-/on/ok/novoice/nopicture/failed:…>|encoder|<H.264 인코더>|clip_bytes|<마지막 녹화 크기>` |
| `ELOG` | 에너지 자료: `ELOG|state|<-/wait/ok/fail:이유>|samples|<표본 수>|newest|<epoch>|days|<EDAY 수>|supported|<CAPS에 있음>` |
| `DEMO|1` / `DEMO|0` | 체험 모드 켬 / 끔(설정 화면의 스위치와 같음, 끄면 LANcap에 다시 접속) |
| `NOTICE|LIST`, `NOTICE|GET|all/own|<id>`, `NOTICES` | 공지 화면이 생길 때까지의 시험용: 단지 서버 공지 목록·본문을 LANcap에 요청(읽기만) / 받은 `NOTICE|…` 원문(최근 80줄) |
| `VIDEOSOFT|1` / `VIDEOSOFT|0` | 시험용: 다음 호출부터 플랫폼 디코더가 있어도 앱 내장 H.263 디코더를 씀 / 되돌림 |
| `VIDEOHOST|host:port` | 시험용: 영상 접속 주소를 바꿈(빈 값 = LANcap). 앱을 다시 시작하면 사라짐 |
| `LANCAPHOST|host:port` | 시험용: LANcap 이벤트 링크를 비콘 대신 이 주소로(가짜 LANcap + `adb reverse`), 빈 값 = 비콘. 앱을 다시 시작하면 사라짐 |
| `WIFILOCK|on/off/auto` | 시험용: WiFi 저지연 잠금 강제 켬·끔 / 자동(기본, 앱을 다시 시작하면 자동). 답 `WIFILOCK|mode|…|held|…` |
| `WIFISETUP`, `WIFISETUP|open/ssid|…/psk|…/submit/close/forget` | 시험용: LANcap Wi-Fi 입력 창을 손 대신 조작, 상태(`step`·`mode`·`last_fail`·`setup_psk` set/none·`msg`). `forget` = 기억한 이름 지움 |
| `PAGE|HOME` 등 | 페이지 이동 |
| `TAP|x|y` | 설계 좌표 터치(손가락과 같이 깨우기·고스트 규칙을 거침), `TAP|done`/`TAP|ignored` |
| `PAN|dx|dy` | 지도 끌기 |
| `CONFIG|ew11|host|port`, `CONFIG|lancap|<64hex>|port`, `CONFIG|place|이름|lat|lon`, `CONFIG|dim|<0..100>`, `CONFIG|setup|<hex>`(LANcap 설정 망 비밀번호), `CONFIG|show` | 설정 |
| `PING`, `ELEV|…`, `RING|…`, `OFFICE|…`, `DOOR|…`, `CAR|…` | `tools/ha_bridge.py`와 같은 브리지 줄(`DOOR`·`CAR`는 시험용) |
| `SHOT` | 대신 `adb exec-out screencap -p` |

## 구조 (`app/src/main/java/com/homepanel/tab/`)

| 파일 | 내용 (P4 대응) |
|---|---|
| `core/PanelController.kt` | 화면 상태·동작·밝기 규칙·디버그 명령 (`app.cpp`) |
| `link/WallpadLink.kt` | 버스 수신(EW11 또는 LANcap `RS|P`)·명령 빌더·대기열·응답 확인 (`wallpad_link.cpp`). 버스 송신은 이 파일에만 |
| `link/LancapLink.kt` | LANcap 비콘·HMAC 인증·암호화 줄 (`wallpad_link.cpp`의 lancap), 설정 망 경로(`Route`) |
| `core/WifiSetup.kt` | LANcap Wi-Fi 설정 흐름(입력·주변 목록·설정 망·확인) |
| `link/VideoLink.kt` | LANcap 호출 영상(TCP 8893)·H.263 디코딩(플랫폼 또는 앱)·음성 재생과 마이크 음성 보내기 |
| `link/NativeCodecs.kt`, `cpp/` | 앱 내장 코덱: G.723.1(LGPL 2.1), H.263 디코더 (JNI `libhomecodec.so`) |
| `link/CallRecorder.kt` | 공동현관 통화 녹화(H.264 + AAC → MP4) |
| `core/CallLog.kt` | 방문 호출·차량 입차 기록(파일, 사진·녹화, 1 GB 규칙) |
| `core/EnergyLog.kt` | 에너지 표본·날 시작 값·월 사용량 보관과 계산(오늘 사용, 최근 속도, 월 그래프, 월말 예상) (`energy.cpp`) |
| `core/Config.kt`, `core/SkyWork.kt` | 앱 전용 저장소의 설정, 해·달 경로와 식 계산 작업 |
| `weather/Weather.kt`, `weather/MapTiles.kt` | Open-Meteo·IP 위치·지명 검색, Esri 지도 타일 (`weather.cpp`, `geo_map.cpp`) |
| `astro/` | 해·달·행성·식 계산 (`astro.cpp`) |
| `ui/Painter.kt`, `ui/Screens.kt`, `ui/MapView.kt`, `ui/MoonRender.kt` | 그리기 (`gfx.cpp`, 화면 함수들) |
| `ui/PanelScreen.kt` | Compose 캔버스·터치(탭은 손을 뗄 때, 끌기·두 손가락 확대) |
| `DebugServer.kt`, `MainActivity.kt` | 디버그 포트, 창(화면 켜짐·막대 숨김·밝기)·WiFi 잠금 |
| `Chime.kt`, `BootReceiver.kt`, `AndroidNet.kt` | 벨소리, 부팅 뒤 자동 시작, 네트워크 상태·Wi-Fi 검색 |

단위 시험(`app/src/test`, 103개, 2026-12-10 모두 통과): 버스 틀·명령(EW11·LANcap 경로), LANcap 링크(가짜 LANcap과 실제 TCP), 통화 흐름, 영상 링크,
Wi-Fi 설정, 에너지 계산, 천문 계산, 벨소리.

- 화면 자원(아이콘 128px 흰색 알파 PNG, 달 지도 `moon.bin`, 배경)은 `py -3 tools\make_android_assets.py`로 P4와 같은
  그리기 코드에서 만듭니다.
- 스레드: 버스·LANcap·날씨·지도는 각자 스레드, 화면은 메인 스레드에서 250ms마다 스냅샷을 읽고 바뀌었을 때만 다시 그림.
- WiFi: 멀티캐스트 잠금(LANcap 비콘이 UDP 방송), `WIFI_MODE_FULL_LOW_LATENCY` 잠금(아래 "명령 확인").

## 소모전류 (2026-12-09)

실측(SM-T500, AC 충전기): 화면 어두움 = 배터리 +238 mA(충전), 밝음(80%) = **-307 mA(꽂혀 있어도 줄어듦)**.
차이 약 545 mA는 대부분 화면. 탭이 잡은 충전 전류 한도가 500 mA라 밝을 때 못 따라감 → 충전기·케이블을 원래 것(15 W,
2 A 이상)으로 바꾸는 게 가장 큼(사용자 몫). 늘 꽂아 두므로 기기의 배터리 보호(85%)도 권함.

앱에서 한 것:
- LANcap 링크: 명령을 50 ms마다 찾으며 시간 초과 예외로 깨던 것(초당 20번, CPU 한 코어의 7%) → 명령은 쓰기 스레드
  (`lancap-tx`)가 대기열에서 바로 보내고, 읽기는 1초씩 기다림. CPU 거의 0, 명령 4줄이 40 ms 안에 나감(가짜 LANcap).
- WiFi 저지연 잠금(`WIFI_MODE_FULL_LOW_LATENCY`, WiFi 절전 끔)은 화면이 밝을 때·호출·통화·Wi-Fi 설정·월패드 명령
  대기·엘리베이터 호출 대기 중에만. 어두운 대기 중에는 절전 허용. 디버그 `WIFILOCK|on/off/auto`, `STATE`의 `wifi_lock`.
- 확인(어두운 화면, 같은 빌드에서 잠금 켬·끔 8분씩 두 번 번갈아): 절전 상태 버스 패킷 약 15,600개 오류 0
  (켬 상태와 같은 수준), LANcap 294줄 모두 받음(거절·재연결 0), ping 200번 모두 응답. 지연은 중간 3 → 55 ms,
  최대 17 → 134 ms. **아낀 전류는 못 잼**(시험 중 배터리 98%로 충전이 멈춰 충전 전류로 비교 불가).
  실제 현관 벨을 절전 상태에서 따로 세지는 못함(벨도 같은 버스 패킷).
- 그리기: 어두운 홈 화면은 1분에 2번만 다시 그림(바뀔 때만).

## 명령 확인 (탭 WiFi 지연)

탭의 WiFi 왕복이 30~100ms라 장치 응답이 다른 월패드 조회 **뒤에** 도착하는 경우가 많았습니다(실측 2026-12-07:
설정 온도 23→24가 5번째 시도에 완료, 24→23은 실패로 표시됐지만 실제로는 바뀜). 그래서:

- 응답 종류가 명령에만 나오는 것은 늦게 와도 인정: 설정 온도(`B0 7F` + 우리 그룹·값), 난방 켜기/끄기(`B0 7D` + 그룹·값),
  가스 잠그기(`B0 78`). 조명·콘센트·환기는 응답 형식이 일반 조회와 같아 늦은 응답을 인정하지 않음(단위 시험 있음).
- WiFi 저지연 잠금(화면이 밝을 때·호출·명령 대기 중에만, 아래 "소모전류").

수정 뒤 실기기 설정 온도 ±1 6회: 모두 완료, 시도 1~3회, 1.0~3.7초.

## 실기기 확인 (2026-12-07, SM-T500)

- 가로 6페이지·세로 6페이지 화면, 실데이터(버스 연결·난방 4방·LANcap·월패드 주소), 사이드바·하단 탭 이동.
- 1분 뒤 어두워짐, 첫 터치 깨우기, 같은 자리 고스트 무시, 다른 자리 동작.
- 체험 모드: 보일러 ±·켜기, 조명, 가스 확인·잠금, 환기(풍량 2단→3단→자동, 끄기·켜기), 방문 호출 시험, 엘리베이터 움직임.
- 브리지 `PING`/`RING`, 지도(가로·세로): 끌기·확대(위성+글자)·검색·결과 선택·취소.
- 실제 버스: 난방 설정 온도 ±1(위 참고). LANcap 전원 재시작 뒤 자동 재연결.
- **확인 못 함(일부러)**: 실제 가스 잠그기(원격으로 못 엶), 실제 조명·콘센트·환기(이 집은 응답 없는 장치), 
  엘리베이터 호출(수동 시험 항목). 설정 동기는 양방향 확인(위 "설정 공유").

## 속도·메모리 (2026-12-07 측정, SM-T500, release)

- 버스 작업: 몇 ms마다 돌면서 매번 시스템에 네트워크 상태를 물어(바인더 호출) **CPU 한 코어의 약 25%**를 썼음 →
  네트워크 상태는 `registerDefaultNetworkCallback`으로 받아 두고 250ms마다만 확인, 읽기 대기는 명령 대기·패킷 조각이
  있을 때만 5ms(그 밖엔 20ms) → **약 2~3%**. LANcap 작업: 바이트마다 소켓을 읽고 10ms마다 깨던 것 → 버퍼·50ms → 6% → 1% 미만.
  버스·LANcap 연결과 패킷 수신은 확인. **바뀐 대기 시간으로 실제 버스 명령을 보내는 것은 아직 확인 못 함.**
- 그리기(페이지 전환 뒤 한 장): 날씨 약 40ms → 14~20ms, 홈 13~17ms → 5~10ms. 글자 배치를 글꼴별로 보관(너비 재고
  그릴 때 두 번 재던 것), 아이콘 색 필터 보관, 해·달 경로 점 144개를 한 번에 그림, release 빌드.
  미리 컴파일(`cmd package compile -m speed`)은 첫 장만 빨라지고 이후 차이가 없어 쓰지 않음. R8 축소는 시험하지 않음.
- 영상: 그림 한 장마다 새로 만들던 비트맵(CIF 약 400KB)·평면 버퍼를 3장 돌려 씀(1초 15장에도 할당 없음).
  가짜 영상 서버로 112장 표시·사진 저장 확인.
- 지도 타일 RGB565(P4 화면과 같음, 캐시에 2배). 메모리(PSS) 약 73~95MB, 그중 그래픽 약 34MB(창 버퍼).
- 함께 고친 것: 체험 모드를 끝내도 실제 호출 기록·개수가 돌아오지 않던 것, 터치 테두리(160ms)가 다음 변화까지 남던 것,
  지도 내려받기 스레드끼리 HTTP 코드를 섞던 것.
