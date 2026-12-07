# LANcap 전체 이미지 OTA (2026-12-06, 구현됨·호스트 시험 통과·보드에서 끝까지 확인)

요구: 커널·rootfs까지 무선으로 교체. **허가받은 사람만**: OTA 전용 PC 앱 + 암호 입력. 실패하면 SD를 직접 다시 씀(사용자 승인).

## OTA 도입 전 구조 (확인됨)
- SD GPT: uboot(0x2000, 4MB) / boot(0x4000, 12MB, 커널 zboot.img) / rootfs(0x10000~끝, 첫 부팅에 `grow`).
- 커널 명령행은 DTB에 고정: `root=/dev/mmcblk0p3 rootfstype=ext4 rootwait`. 루트는 읽기 전용 ext4(`ro,noatime`).
- rootfs.ext4 229MB, update.img 239MB. 커널에 `BLK_DEV_INITRD=y`, `INITRAMFS_SOURCE=""`(initramfs 없음).
- 보드 RAM, 이미지 크기 대비 여유 공간: 설계 당시 미확인. 이후 보드에서 OTA가 여러 번 끝까지 동작함을 확인([STATUS.md](STATUS.md)).

## 방식: 스테이징 파티션 + initramfs 플래셔
돌고 있는 루트는 자기 자신을 덮어쓸 수 없으므로:
1. SD를 **한 번** 새 배치로 기록: uboot / boot / rootfs(고정 512MB) / config(64MB, `/var/lib/lancap`, OTA 뒤에도 유지) / **ota**(나머지 = p5, ext4, 평소 마운트 안 함).
2. 갱신: PC 앱이 암호화된 이미지를 Wi-Fi로 보드의 ota 파티션에 올림 → 보드가 검증 → 표식 파일 기록 → 재부팅.
3. 커널에 내장한 **initramfs**가 루트를 마운트하기 전에 ota 표식을 보고, 이미지를 복호·검증해 rootfs(p3)와 boot(p2)에 씀(rootfs 먼저, boot는 마지막), 표식 삭제 후 정상 부팅.
   전원이 끊겨도 표식이 남아 있어 다음 부팅에 처음부터 다시 씀(rootfs 쓰는 도중 중단은 복구됨).
   boot를 쓰는 짧은 순간의 중단만 SD 재기록이 필요.

## 보안 (암호) — 암호는 보드의 root 암호를 씀 (사용자 지시 2026-12-06 "root암호")
- PC 앱 `tools/lancap_ota.py`가 root 암호를 입력받음(화면에 안 보임, 파일·로그·명령줄 인자에 남기지 않음).
- 이미지는 PC에서 scrypt(암호+무작위 솔트)로 키를 유도해 **AES-256-GCM 청크 암호화**(변조·잘림·순서 바뀜 검출, 버전 번호 포함).
- 업로드는 SSH(키 인증) 위에서 하고, 암호는 그 암호화된 통로 안에서만 보드로 가서 `/etc/shadow`의 root 해시와 대조(보드에 새 비밀을 저장하지 않음).
  틀린 암호는 거부, 5회 연속 실패 시 10분 잠금.
- 보드(실행 중인 시스템)가 ota 파티션에서 복호·태그 검증 후 평문 이미지의 sha256을 표식 파일에 적고 재부팅 → initramfs는 sha256만 확인하고 씀.
  ota 파티션은 평소 마운트하지 않고 root만 쓸 수 있음.
- 롤백 방지: 이미지의 단조 증가 버전이 현재보다 낮으면 거부.
- 한계: SD를 물리적으로 만질 수 있는 사람은 막지 못함(암호 보호 범위는 네트워크 경로).

## 열린 문제 (구현 전 확인)
1. 보드 RAM·SD 용량, ota 파티션 크기(이미지 ×2 이상 권장).
2. initramfs용 정적 도구(dd, sha256sum, 복호) — busybox가 rootfs에 없음(arm 정적 바이너리를 빌드에 포함해야 함, 복호는 간단히 openssl/작은 C 프로그램).
3. 커널 재빌드 필요(initramfs 내장) → 첫 도입은 SD 재기록.
4. 시험: 루프 장치(WSL)에서 플래셔 논리, 변조·잘림·잘못된 암호·중단 재개 시험. 실제 보드에서는 사용자가 지켜보는 상태에서 1회.

