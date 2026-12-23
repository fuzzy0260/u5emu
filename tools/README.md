# 개발·분석용 도구

평소에 쓰기만 한다면 필요 없습니다. 설치는 [MANUAL.md](../MANUAL.md), 사용은 [Windows](../win/README.md)와 [안드로이드](../android/README.md) 설명을 보세요.

## 펌웨어 준비

| 도구 | 내용 |
|---|---|
| `make_firmware.py` | `YP-U5.ROM` 하나로 `data\u5firmware.zip` 만들기. **새로 설치할 때는 이것만 씁니다** |
| `make_phone_zip.py` | `u5app.py`에서 쓰던 기기 설정까지 담아 `u5firmware.zip` 만들기 |
| `sb_unpack.ps1` | 펌웨어 복호화와 섹션 추출 (분석용) |

`make_firmware.py`는 Python만 있으면 됩니다.

## Python 도구 준비

아래 도구는 Python 3.12와 다음 패키지, 그리고 "분석용 데이터 만들기"의 파일이 필요합니다.

```powershell
python -m pip install unicorn capstone keystone-engine pillow numpy sounddevice
```

`sounddevice`가 없으면 소리만 나지 않습니다.

폴더 구성:

```
U5/
├─ YP-U5.ROM          업데이트 파일
├─ U5Data/            기기에서 USB로 복사한 데이터
└─ emu/               ← 이 저장소
   ├─ decrypted_157/  복호화한 펌웨어
   ├─ data/           드라이브 이미지, 스냅샷, u5firmware.zip
   ├─ profile/        u5app.py의 설정
   └─ screens/        저장한 화면
```

이 파일과 폴더들은 저장소에 들어 있지 않습니다.

## C 코어로 실행하는 창

먼저 C 코어를 DLL로 빌드합니다(Visual Studio 필요). 이 뒤의 명령은 모두 `tools` 폴더에서 실행합니다.

```powershell
..\core\build.bat
```

두 창 모두 화면 자동 꺼짐은 표시하지 않고 마지막 그림을 그대로 보여 줍니다.

### `u5app.py`

`u5emu.exe`를 만들기 전에 쓰던 프로그램입니다. 전원 켜기부터 끄기까지 되고, 펌웨어 기록이 콘솔에 나옵니다.

```powershell
python -I u5app.py
```

