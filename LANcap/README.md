# LANcap — 월패드와 아파트 망 사이의 이더넷 탭

기존 월패드와 아파트 서버 사이에 끼워 넣는 작은 장치입니다. 두 유선 포트 사이를 **투명하게 전달**하면서 지나가는 패킷을 보고,
알아낸 정보(엘리베이터 층·호출, 월패드 주소 등)를 **집 안 Wi-Fi로 HomePanel(7인치 패널)에 전달**합니다.

```
아파트 서버 ── [eth0] LANcap [eth1] ── 기존 월패드
                       │ Wi-Fi (USB 동글: Archer T3U Plus / TX20U)
                       └── HomePanel (최대 8대, ebyte/BROKER.md)
```

eth0(아파트)/eth1(월패드)은 예상 기본값입니다. 실행 중 들어오는 프레임으로 확인하고, 반대로 꽂혔으면 스스로 바꿉니다
(`SIDES=auto`, [ebyte/BROKER.md](ebyte/BROKER.md) §8 "포트 방향"). 확인 전에는 유선으로 아무것도 보내지 않습니다.

## 폴더

| 폴더 | 내용 | 상태 |
|---|---|---|
| [`ebyte/`](ebyte/README.md) | **현재 쓰는 구현.** EBYTE ECB41-PGE1N2-N(RK3506G2) 보드용 최소 Ubuntu 이미지, 브리지·이벤트·감시 스크립트, OTA·배포 도구, 시험 | 보드에 설치되어 동작 중 |
| [`drivers/`](drivers/README.md) | USB Wi-Fi 동글(TX20U = RTL8852AU, T3U Plus = RTL8812BU) 리눅스 드라이버 설명서, 저메모리 패치, 다른 CPU용 빌드 스크립트 | T3U Plus 사용 중, TX20U 확인 완료 |
| [`case/`](case/README.md) | ECB41 보드용 3D 프린트 케이스(아래판·뚜껑) 생성 스크립트, STL, G-code | 출력용 파일 |
| [`esp32p4/`](esp32p4/README.md) | 첫 시도: 7인치 ESP32-P4 보드 + W5500으로 만든 브리지·모니터 펌웨어(ESP-IDF) | 보류(빌드·실기기 미검증). ECB41로 대체 |

## 문서 (ebyte)

| 문서 | 내용 |
|---|---|
| [ebyte/README.md](ebyte/README.md) | 구성, 출처, 빌드 순서, 성능 실측 |
| [ebyte/BUILD.md](ebyte/BUILD.md) | 이미지 빌드 절차 |
| [ebyte/OTA.md](ebyte/OTA.md) | 무선 업데이트(이미지 전체)와 스크립트만 바꾸는 배포(`lancap_deploy.py`) |
| [ebyte/ELEVATOR_PROTOCOL.md](ebyte/ELEVATOR_PROTOCOL.md) | 엘리베이터 프로토콜(TCP 7020), 상태 조회·호출 송신 규칙, 감시 도구 |
| [ebyte/BROKER.md](ebyte/BROKER.md) | 상태 브로커(구현됨): 여러 패널, 캐시 응답, 동시 push, 호출 합치기, `lancap-ctl` |
| [ebyte/STATUS.md](ebyte/STATUS.md) | 작업 기록: 확인한 사실, 결정, 해결한 문제, 남은 일 |

## 지켜야 할 것

- 유선 포트로는 **승인된 것만** 보냅니다: 엘리베이터 상태 조회(읽기 전용)와 패널의 엘리베이터 호출(사용자 승인 2026-12-06).
  그 밖에는 수신만 합니다. 자세한 안전장치는 ELEVATOR_PROTOCOL.md.
- 비공개 값(패널 키, Wi-Fi 정보, 차량 번호, 주소)은 `ebyte/local.env`, `ebyte/local.plates`, 보드의 설정 파티션에만 둡니다(git 제외).
- 보드가 꺼지면 월패드와 아파트 망 연결도 끊깁니다(바이패스 회로 없음).
