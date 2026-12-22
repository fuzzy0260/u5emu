# u5emu — Samsung YP-U5 칩 레벨 에뮬레이터

배터리 수명이 다해 가는 Samsung YP-U5 MP3 플레이어를 소프트웨어로 보존하기 위한 프로젝트입니다.
기기의 SoC(SigmaTel **STMP3770**, ARM926EJ-S)를 [Unicorn](https://www.unicorn-engine.org/)
위에서 흉내 내고, **실제 1.57 펌웨어를 수정 없이** 그대로 실행합니다.

> 펌웨어(.ROM/.sb)와 개인 데이터는 이 저장소에 들어 있지 않습니다. 직접 가진 기기와
> 업데이트 파일로만 실행할 수 있습니다. 자세한 분석 기록은 [NOTES.md](NOTES.md)에 있습니다.

> **처음 설치한다면 [MANUAL.md](MANUAL.md)를 보세요.** 필요한 파일부터 Windows와 폰에서 켜기까지 순서대로 적어 두었습니다.

## u5emu: Windows, 안드로이드 프로그램

평소에 쓰는 프로그램입니다. 버전은 `VERSION` 파일 하나로 같이 관리합니다.

- Windows: [win/README.md](win/README.md), 안드로이드: [android/README.md](android/README.md)
- 둘 다 빌드: `build_all.bat` → `dist\u5emu-<버전>.exe`, `dist\u5emu-<버전>.apk`
- 업데이트: exe는 `win\u5emu\u5emu.exe`에 덮어쓰고(설정은 그대로), APK는 폰에 복사해 그대로 설치합니다(설정 유지).

## 현재 상태

| 항목 | 상태 |
|---|---|
| 펌웨어 복호화 (SB2, 제로 키) | 완료 |
| 부팅 (업데이터 → Live Update → 플레이어) | 완료. 펌웨어 기준 부팅 약 3.5초 |
| 저장장치 (드라이브 계층 HLE + FAT VHD) | 완료. 한글 파일명 포함 262개 파일 검증 |
| 음악 DB 생성 | 완료 (펌웨어가 직접 생성) |
| 화면 (128×64 4비트 흑백 OLED) | 완료. PNG/GIF로 저장 |
| 버튼 7개 (LRADC 저항 사다리) | 동작. 짧게/길게/반복 구분 |
| 타이머 (TIMROT, OS 틱) | 완료. 펌웨어가 직접 10 ms 틱을 설정 |
| 첫 실행 설정 → 재생 화면 | 완료. 재생/일시정지 표시까지 |
| 전원/잠금, `…/녹음` 버튼 (PSWITCH) | C 코어에서 동작. 전원: 짧게 = 잠금, 3초 = 끄기(설정 저장). `…`: 짧게 = 사용자 기능, 길게 = 녹음 |
| 소리 출력 (APBX DMA + AUDIOOUT) | 완료. C 코어는 ROM 샘플레이트 변환기(#33/#34)까지 구현. Python 쪽은 예전 우회 방식 그대로 |
| 녹음 (AUDIOIN) | C 코어에서 동작. PC 기본 마이크를 녹음 중에만 사용 |
| 곡 정보 (곡명·가수·앨범·시간·순번) | C 코어에서 동작 (`core/u5track.c`) |
| 안드로이드 앱 (`android/`) | S23 Ultra에서 부팅·재생·미디어 버튼·이어하기 확인, 녹음은 시험 전 ([설치 방법](android/README.md)) |
| 평소에 쓰는 앱 (`u5app.py`) | 동작. 전원 켜기부터 끄기까지, 설정과 상태 저장 |

**참고**: AUI 버튼음은 파일보다 4배 빠르게(짧고 높게) 납니다. 펌웨어가 22.05 kHz 모노 파일을 44.1 kHz 스테레오로 재생하기 때문이며, 실기도 짧고 높은 소리였던 것으로 기억합니다. 켜짐·꺼짐 소리는 정상 속도입니다.

기기 볼륨(위/아래)이 소리 크기에 그대로 반영됩니다: 30 = 원음, 한 칸에 2 dB, 0 = 무음. 기본값 15는 -30 dB라 PC에서는 작게 들리니 기기 볼륨을 올리세요.

**속도**: 부팅 구간은 실제 시간으로 약 46초 걸립니다(Unicorn 약 8 MIPS). 부팅 뒤 메뉴 화면은 실시간보다 빠르지만,
음악 재생 중에는 실제 속도의 약 45%입니다(MP3 디코딩 때문). 실험은 스냅샷에서 이어 하면 몇 초면 됩니다.

## 준비물 (개발·분석용 Python 도구)

여기부터는 초기 분석에 쓴 Python 도구의 설명입니다. 평소에 쓰기만 한다면 [MANUAL.md](MANUAL.md)로 충분합니다.

- Windows, Python 3.12
- Python 패키지:
  ```powershell
  python -m pip install unicorn capstone keystone-engine pillow numpy sounddevice
  ```
  (`sounddevice`는 실시간 창의 소리용입니다. 없어도 소리만 빠지고 동작합니다.)
- 업데이트 파일 `YP-U5.ROM` (1.57 KR)과 기기에서 USB로 복사한 사용자 데이터 폴더

폴더 구성 (저장소는 `emu/`):

```
U5/
├─ YP-U5.ROM          업데이트 파일 (저장소에 없음)
├─ U5Data/            기기 USB 모드에서 복사한 데이터 (저장소에 없음)
└─ emu/               ← 이 저장소
   ├─ tools/          에뮬레이터와 도구
   ├─ NOTES.md        분석 기록
   ├─ decrypted_157/  복호화한 펌웨어 섹션 (생성됨, 저장소에 없음)
   ├─ data/           VHD, 시스템/숨김 드라이브, 스냅샷 (생성됨, 저장소에 없음)
   └─ screens/        캡처한 화면 (생성됨, 저장소에 없음)
```

## 처음 설정

아래 명령은 모두 `emu\tools` 폴더에서 실행합니다.

**1. 펌웨어 복호화**: `decrypted_157\`에 섹션별 파일(`sec0_____.bin`, `sec2_play.bin` 등)이 생깁니다.

```powershell
.\sb_unpack.ps1 -Path ..\..\YP-U5.ROM -OutDir ..\decrypted_157
```

**2. 데이터 드라이브(VHD) 만들기**: 사용자 데이터를 4GB FAT32 VHD로 만들고, 루트에 업데이트 파일을 함께 넣습니다.
VHD는 Windows에서 더블클릭해 드라이브로 열 수 있습니다. 에뮬레이터를 켜기 전에는 꼭 꺼내 주세요.

```powershell
python -I make_vhd.py ..\..\U5Data ..\data\u5data.vhd 4 --add ..\..\YP-U5.ROM
```

```powershell
python -I verify_vhd.py ..\data\u5data.vhd ..\..\U5Data
```

**3. 펌웨어 설치 (Live Update)**: 실기처럼 부트 매니저가 VHD 루트의 `YP-U5.ROM`을 찾아 인증하고,
시스템 드라이브(`data\sys_50.bin` 등)에 설치한 뒤 ROM 파일을 지웁니다.
로그에 `Firmware updated successfully.`가 나오면 됩니다.

```powershell
python -I -u u5machine.py ..\decrypted_157\sec0_____.bin run 4000000000
```

**4. 첫 부팅과 음악 DB 만들기**: 플레이어를 저장되는 모드로 가상 30초 정도 한 번 돌려,
펌웨어가 숨김 드라이브 e:(`data\hidden_0C.bin`)를 포맷하고 음악 DB를 만들게 합니다
(`u5machine.py`는 기본이 저장 모드). 화면은 `screens\`에 저장됩니다.

```powershell
python -I -u u5machine.py ..\decrypted_157\sec2_play.bin run 3000000000
```

## 실행: 버튼 누르고 화면 보기

`u5player.py`는 부팅해서 스냅샷을 만들거나, 스냅샷에서 이어서 버튼을 누르고 화면을 저장합니다.
기본은 휘발 모드라 드라이브에 아무것도 쓰지 않으므로, 같은 스냅샷에서 몇 번이든 다시 시작할 수 있습니다.

```powershell
python -I -u u5player.py boot ..\data\menu.snap
```

```powershell
python -I -u u5player.py press ..\data\menu.snap ok wait:1500 down down ok
```

- 결과 화면은 `screens\run\`에 `start.png`, `01_ok.png`, … 로 저장됩니다. DAC로 나간 소리가 있으면 같은 곳에
  `audio.wav`(곡의 샘플레이트, 예: 48 kHz 스테레오)도 저장됩니다.
- 키 이름: `up` `down` `left` `right` `ok` `back` `more`(…/녹음, 미확인). 숫자 0~6(사다리 단계)도 됩니다.
- `ok*500`: 500ms 동안 누름(기본 150ms, 짧게 누름). 약 0.4초 넘게 누르면 길게 누름으로, 이후 자동 반복됩니다.
  `wait:1000`: 1초 기다림.
- 끝난 상태를 새 스냅샷으로 저장하려면 `U5_SAVE`를 지정합니다. 예: 첫 실행 설정(캐릭터 → 이름 → AUI 안내)을
  지나 재생 화면에서 저장(AUI 안내는 OK를 두 번 눌러야 닫힙니다):
  ```powershell
  $env:U5_SAVE='..\data\nowplaying.snap'; python -I -u u5player.py press ..\data\menu.snap wait:500 ok wait:2500 ok wait:9000 ok wait:1000 ok wait:8000; Remove-Item Env:U5_SAVE
  ```
- 재생 화면 스냅샷에서는 `ok`로 재생/일시정지, `up`/`down`으로 볼륨, `back`으로 곡 목록입니다.
- 여러 장을 한 장으로 모아 보기: `python -I sheet.py ..\screens\run` → `screens\run\sheet.png`

## 평소에 쓰기: `u5app.py`

C 코어를 빌드한 뒤(아래 `build.bat`) 실행합니다. 스냅샷은 필요 없습니다.

```powershell
python -I u5app.py
```

- 키: 방향키, Enter/Space = OK, Esc/Backspace = 뒤로, M/Tab = `…`(길게 = 녹음, 녹음 중 길게 = 저장), **P = 전원**(짧게 = 잠금, 3초 = 끄기, 꺼진 상태에서 짧게 = 켜기)
- 창 제목과 버튼 아래에 곡명, 재생 시간, 전체 시간, 남은 시간이 나옵니다(`core/u5track.c`).
- **음악 폴더**: `File > Music folder...` 또는 `--music 폴더`로 PC 폴더를 기기의 드라이브로 씁니다(VHD 불필요). 폴더에는 `Music`, `Playlists`, `Recorded Files` 등이 들어갑니다. 곡을 넣거나 빼면 기기를 껐다 켤 때(또는 앱을 다시 켤 때 자동으로) 목록이 갱신됩니다. 녹음 파일은 폴더에 바로 생기고, 기기에서 지운 파일은 `profile\trash`로 옮겨집니다. `--music vhd`로 되돌립니다.
- 상태는 `profile\` 폴더에 저장됩니다(`--profile 폴더`로 변경, `--quiet`로 로그 끄기). 원본 드라이브 파일은 바꾸지 않습니다.

## 직접 조작해 보기: 실시간 창 (`u5gui.py`)

OLED 화면, 버튼, 소리가 있는 창입니다. 기본은 **C 코어**(`core/`)로 실행하고, 실시간 속도(100%)에 코어 하나의 30% 정도만 씁니다.

```powershell
cd core; .\build.bat; cd ..\tools           # C 코어 빌드 (처음 한 번, Visual Studio 필요)
python -I ..\core\test\boot_c.py 7 --save ..\data\c_player.csnap ok ok ok ok ok wait:3000 ok wait:3000   # 재생 화면 스냅샷 만들기
python -I u5gui.py                          # C 코어: gui_save.csnap(F5로 저장한 것) 또는 c_player.csnap, 없으면 펌웨어부터 부팅
python -I u5gui.py ..\data\other.csnap      # 다른 C 스냅샷으로 시작
python -I u5gui.py --py                     # 예전 Python+Unicorn 에뮬레이터 (..\data\nowplaying.snap, 음악 재생 중 약 45% 속도)
```

- 키: 방향키 = 위/아래/왼/오, Enter 또는 Space = OK, Esc 또는 Backspace = 뒤로, M 또는 Tab = …/녹음, P = 전원,
  F5 = 스냅샷 저장(C 코어는 `data\gui_save.csnap`, `--py`는 `data\gui_save.snap`). 키를 누르고 있으면 버튼을 누르고 있는 것이라 길게 누르기도 됩니다.
  창의 버튼은 마우스로도 같은 방식으로 눌립니다.
- 아래 줄에 가상 시간, **속도**(가상 1초 / 실제 1초), 오디오 샘플레이트가 나옵니다. 100%보다 낮으면 에뮬레이터가 실제 기기보다 느린 것입니다.
- C 스냅샷(`.csnap`)과 Python 스냅샷(`.snap`)은 서로 호환되지 않습니다.
- 소리는 `sounddevice`로 냅니다(`python -m pip install sounddevice`). 슬라이더는 PC 쪽 음량이고, 드라이브는 휘발 모드라
  디스크에 아무것도 쓰지 않습니다.
## 환경 변수

| 변수 | 뜻 |
|---|---|
| `U5_VOLATILE` | `1`(u5player 기본): 드라이브 쓰기를 메모리에만. `0`: 파일에 저장 |
| `U5_SAVE` | `press`가 끝난 상태를 이 경로에 스냅샷으로 저장 |
| `U5_RUN_DIR` | `press` 결과 화면을 저장할 폴더 (기본 `screens\run`) |
| `U5_CHIPID` | 칩 ID 레지스터 값 (16진수, 기본 `37700000`). 진단용 |
| `U5_ROM_PY` | `1`이면 ROM 함수를 네이티브 ARM 대신 Python으로 처리. 진단용 |
| `U5_DATA` | `u5machine.py`가 쓸 데이터 VHD 경로 |

## 주요 파일

| 파일 | 내용 |
|---|---|
| `tools/u5machine.py` | 머신 코어: 메모리 맵, 예외/IRQ, 가상 시간, 주변장치 모델(ICOLL, TIMROT, APBH DMA, GPMI/NAND, ECC8, LCDIF, DIGCTL, POWER, RTC, PWM, DCP, LRADC …) |
| `tools/storage.py` | 펌웨어의 논리 드라이브 계층을 가로채 VHD·시스템/숨김 드라이브 파일로 연결 |
| `tools/rom.py` | 칩 내장 ROM 함수 대체 (memcpy/나눗셈 등은 keystone으로 만든 네이티브 ARM 코드) |
| `tools/panel.py` | OLED 데이터 → 128×64 이미지, 프레임 기록 |
| `tools/snapshot.py` | 머신 전체 상태 저장/복원 |
| `tools/u5player.py` | 부팅·버튼 입력·화면 저장 CLI |
| `tools/u5gui.py` | 실시간 창: 화면 + 버튼(키보드/마우스) + 소리 |
| `tools/make_firmware.py` | `YP-U5.ROM` 하나로 `u5firmware.zip` 만들기 |
| `tools/sb_unpack.ps1` | SB2 펌웨어 복호화와 섹션 추출 |
| `tools/make_vhd.py`, `verify_vhd.py`, `format_fat.py` | FAT32 VHD 만들기·검증, 숨김 드라이브 포맷 |
| `tools/test_rom_native.py` | 네이티브 ROM 함수를 Python 기준값과 무작위 대조 |
| `tools/phase1_*.py`, `u5emu.py`, `probe_*.py` 등 | 초기 분석용 스크립트 (기록용) |

## 알게 된 것 (요약)

- 펌웨어 파일은 SB2 형식이고 키가 0이라 복호화가 가능합니다. RTOS는 ThreadX입니다.
- 실기에서처럼 VHD 루트에 `YP-U5.ROM`을 두면 펌웨어 자신이 업데이트를 설치합니다.
- 음장효과(DNSe)는 하드웨어가 아니라 ARM 소프트웨어입니다(고정소수점 필터).
  그래서 오디오 출력만 모델링하면 그대로 동작할 것으로 봅니다.