## 구현 (파일)
| 파일 | 역할 |
|---|---|
| `ota/lota.h` | 패키지 형식(헤더 128바이트 + AES-256-GCM 청크) |
| `ota/lancap_ota.py` | PC 앱: `pack`(암호화), `push [--apply]`(SSH로 올림), `status`. 암호는 숨김 입력, 인자·파일에 안 남김 |
| `ota/lancap-ota.c` | 보드: `stage`(암호를 shadow의 root 해시와 대조 → 복호·검증 → ota 파티션에 저장), `status`, `cancel`. 5회 실패 10분 잠금 |
| `ota/ota-init.c` | initramfs `/init`(정적): 저장된 이미지를 다시 검증해 rootfs → boot 순으로 쓰고 재부팅, 없으면 루트를 마운트해 `/sbin/init` |
| `scripts/build-ota.sh` | 위 두 바이너리를 SDK 툴체인으로 빌드, initramfs 목록 생성(`work/ota-build/`) |
| `sdk-overlay/.../parameter-lancap-sdmmc.txt` | SD 배치: uboot / boot / rootfs(512MB 고정) / config(64MB) / ota(나머지) |
| `rootfs/overlay/etc/systemd/system/lancap-ota-format.service` | 첫 부팅에 ota 파티션을 ext4로 포맷(없을 때만) |
| `ota/test-ota.sh` | 호스트 시험: 암호, 변조, 잘림, 순서 바뀜, 버전, 잠금, 플래셔 |

## 쓰는 법
1. 새 이미지를 만든 뒤 `work/` 에 `update.img`(SD용)와 `ota-version`이 생김. OTA 패키지는 같은 빌드의 `boot.img`/`rootfs.img`로 만듦:
   `py ota/lancap_ota.py pack --boot work/sdk/output/firmware/boot.img --rootfs work/sdk/output/firmware/rootfs.img --version <ota-version 값> -o lancap.lota`
   (파일은 WSL `work/sdk/output/firmware/`에 있음. rootfs.img는 ext4 원본, 크기는 rootfs 파티션 512MB 이하)
2. `py ota/lancap_ota.py push lancap.lota --host <보드 주소> --apply` (root 암호 입력)
3. 보드가 재부팅하며 initramfs가 씀(1~2분, 전원 끄지 말 것). 끝나면 새 이미지로 부팅.
   버전은 설치된 것보다 커야 함(이미지 빌드 시각이 자동으로 들어감).
- 한 번에: `py ota/lancap_ota.py update --host <보드 주소>`(암호화·업로드·적용·확인, `--no-apply`면 올리기만).

## 한계·주의
- **처음 한 번은 SD를 새로 써야 함**(새 배치 + initramfs 커널). 그 뒤부터 무선.
- boot(커널)를 쓰는 짧은 순간(12MB)에 전원이 끊기면 SD 재기록이 필요.
- 보드에서 여러 번 끝까지 동작함을 확인(업로드 → 플래시 → 재부팅, 설정 파티션 유지: [STATUS.md](STATUS.md)). 호스트 시험은 파일/가짜 장치로 함.
- 암호 보호 범위는 네트워크 경로. SD를 물리적으로 만지면 막지 못함.

## 스크립트·설정만 바꿀 때: OTA 없이 `lancap_deploy.py`
사용자 결정(2026-12-06): OTA는 꼭 필요할 때만. 스크립트(`usr/local/sbin/*`), 서비스 파일(`lancap-*.service`), `lancap.conf`만
바뀌었으면 `ota/lancap_deploy.py --host <주소>`가 바뀐 파일만 ssh로 보드에 복사(루트는 복사하는 동안만 쓰기 가능으로 바꾸고
실패해도 읽기 전용으로 되돌림), 해시로 확인한 뒤 재부팅합니다(`--no-reboot`: 재부팅 없이, `--dry-run`: 차이만 표시).
커널·드라이버·`lancap-ota` 같은 바이너리·새 패키지는 여전히 `lancap_ota.py update`가 필요합니다.
`lancap-events`만 바뀌었으면 재부팅 대신 `--no-reboot` 뒤 `systemctl restart lancap-events`로 충분하고(브리지는 그대로),
`lancap-ctl`로 다시 떴는지 확인합니다.
`rootfs/overlay`가 유일한 원본이라 다음 OTA 이미지에도 같은 파일이 들어갑니다. 설정 파티션(`/var/lib/lancap`)의 파일은 건드리지 않습니다.