- 키: 방향키, Enter/Space = OK, Esc/Backspace = 뒤로, M/Tab = `…/녹음`, P = 전원(꺼진 상태에서는 짧게 눌러도 켜짐)
- `--music 폴더`: PC 폴더를 기기의 드라이브로 사용. `--music vhd`로 되돌립니다. 창 메뉴의 `File > Music folder...`와 같습니다.
- `--profile 폴더`: 설정을 저장할 곳(기본 `profile\`). 기기에서 지운 파일은 그 안의 `trash`로 옮겨집니다.
- `--quiet`: 콘솔 기록 끄기

### `u5gui.py`

스냅샷에서 시작하는 실험용 창입니다. 드라이브에는 아무것도 쓰지 않습니다.

```powershell
python -I u5gui.py
```

- 시작할 스냅샷을 인자로 줄 수 있습니다. 없으면 `data\gui_save.csnap`, `data\c_player.csnap` 순서로 찾고, 둘 다 없으면 펌웨어부터 부팅합니다.
- F5 = 스냅샷 저장. 나머지 키는 `u5app.py`와 같습니다.
- `--py`: 초기 Python+Unicorn 에뮬레이터로 실행합니다. 음악 재생은 실제 속도의 45% 정도입니다.
- C 스냅샷(`.csnap`)과 Python 스냅샷(`.snap`)은 서로 호환되지 않습니다.

### `core\test`

| 도구 | 내용 |
|---|---|
| `boot_c.py` | 창 없이 부팅하고 버튼을 눌러 화면과 소리를 저장 |
| `cpu_fuzz.py` | 명령어를 무작위로 실행해 C 코어와 Unicorn의 결과를 비교 |

```powershell
python -I ..\core\test\boot_c.py 7 --save ..\data\c_player.csnap ok ok ok ok ok wait:3000 ok wait:3000
```

## 분석용 데이터 만들기

실기의 업데이트 과정을 그대로 재현하는 방법입니다. 분석용 Python 도구만 이 파일들이 필요합니다.

**1. 펌웨어 복호화** → `decrypted_157\`

```powershell
.\sb_unpack.ps1 -Path ..\..\YP-U5.ROM -OutDir ..\decrypted_157
```

**2. 데이터 드라이브(VHD) 만들기와 검사**: 사용자 데이터를 4 GB FAT32 VHD로 만들고 루트에 업데이트 파일을 넣습니다. Windows에서 VHD를 열었다면 에뮬레이터를 켜기 전에 꼭 꺼내세요.

```powershell
python -I make_vhd.py ..\..\U5Data ..\data\u5data.vhd 4 --add ..\..\YP-U5.ROM
```

```powershell
python -I verify_vhd.py ..\data\u5data.vhd ..\..\U5Data
```

**3. 펌웨어 설치**: 부트 매니저가 VHD의 `YP-U5.ROM`을 시스템 드라이브(`data\sys_50.bin` 등)에 설치하고 지웁니다. `Firmware updated successfully.`가 나오면 됩니다.

```powershell
python -I -u u5machine.py ..\decrypted_157\sec0_____.bin run 4000000000
```

**4. 첫 부팅**: 펌웨어가 숨김 드라이브(`data\hidden_0C.bin`)를 포맷하고 음악 목록을 만듭니다.

```powershell
python -I -u u5machine.py ..\decrypted_157\sec2_play.bin run 3000000000
```

## Python+Unicorn 에뮬레이터 (`u5player.py`)

초기에 펌웨어를 분석할 때 쓴 에뮬레이터입니다. 부팅해서 스냅샷을 만들고, 스냅샷에서 이어서 버튼을 누르며 화면을 저장합니다. 드라이브에는 아무것도 쓰지 않습니다.

```powershell
python -I -u u5player.py boot ..\data\menu.snap
```

```powershell
python -I -u u5player.py press ..\data\menu.snap ok wait:1500 down down ok
```

- 화면은 `screens\run\`에 `start.png`, `01_ok.png`처럼 저장되고, 소리가 났으면 `audio.wav`도 저장됩니다. `python -I sheet.py ..\screens\run`으로 한 장에 모읍니다.
- 키: `up` `down` `left` `right` `ok` `back`. `ok*500`은 0.5초 누르기, `wait:1000`은 1초 기다리기입니다. 전원과 `…/녹음` 버튼은 C 코어에서만 됩니다.
- 샘플레이트 변환기는 우회하므로 소리는 C 코어 쪽이 정확합니다.

| 환경 변수 | 뜻 |
|---|---|
| `U5_SAVE` | `press`가 끝난 상태를 이 경로에 스냅샷으로 저장 |
| `U5_RUN_DIR` | 화면을 저장할 폴더 (기본 `screens\run`) |
| `U5_VOLATILE` | `1`(`u5player.py` 기본): 드라이브 쓰기를 메모리에만. `0`: 파일에 저장 |
| `U5_DATA` | `u5machine.py`가 쓸 데이터 VHD |
| `U5_CHIPID` | 칩 ID 값 (16진수, 기본 `37700000`). 진단용 |
| `U5_ROM_PY` | `1`이면 ROM 함수를 Python으로 처리. 진단용 |

## 파일 목록

| 파일 | 내용 |
|---|---|
| `u5machine.py` | Python 머신: 메모리, 인터럽트, 가상 시간, 주변장치 |
| `storage.py` | 펌웨어의 드라이브 계층을 이미지 파일로 연결 |
| `rom.py`, `gen_rom.py` | 칩 내장 ROM 함수 대체, C 코어용 `rom_img.h` 만들기 |
| `panel.py`, `snapshot.py`, `sheet.py` | 화면 데이터 해석, 스냅샷, 화면 모아 보기 |
| `make_vhd.py`, `verify_vhd.py`, `format_fat.py` | VHD 만들기와 검사, 숨김 드라이브 포맷 |
| `test_rom_native.py` | ROM 함수를 Python 기준값과 대조 |
| `u5emu.py`, `phase1_*.py`, `probe_*.py`, `keytest*.py`, `abtest.py`, `peek_dma.py`, `sbfw_analyze.py`, `disasm_at.py`, `parse_boot.ps1` | 초기 분석용 스크립트 (기록용) |
