# RenkuMobileOS

iPhone X (D221, A11 / T8015)에서 돌아가는 RenkuOS (Haiku)입니다. 터치 홈
화면, Wi-Fi, 블루투스 오디오, 스피커, 측면 버튼과 볼륨 버튼, 그리고 R World
Radio를 지원합니다. 테더드 방식으로 부팅하고 RAM에서 실행됩니다. 폰의 iOS는
건드리지 않으며, 재부팅하면 iOS로 돌아갑니다.

[English](README.md) · 한국어

<p>
<img src="docs/screenshots/home.png" width="200" alt="홈 화면">
<img src="docs/screenshots/quick-settings.png" width="200" alt="빠른 설정">
<img src="docs/screenshots/radio.png" width="200" alt="R World Radio">
<img src="docs/screenshots/locale.png" width="200" alt="로케일 설정">
</p>

홈 화면과 앱, 상태 표시줄에서 끌어내린 빠른 설정, R World Radio, 로케일
설정입니다. 빠른 설정 스크린샷에서 네트워크 이름은 가렸습니다.

## 테스트된 기기

- iPhone X (palera1n 사용)

다른 기기에서는 테스트하지 않았습니다.

## 설치

macOS나 Linux에서 iPhone X를 USB로 연결하고 명령 하나로 설치합니다:

```
./install.sh
```

다음 순서대로 모두 처리합니다:

1. iPhone X IPSW에서 Wi-Fi와 블루투스 펌웨어를 `firmware/`로 추출합니다.
   처음 한 번만 실행되며, 시스템 볼륨 약 5 GB를 내려받습니다. 펌웨어는
   Apple의 것이므로 이 저장소에는 들어 있지 않습니다.
2. Docker에서 시스템 이미지(`out/renku.img.gz`)와 D221 디바이스 트리를
   빌드합니다. 첫 빌드 때는 빌드에 쓰는 Haiku 패키지(약 590 MB, 이 저장소의
   [packages-1 릴리스](https://github.com/rainygirl/RenkuMobileOS/releases/tag/packages-1))를
   내려받고 arm64 크로스 컴파일러를 빌드하므로 시간이 걸립니다.
3. 폰을 DFU 모드(측면 + 볼륨 다운)로 넣으라고 안내한 뒤, checkm8
   (palera1n)과 PongoOS로 부팅하고 이미지를 보냅니다.
4. 폰의 USB 네트워크를 기다렸다가 호스트 쪽을 설정합니다. 이때 sudo를
   묻습니다. `ready`가 출력되면 `ssh baron@10.42.0.1`로 폰에 접속할 수
   있습니다.
5. 처음 한 번만: 터치에는 폰마다 다른 보정값이 필요하고, 이 값은 iBoot가
   부팅할 때 넘기는 디바이스 트리에 들어 있습니다. 그래서 첫 부팅에서는
   터치가 되지 않습니다. 스크립트가 SSH로 폰에서 그 디바이스 트리를 읽고,
   IPSW의 `Firmware/D221_Multitouch.im4p`와 함께 터치 펌웨어를 만든 뒤
   (`tools/mtfw.py`, `firmware/multitouch/d221.rmtf`) 이미지를 다시
   빌드합니다. `./install.sh`를 한 번 더 실행하면 터치가 되는 상태로
   부팅합니다. `NO_TOUCH=1`이면 이 단계를 건너뜁니다.

그 뒤로는 펌웨어와 이미지를 재사용합니다. `./install.sh`를 다시 실행하면
폰 부팅만 합니다. `./install.sh --qemu`는 같은 빌드를 QEMU에서
부팅합니다.

### 필요한 것

- palera1n, pyusb가 설치된 python3, git, dtc, clang (C 전처리기로 사용),
  Docker (또는 Docker가 있는 머신을 가리키는 `DOCKER_HOST`)
- IPSW를 읽기 위한 macOS `hdiutil` 또는 Linux `apfs-fuse`. `NO_WIFI=1`을
  설정하면 펌웨어 단계를 건너뛰고 Wi-Fi와 블루투스 없이 부팅합니다.

### 선택 사항

- **부팅 시 Wi-Fi:** `local/wifi.conf`에 `WIFI_SSID=...`와
  `WIFI_PASSWORD=...`를 넣습니다. 이 파일은 로컬에만 남습니다.
- **R World Radio:** 빌드할 때
  [rworldradio](https://github.com/rainygirl/rworldradio)를
  `local/rworldradio`에 받아 RenkuMobileOS판을 이미지에 넣습니다.
  `NO_RADIO=1`이면 넣지 않습니다.

## 사용법

- **측면 버튼:** 한 번 누르면 화면이 꺼집니다. 다시 누르면 화면이 켜지고,
  실행 중인 앱 위로 홈 화면이 나옵니다.
- **볼륨 버튼:** 스피커와 블루투스를 포함한 모든 출력의 볼륨을 바꿉니다.
  버튼 옆에 레벨 막대가 표시됩니다.
- **상태 표시줄에서 끌어내리기:** 빠른 설정을 엽니다. Wi-Fi, 블루투스,
  무음, 포인터 토글과 볼륨 슬라이더, 알림이 있습니다.
- **홈 화면:** Radio, Terminal, Settings가 표시됩니다. 실행 중인 앱은 이름
  앞에 노란 세모가 붙습니다.
- **설정:** Wi-Fi, 블루투스, 배경화면, 로케일, 시간, 디버그 포인터
  스위치가 있습니다.

## 크레딧

- **RenkuOS:** RenkuOS 부분은 RenkuOS의 크레딧을 따릅니다.
- **Haiku:** Haiku 코드는 Haiku의 크레딧을 따릅니다.
- **배경화면:** "Webb Takes a Stunning, Star-Filled Portrait of the Pillars
  of Creation (Full View)". Credit: NASA, ESA, CSA, STScI; J. DePasquale,
  A. Koekemoer, A. Pagan (STScI).
  [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/) 라이선스이며,
  iPhone X에 맞게 잘라내고 크기를 조정했습니다.
  `data/renkumobile/backgrounds/CREDITS`를 참고하세요. ESA/Webb, NASA, CSA,
  STScI는 이 프로젝트를 보증하지 않습니다.
- **stb_image** (`src/apps/renkushell/stb_image.h`): Sean Barrett, 퍼블릭
  도메인 또는 MIT. 배경화면을 디코딩합니다.

## 라이선스

- **RenkuMobileOS:** MIT.
- **RenkuOS:** RenkuOS 부분은 RenkuOS의 라이선스를 따릅니다.

## AI 사용 고지

이 프로그램 개발에는 Claude가 활용되었습니다.

## 개발

`tools/dev.sh`는 런처(`src/apps/renkushell`)를 다시 빌드해서 실행 중인 폰에
USB로 바로 교체합니다. 재부팅은 필요 없습니다.
