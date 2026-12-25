# Samsung YP-U5 칩 레벨 에뮬레이터 — 작업 노트

목표: 배터리 수명이 다한 Samsung YP-U5 MP3 플레이어를 칩 레벨로 에뮬레이션하여 소장.

## 기기 / 펌웨어 확정 사실
- 기기: **Samsung YP-U5** (스틱형 MP3, 2010년경), 펌웨어 **1.57 최종판(.ROM)** / 덤프 당시 기기는 1.52 KR.
- SoC: **SigmaTel/Freescale STMP3770** (ARM926EJ-S, ARMv5TE). i.MX23(STMP3780)의 사촌 — 페리페럴 맵 상당 부분 공유.
- NAND 물리 덤프는 없음(분해 곤란). → 칩 에뮬에는 펌웨어 코드(.sb/.ROM)와 데이터 파티션(U5Data)으로 충분. BCB/NAND 레이아웃은 합성 예정.

## 입력 파일 (E:\00_WORKS\AI\U5\)
- `YP-U5.ROM` (10,876,240 B) — NAND 파티션 덤프본, 1.57. SB2 이미지 뒤 패딩.
- `firmware.sb` (10,876,240 B) — 업데이터용 메인 펌웨어 페이로드(동일 크기, 내용 다름).
- `updater.sb` (152,304 B) — 소형 복구 업데이터(1 섹션).
- `U5_updater(MSC).exe` — MSC 모드 PC 업데이터.
- `U5Data\` — USB 모드에서 가져온 실제 사용자 데이터(음악/녹음/재생목록/System DRM).

## SB2 부트이미지 포맷 (해독 완료)
- 포맷: SigmaTel **SB 2.0 (BootImage 1.1)**. 헤더 0x14 "STMP", 0x34 "sgtl", 헤더 SHA-1 범위 [0x14..0x60) 검증 통과.
- 암호화: **AES-128-CBC, 글로벌 키 = 전부 0 (제로키)**. 세 파일 모두 제로키.
  - 키딕셔너리 CBC-MAC(헤더+섹션테이블, IV=0)로 키 검증.
  - DEK(세션키) = AES-CBC-decrypt(제로키, IV=헤더 SHA-1 16B, 암호화된 DEK 1블록).
  - **복구된 DEK**: firmware.sb=`64B664FF02697A8AD529417FF9C6E412`,
    YP-U5.ROM=`61AC865C00A63DB81BDBC4CA2B9E34C3`, updater.sb=`B715677512F8B34A160F911C47CC3A26`.
  - 섹션 본문: DEK로 AES-CBC, IV는 섹션마다 글로벌 IV(헤더 SHA-1 16B)로 리셋. TAG는 1블록 단독 복호화.
- 명령: 16B 블록. opcode 1=TAG 2=LOAD 3=FILL 4=JUMP 5=CALL 6=MODE 0=NOP. 체크섬 = (90 + byte[1..15]) & 0xFF.

## firmware.sb 섹션 구조 (6 섹션)
| # | 이름 | 로드/성격 | 비고 |
|---|---|---|---|
| 0 | (무명) | 부트, 암호화 | 초기화 스텁→CALL 0x130, 0xEC → 메인 로드 → **JUMP 0x1A70** |
| 1 | host | 부트, 암호화 | USB MSC 복구모드, 0xEA000 로드 → JUMP 0xEAAB4 |
| 2 | play | 부트, 암호화 | 메인 플레이어 앱, 0x1000 & 0xEA000 로드 |
| 3 | hvmi(imvh) | cleartext | Thumb 코드 오버레이(F0 B5 PUSH) 777KB |
| 4 | pvmi(imvp) | cleartext | Thumb 코드 오버레이 1.14MB (hvmi와 선두 동일) |
| 5 | rsrc | cleartext | "RSRC" 매직 리소스 컨테이너 7.6MB (UI그래픽/폰트) |

- 코드: ARM→Thumb 인터워킹(ADD r12,pc,#1 / BX r12) 후 Thumb. 엔트리 0x1A78부터 표준 C 런타임 시작(SP 설정→bl main→b .).

## 페리페럴 맵 (sec0 리터럴/데이터 스캔, 0x8000_0000대, 접근 횟수순)
i.MX23 기준 추정 역할. STMP3770은 일부 다를 수 있음 — 추후 레퍼런스로 확정.
- 0x80044000 x66 CLKCTRL/전원?  · 0x80018000 x48 PINCTRL · 0x80040000 x47 APBX/CLK
- 0x80050000 x18 AUDIOOUT(DAC)? · 0x80028000 x17 DCP · 0x8000C000 x17 GPMI(NAND)
- 0x8005C000 x15 RTC/AUDIOIN? · 0x8001C000 x13 DIGCTL · 0x80030000 x13 LCDIF(OLED)
- 0x80000000 x10 ICOLL · 0x80070000 x10 UART · 0x80068000 x8 TIMROT? · 0x80080000 USB?
- DRAM/EMI 창: 0x4000_0000대 (코드/데이터 다수 — 실행 영역)

## 로드맵
- [x] Phase 0: 펌웨어 해부 — 복호화, 코드추출, 엔트리/로드맵, SoC·페리페럴 확정. **완료**
- [~] Phase 1: Unicorn 기반 CPU+메모리 하네스. **진행 중 (반복 1 완료)**

### Phase 1 로그 (tools\phase1_boot.py, phase1_probe.py)
- **진입 모드 확정**: SB `JUMP 0x1A70`은 **ARM 모드** 진입. 0x1A70 = `add r8,pc,#1; bx r8` (ARM→Thumb 베니어) → 실제 crt0는 Thumb `0x1A78` (`mov sp` → `bl main 0x1B05C` → `b .`). CALL 0x130(arg0)·0xEC(arg1)도 ARM, DRAM/클럭 초기화 스텁.
- **메모리맵**: RAM 0x0(4MB) + DRAM 0x40000000(32MB) + MMIO 0x80000000(1MB, RAM백킹+훅) + HIVEC 0xFFFF0000. CPU=ARM926. SP는 DRAM 상단 임시.
- **결과**: ARM 진입 시 **34K 명령 실행** 성공. crt0 bss클리어(stm 루프), **ICOLL(0x80000000) 인터럽트 컨트롤러 초기화 x327**, 타이머(0x80068000) x65 관측. ARM/Thumb blx 인터워킹·`mrs/msr cpsr` 크리티컬섹션 정상.
- **멈춤**: `PC 0x6C04`에서 데이터어보트(intno4), 0x80024000 페리페럴 str. 격리 테스트상 해당 str 자체는 정상 → 원인은 **스텁(0x130/0xEC) 건너뛰어 CP15/MMU·TTB·HW 미초기화**로 수렴.
- **MMIO 관측 블록**: 0x80000000 ICOLL, 0x8001C000 DIGCTL, 0x80068000 TIMROT?, 0x800C0000대. (0x80024000 = 어보트, 미도달)

### Phase 1 반복 2 (tools\phase1_replay.py) — **부팅 성공, idle 도달**
- 충실한 SB 재현: LOAD 증분 적용 + CALL 스텁 실행 + JUMP. CALL 0x130(ARM)=전원/클럭/핀 초기화 → **RETURN 성공**. CALL 0xEC(arg1)=DRAM 캘리브레이션, 폴링 주입으로 깨짐(에뮬에선 DRAM이 flat RAM이라 불필요 → 스킵 가능).
- **MMU 확정**: crt0가 CP15로 TTBR=0x800C0000, DACR=1, SCTLR=0x5127F(MMU+D$+I$ ON) 설정. 거대한 stm 루프(0x22EA0/0x2304C)가 페이지 테이블 구축이었음. 0x6C04 어보트 = MMU 변환 폴트.
- **해법**: SCTLR 쓰기를 가로채 MMU 비트(M) 끔 → identity 매핑. 페이지테이블 에뮬 불필요(브링업 표준 기법).
- **결과**: JUMP 0x1A70이 **633,496 명령** 실행 후 `PC 0x20708: mcr p15,0,r0,c7,c0,4 = WFI`에서 정지. 즉 **MMU·ICOLL·타이머·RTOS·태스크 생성 완료 → 타이머 인터럽트 대기(스케줄러 idle)**. 인터럽트 없어 Unicorn이 WFI에서 halt.
- **블록 재확정**: 0x80044000=HW_POWER, 0x80050000=HW_CLKCTRL, 0x8005C000=HW_DRAM/EMI(추정), 0x80000000=ICOLL, 0x80068000=TIMROT, 0x800C0000=페이지테이블(RAM). 0x80024000=모듈 소프트리셋 대상(MMU off로 통과).

### Phase 2 진행 (tools\phase1_replay.py 확장, disasm_at.py) — 인터럽트 경로 완전 매핑
- **부팅 후 상태**: CPSR=0x60000113 (SVC 모드, I=0 IRQ 활성, ARM). 벡터는 **저주소 0x0**(V비트 clear). 0x0에 정상 ARM 벡터테이블: reset=`B 0x20`, 나머지 `ldr pc,[pc,#0x24]`. IRQ핸들러=`[0x44]`=0x23B24.
- **페이지테이블(0x800C0000)**: 0x80000000/0x40000000 L1 unmapped → MMU-on이면 페리페럴 어보트. **MMU-off(identity) 유지가 정답.**
- **idle 루프 0x206F8**: WFI(0x20708) → 깨어남 → 플래그체크 → 할일없으면 0xFFFF busy-delay(관측된 196K 스핀) → 반복. 타이머 이벤트 대기.
- **IRQ 경로**: 벡터0x18 → 0x23B24(`b 0x221E4`) → 디스패처 0x221E4(IRQ마스크, 네스팅카운터, spsr/lr-4 저장) → `blx 0x23AAC`.
- **C IRQ 핸들러 0x23AAC(Thumb) = ICOLL 계약**:
  - `r6=0x80000000; r3=*(r6)` → **HW_ICOLL_VECTOR 읽기**, `r5=r3>>2` = **IRQ 번호**.
  - ISR 테이블[irqnum]{fn,arg} 인덱싱 → `blx r5`(등록 ISR 호출) → ACK 레지스터 쓰기.
- **타이머 인터럽트 주입 설계** (다음 구현): ①WFI/idle 시점에 ARM IRQ 예외 진입(SPSR=CPSR, LR_irq=PC+4, mode=IRQ, I=1, T=0, PC=0x18) ②핸들러의 0x80000000 읽기에 `timer_irq<<2` 반환 ③ISR 실행(RTOS 틱) ④ACK 흡수. 타이머 IRQ 번호는 ISR 테이블(0x23ABC의 [pc,#0x58] 베이스, 엔트리 8바이트)에서 non-null ISR 찾아 식별.

### Phase 2 진행2 (tools\u5emu.py) — 타이머 인터럽트 주입 성공
- **u5emu.py**: U5 클래스. boot_to_idle()=CALL 0x130 실행 + 0xEC 스킵 + JUMP→WFI(0x20708) 정지. MMU off 유지.
- **ISR 테이블**: base L=0x35D38, 엔트리 L+0x40+irq*8={fn,arg}, ctl바이트 L+irq. ICOLL ACK=0x80000010, 네스팅카운터=0x2F8A8. (테이블 유효범위 ~0-63; 64+ 는 쓰레기)
- **등록 인터럽트**: IRQ 28 (fn=0x237D9, ctl=0x30)이 유일한 저번호 등록 = **OS 틱 타이머**.
- **IRQ 주입 구현(_deliver)**: WFI 시점에 ARM IRQ 예외 진입(SPSR=CPSR, LR=PC+4, mode=IRQ|I=1|ARM, PC=0x18). ICOLL_VECTOR(0x80000000) 읽기에 irq<<2 반환.
- **결과**: IRQ28 주입 시 2021틱 서비스, **TIMROT(0x80068000) 매틱 접근 2020회** → IRQ28=타이머 확정. 스케줄러 틱 동작. 단 **LCDIF 미접근 — UI 태스크가 이벤트 대기로 블록**. 타이머만으론 UI 안 깨어남.

### Phase 2 진행3 — ThreadX 확정, NAND 장벽 도달 (중단 시점)
- RTOS = **ThreadX** (제어블록 ID 매직 'THRD'/'QUEU'/'SEMA'/'MUTE'로 메모리 스캔: `u5emu.py threads [insns]`).
- 부팅 직후 스레드: `DSR`(DSR 큐 대기), 무명(entry 0x1F5D1, 큐 무한대기), `System Timer Thread`(prio4), **`SDK OS INIT TASK`**(prio9, sleep 10틱).
- UI 스레드는 블록된 게 아니라 **아직 생성 전**. INIT TASK가 sleep→틱 주입으로 깨어나 NAND 스택 초기화 진행(뮤텍스 NAND_HAL_MUTEX/NAND_TS_MUTEX/Write Mutex/bm 생성) 후 **세마포어 'DMA Complete' 대기**.
- **IRQ 번호 = i.MX23과 동일**: 13=GPMI_DMA(fn 0x1EA7B), 21=ECC8(fn 0x1EACD), 28=TIMER0. 기본 핸들러 0x23B17.
- **APBH/GPMI 레지스터 배치 = i.MX23**: APBH ch n 레지스터 0x40+n*0x70 (CH4 NXTCMDAR=0x80004210, SEMA=0x80004240). CTRL1은 STMP식 [15:8]=IRQ_EN, [7:0]=완료상태 (CH4 → 0x1000/0x10). GPMI CTRL0/ECCCTRL/CTRL1/TIMING0 = i.MX23 오프셋.
- 첫 DMA 체인 @0x37FAC (i.MX23 디스크립터 포맷 그대로): WAIT_RDY → SENSE(실패 시 0x38010) → CLE 0xFF(**NAND RESET**) → WAIT_RDY → SENSE → IRQ+SEMA.
- 도구: `u5emu.py mmlog <insns> <blk,blk>`(MMIO 접근 로그), `u5emu.py trace`(WFI 직전 명령), scratchpad peek_dma.py(ISR 테이블+DMA 체인 덤프; emu\tools로 옮길 것).
- 사용자 데이터 1.84GB/262파일 → 기기 용량 최소 2GB급(NAND 칩 ID 미정).

### 다음 계획 (설계 완료, 미구현)
1. 새 머신 코어: 명령별 Python 훅 제거, `emu_start(count=N)` 구간 실행 + SCTLR·WFI 주소에만 훅 → 대폭 가속. 이벤트 힙으로 가상 시간.
2. 주변장치 모델(SET/CLR/TOG 별칭 처리): ICOLL(펜딩 큐, VECTOR=irq<<2), TIMROT(펌웨어 설정 주기로 IRQ28), APBH DMA 엔진(체인 실행, PIO워드→GPMI, SENSE 항상 ready, IRQ13), GPMI(STAT=0x80000020, DEBUG READY=0xF0000000), 가상 NAND 칩(RESET/READ ID/STATUS/READ/PROGRAM/ERASE), ECC8(IRQ21, PAYLOAD/AUX 버퍼).
3. NAND ID 선택(펌웨어 NAND 테이블 탐색) → 빈 NAND에서 펌웨어 반응 관찰 → 이후 NCB/LDLB/시스템 드라이브/FAT 데이터 드라이브 합성.

### Phase 3 진행1 — 새 머신 코어 + NAND/DMA 모델 (tools\u5machine.py)
- **u5machine.py**: 구간 실행(emu_start count) + 이벤트 힙 가상시간 + WFI 빨리감기. 초기 부팅만 명령별 훅(MMU off 가로채기), 첫 WFI 후 WFI/SCTLR 주소 훅만 남김 → **50M 명령 3.2초** (Phase 2 대비 ~15배).
  - `python -I u5machine.py <sec0> run <insns> [threads]`, `... trace <insns> <k> [show]`
- 모델: ICOLL(VECTOR=irq<<2 팝), TIMROT(IRQ28 매 100K 명령 — 펌웨어는 타이머를 직접 설정 안 함, ISR은 TIMCTRL0 CLR 0x8000만), APBH(SCT, CTRL0[23:16] RESET_CHANNEL 자동해제, SEMA→체인 동기 실행, 완료 시 CTRL1 상태+IRQ13), GPMI(PIO워드, CLE/ALE 자동증가, STAT=0x80000020, DEBUG=0xF0000000), ECC8(논리 모드: payload/aux 버퍼 직접 기록, 지워진 페이지=ALLONES, IRQ21), NandChip(RESET/READID/STATUS/READ/PROGRAM/ERASE, 희소 저장), DUART(PL011 캡처 — 아직 출력 없음), 나머지는 기존 폴백.
- **결과**: 펌웨어가 가상 NAND와 통신 성공 — RESET, READ ID(EC D5 14 B6 74 수용), ECC 읽기(페이지 0·0x40, 칼럼 0·2112 → 4K 페이지를 2112바이트 반쪽 두 개로 읽음). 세마포어 'GPMI:stall','GPMI:ack' 생성.
- **NAND ID 테이블**: sec0 파일 오프셋 0x29D40~0x2A320, 16바이트 항목 {maker,dev,0,0, fe+타이밍3, 6, 지오메트리 ptr 0x3B2xx~0x3B4xx}.
- **현재 장벽**: 빈 NAND → NCB 못 찾음 → 오류 경로에서 논리 드라이브 테이블 포인터 NULL인 채 정리 함수(0xC278 / 0xC004 → memset 0x50바이트) 호출 → **벡터 테이블(0x0~0x4F) 소거** → 다음 IRQ가 0x50의 `b .` 정지 스텁에 빠짐. (실기기는 NAND가 비어 있을 수 없어 검증 안 된 경로.)
- **부트 블록 시그니처** (sec0 0x3B184): NCB=STMP/NCB /RBIN, LDLB=STMP/LDLB/RBIL, DBBT=STMP/DBBT/RBID, BBRC=STMP/BBCR/RBIB. 생성 코드에서 fp1@+0x00, fp2@+0x2C, fp3@+0x80 (LDLB 기준). 탐색 코드 ~0x17758/0x178FE (블록 주소 [31:30]=칩, [29:28]=상태). 할당(포맷) 코드 ~0x12C00~0x1322E 존재 (NCB1/2, LDLB1/2, DBBT1/2 배치, 쓰기 0x12046, 좋은 블록 탐색 0x132C2). 디버그 printf 문자열 존재("zoneMap at block#%d").
- 도구: probe_hang.py(0x50 진입 추적), probe_vecwrite.py(벡터 영역 쓰기 감시), probe_boot_mmio.py, decrypted\sec0_flat.bin(LOAD 적용한 평면 이미지, 0x0~0x40000).

### 저장장치 방향 결정 필요 (2026-12-13)
- A) NAND 원형 합성: NCB/LDLB/DBBT + 시스템 드라이브(펌웨어 섹션) + 데이터 드라이브(매퍼/존맵/NSSM 메타데이터) 포맷 전부 RE. 가장 충실하나 가장 김.
- B) 펌웨어 자체 할당/포맷 코드를 HLE 호출로 실행해 NAND 생성. 정확성은 펌웨어가 보장, 호출 환경 구성 RE 필요.
- C) 하이브리드: CPU·인터럽트·DMA·디스플레이·오디오는 칩 레벨 유지, 저장장치만 논리 드라이브 계층(Drive Read/Write Sector)에서 HLE → 데이터 드라이브 = U5Data로 만든 호스트 FAT 이미지. 음악 추가·교체 쉬움.

### Phase 2 남은 작업: UI 태스크 깨우기 → 화면
- 디스플레이/UI 태스크가 무엇을 기다리는지 추적: TCB 상태, 블록된 세마포어/큐. 후보 트리거: 버튼(PINCTRL/LRADC IRQ), DMA완료(APBH/LCDIF IRQ), USB 상태, 또는 특정 HW 핸드셰이크 폴링값.
- 필요시 다른 IRQ 소스도 주입(등록 IRQ 외 ICOLL RAW/STAT 모델 확장). 'play'/'host'는 0x1000/0xEA000로 섹션0과 겹침 → 별개 부트이미지(play=플레이어, host=USB). 섹션0 자체에 LCDIF 코드 존재하므로 UI는 섹션0에 있음.
- UI 활성화되면 LCDIF 프레임버퍼 캡처 → pillow로 PNG 덤프 → OLED 화면 재현.
- **TIMROT(0x80068000) + ICOLL(0x80000000) 모델링**: 타이머 틱마다 ICOLL에 IRQ 올리고 Unicorn에 IRQ 주입 → WFI 깨어나 RTOS 스케줄러가 태스크(UI/디스플레이/오디오) 실행.
- **LCDIF(0x80030000) 프레임버퍼** 캡처 → OLED 화면 출력 재현.
- play 섹션(0x1000/0xEA000)·rsrc(UI 리소스) 연결, 키 입력(PINCTRL/LRADC) 주입.
- MMU off 단축은 유지하되, 캐시 유지관리(c7) WFI(c7,c0,4)는 no-op 처리.
- [ ] Phase 2: 주변장치 모델링 — LCDIF 프레임버퍼(OLED 출력), 키패드/터치, AUDIOOUT PCM 캡처,
      스토리지(U5Data를 FAT 파티션으로 + 합성 NAND/BCB).
- [ ] Phase 3: 통합/UI — 실제 삼성 UI 부팅, 메뉴 탐색, 보존된 음악 재생.

## 도구 (emu\tools\)
- `sb_unpack.ps1` — SB2 복호화+섹션 추출 (.NET AES). 사용: `sb_unpack.ps1 -Path <file.sb> -OutDir <dir>`
- `parse_boot.ps1` — 복호화된 부트 섹션 .bin의 명령 리스트 출력.
- `sbfw_analyze.py` — 부트섹션 파싱→플랫메모리→MMIO 스캔→엔트리 역어셈블(capstone/Thumb).
- Python: `C:\Users\yunsung hong\AppData\Local\Programs\Python\Python312\python.exe`
  libs: capstone 5.0.9, unicorn 2.1.4, keystone, pillow, numpy. (-I 플래그로 실행)

## Phase 3 진행2 (2026-12-13) — 드라이브 HLE + VHD + 1.57 Live Update

**펌웨어 파일 정체 (복호화 후 문자열로 확인)**
- `firmware.sb` = **VER 1.10 KR** (옛 버전), `YP-U5.ROM` = **VER 1.57 KR** (최종판). 둘 다 국내판.
- 기기에 깔려 있던 것: U5Data/System/SYSTEM.VER = **VER 1.52 KR**.
- 이제부터 1.57 사용: `emu/decrypted_157/` (sec0~5 + sec0_flat.bin).

**저장장치 = 드라이브 계층 HLE (`tools/storage.py`)**
- MediaInit 래퍼에 훅 → g_MediaTable/g_DriveTable의 API 포인터를 Thumb `bx lr` 스텁(0x3F0000)으로 교체, Python이 처리.
- 테이블 주소는 버전마다 다름 → `locate()`가 패턴으로 찾음 (1.10: drives 0x2F530 / 1.57: drives 0x30530, media 0x30458, objs 0x33A08, MediaInit 0x10FA4).
- 슬롯: 0=데이터 0x0A(VHD, 512B 섹터, FS 디바이스 0 = `a:`), 1=0x0B, 2=0x0C(숨김), 3/4/5=시스템 0x50/0x60/0x70(2048B).
- 시스템/숨김 드라이브는 `emu/data/sys_XX.bin`, `hidden_XX.bin`로 영속 저장 (처음엔 빈 파일).
- 펌웨어 로그 함수도 버전마다 이동 (1.10 0x84CC / 1.57 0x8D24) → 프롤로그 시그니처로 자동 탐색.

**데이터 VHD (`tools/make_vhd.py`, `tools/verify_vhd.py`)**
- `make_vhd.py <폴더> <out.vhd> [GiB] [label] [--add 파일]` → MBR+FAT32(32KB 클러스터)+고정 VHD 푸터. 한글 LFN 지원.
- `emu/data/u5data.vhd` 4GiB, 262파일 전부 SHA1 일치 검증. Windows에서 더블클릭 마운트 가능.

**업데이트 방식 = 실기와 동일** (사용자 제보: USB 루트에 rom 파일 → 자동 업데이트)
- 부트 매니저 문자열: `a:/YP-U5.rom`, `a:/firmware.sb`. VHD 루트에 YP-U5.ROM을 넣으면 Live Update App이 직접 시스템 드라이브에 설치.
- 진행: `>>>> Live Update App <<<<` → `Preflighting...` → `Authenticating...` (DCP로 ROM 검증하며 VHD에서 읽는 중).

**이번에 추가한 하드웨어 모델 (u5machine.py)**
- DIGCTL MICROSECONDS(0x8001C0C0): 가상시간 + 읽을 때마다 +1 (슬라이스 내부 busy-wait 해결).
- POWER(0x80044000): 읽기=쓴 값 (DC-DC 전압 램프 확인 루프), 0xB0=0, BATTMONITOR(0xD0) BATT_VAL=4000mV.
  → "Battery level safe to boot", 업데이트 배터리 조건(≥3550mV) 통과.
- PWM(0x80064000): CTRL[29:25]=채널 5개 present (os_seq 0x2988 실패 원인이었음).
- RTC(0x8005C000): STAT/ms/sec/persistent 0..5.
- DCP(0x80028000): i.MX23 work packet, AES-128 ECB/CBC, SHA-1(출력 바이트 역순), memcopy, IRQ 54.
- 1.57 IRQ: 28 timer, 45/46 ?, 53 DCP_VMI, 54 DCP (ISR 테이블 0x36D48, 인덱스 오프셋 7).
- go_fast()를 부팅 직후 적용 (정적 스캔으로 WFI/SCTLR 위치를 이미 앎), `-u` + 하트비트 출력.

**결과: 에뮬 안에서 실기와 똑같이 1.57 업데이트 성공**
- 로그: `Authenticating... [11285 ms]` → `Updating... [4080 ms]` → `Firmware updated successfully.` → `Powering off.`
- 시스템 드라이브 0x50/0x60/0x70 각각 5311섹터 기록, 내용 = YP-U5.ROM과 바이트 단위 일치 → **시스템 드라이브 형식 = .sb 파일 원본 그대로** 확정.
- 업데이트 뒤 VHD 루트의 YP-U5.ROM은 펌웨어가 지움(실기와 동일). 사용자 파일 262개는 SHA1 일치 유지.
- 다음: 재부팅 시나리오 — 부트 매니저가 시스템 드라이브(0x50)에서 플레이어 섹션(host/play)을 로드하게 하고, LCDIF 프레임버퍼 캡처.

## Phase 4 진행1 (2026-12-13) — 재부팅 → 플레이어(play) 섹션 부팅 시도  [사용량 한도로 중단]
- 섹션 0 = 항상 Live Update App (업데이트 파일 없으면 "No firmware object" → 전원 off). 부팅 섹션 선택은 칩 부트 ROM 몫 → 에뮬은 `sec2_play.bin`을 직접 부팅.
- play: CALL 0x1A4C(초기화 스텁, LCDIF 설정 249회 접근) → JUMP 0xEAAB4. 스토리지 레이아웃은 MediaInit 래퍼(+0x1C 리터럴)로 탐색: media 0x15D0, drives 0x16A8, objs 0x12968, MediaInit 0xEE430. 드라이브 API가 0x159470 등 VMI(가상메모리) 영역.
- **play는 부트 ROM 함수를 빌려 씀**: [0xFFFFFFF0] = ROM export 테이블. import 슬롯 0x1A63C..(15개), 베니어 0x1AB6C..(idx 15~51). → `tools/rom.py` RomHLE (가짜 ROM: 테이블 0xFFFF8000, Python 스텁 0xFFFF9000, ARM 코드 0xFFFFA000).
  추정: 17/18 memcpy/memmove, 19 memset, 20/22 udiv, 21 umod, 24 64bit mul, 45/47/48 SCTLR 비트 조작, 49 TTB 설정(+주변장치 0x800 섹션 identity 매핑 추가), 42~44 캐시(no-op). 28/29 미확인.
- play는 MMU 실사용(SCTLR=0x8009307F, 상위벡터 V=1, TTB=0x800C0000, DACR=1). u5machine: play/host는 keep_mmu_off=False, IRQ 진입은 vector_base()(V비트) 사용, 0x800C0000 블록은 plain RAM.
- **미해결 핵심**: Unicorn은 UC_HOOK_INTR가 있어도 데이터 어보트를 게스트 벡터로 넘기지 않음(FSR/FAR 미설정, 모드 그대로, 같은 명령 무한 재시도). 첫 폴트는 0x80000060(ICOLL) — L1에 주변장치 매핑이 없어서 → ROM #49에서 0x800 섹션 매핑 추가(방금 수정, 미검증).
- 다음: (1) 수정한 #49로 재실행 (2) VMI 페이지 폴트가 나면 intr 훅에서 어보트 진입을 직접 구현(모드 ABT, LR=PC+8, SPSR, FSR/FAR는 명령 디코드로 주소 계산, PC=벡터+0x10) (3) LCDIF 프레임버퍼 캡처.

## Phase 4 진행2 (2026-12-13) — 플레이어 부팅 완료, 음악 DB 생성 단계

**고친 것 (각각 실제 펌웨어 코드를 읽고 확인)**
- ROM export: #51 = 첫 0비트 찾기(비트맵 할당), #20/#22/#23 = ARM 런타임 나눗셈(**r0가 제수**, r1이 피제수 — 이전 구현은 반대였음), #21 나머지, #16 memcmp, #25 64비트 오른쪽 시프트, #27 double 곱셈.
  - 나눗셈 순서 버그 때문에 VDDD 전압 램프 루프((mV-800)/25)가 영원히 돌았음.
- POWER STS(0xB0): DC_OK(bit 9). CLKCTRL 모델(0x80040000): 0xD0 bit7 busy 해제 → `F011A007` 해결.
- I2C 모델(0x80058000): STAT[31] PRESENT. 전송은 즉시 끝나고 NAK. → `F010F004` 해결.
- **어보트 직접 전달**: Unicorn은 data/prefetch abort를 게스트 벡터로 안 넘김 → INTR 훅에서 멈추고 `_take_abort()`가 ABT 모드 진입(LR, SPSR, FSR/IFSR=0xF, FAR) 후 `vector_base()+0x10/0x0C`로 점프. FAR은 폴트 명령을 capstone으로 디코드해 계산.
  - 펌웨어 VMI 페이저는 FSR/IFSR 상태값 0xF(권한 폴트, 페이지)를 확인함.
- **가상주소 문제**: Unicorn `mem_read/mem_write`는 물리 주소. MMU가 켜진 플레이어에서 HLE가 쓰는 버퍼는 가상주소 → `va2pa()`(L1 섹션 / L2 coarse·fine, 64K/4K/1K 페이지) + `vread/vwrite` 추가, storage/rom/로그 출력 전부 이걸 쓰도록 변경.
- 저장장치 HLE 스텁 주소를 0x3F0000 → 0xFFFFB000(ROM 창, MMU에서도 identity)으로 이동.
- DriveGetInfo 0x11 = **SB 섹션 찾기**: 버퍼에 태그('pvmi', 'rsrc')를 넣으면 [tag, 길이, .sb 안 바이트 오프셋] 반환. hvmi/pvmi/rsrc는 SB에서 cleartext(flags=2)라 그대로 페이징됨.
  - DriveGetInfo 0x13: 의미 미상, 1 반환(플레이어가 ×8 해서 SetInfo로 다시 씀). DriveSetInfo는 0 반환.
  - 드라이브 객체 +0x30 = 소속 미디어 포인터(flush 경로가 읽음).
- **TLB 버그(중요)**: Unicorn 2.1.4는 ARM926의 단일 엔트리 TLB 무효화(c8,c5,1 / c8,c6,1)를 제대로 처리하지 않음 → VMI 페이저가 페이지를 내보낸 뒤에도 CPU가 옛 매핑으로 실행 → 엉뚱한 코드 실행. 로드 시 `mcr p15,0,Rt,c8,...` 위치를 정적 스캔해 훅을 걸고 `UC_CTL_TLB_FLUSH`로 전체 무효화.
- **숨김 드라이브 0x0B(e:)**: 펌웨어는 이 드라이브가 공장에서 포맷돼 있다고 가정하고 스스로 포맷하지 않음 → 음악 DB 열기(0x1C26BC)가 -1. 펌웨어가 0x0C를 직접 포맷할 때 쓴 형식(MBR + LBA1부터 파티션, MSWIN4.1, FAT 2개, 루트 512)을 그대로 따라 하는 `tools/format_fat.py` 추가 → 0x0B는 FAT16(spc 4, 16343 클러스터). 비어 있으면 자동 포맷.

**현재 부팅 로그 흐름**
- STMP0 REV-TA1 → VMI pvmi/rsrc 찾기 → FWK_BATT 배터리 OK → 모든 드라이브 초기화
- drive 2(0x0C) Checkdisk 실패 → 펌웨어가 직접 FAT12로 포맷. "Device certificate is improper"(DRM 인증서 없음, 계속 진행)
- drive 0(VHD) Checkdisk 성공 → 설정 파일 리셋 → 음악 DB 생성(VHD 읽기 수천 회, e: 쓰기 수천 회)
- 주의: 펌웨어가 VHD에도 씀(Checkdisk/설정). 원본 U5Data 폴더는 건드리지 않음.

**아직 안 된 것**: 화면. LCDIF는 초기화 쓰기(73~82회)만 있고, LCDIF용 APBH DMA 채널은 모델링 안 됨. DB 생성이 끝난 뒤 UI가 어떻게 그리는지 볼 차례.

## Phase 4 진행3 (2026-12-13) — 첫 화면 출력

**결과: 실제 펌웨어가 그린 화면을 캡처** (`emu/screens/`, frame_000 = "U5" 부팅 로고, 이후 "Popcon Character" 메뉴 애니메이션)

**OLED 형식 (panel.py decode)**
- 4비트 그레이 컨트롤러(SSD1325 계열 명령). remap `A0 54` = 세로 주소 증가 → 4096바이트 = 32열 × 128행, 열 단위로 채움, 바이트당 2픽셀(하위 니블 먼저).
- 유리가 회전 장착: 화면 128×64, 화면 x = 컨트롤러 행, 화면 y = 컨트롤러 픽셀 열.
- Recorder가 4096바이트 프레임마다 변화분만 `frames`에 저장, `save(folder)`가 PNG + screen.gif 출력.

**LCDIF/APBH ch0**: ch0 PIO → LCDIF CTRL, DMA_READ 데이터 → panel; 완료 시 IRQ 45. LCDIF CTRL [15:0] COUNT, [16] RUN, [18] DATA_SELECT.

**저장장치 정리**
- `U5_VOLATILE=1`: 모든 드라이브 쓰기를 메모리에만 (디버깅 재현용). 0x0B 포맷만 디스크에 기록.
- e: = 드라이브 0x0C (펌웨어가 직접 FAT12 포맷). 설정·재생큐·음악DB(`e:/stdbdata.dat/.idx`, `stdbstr.dat/.idx`, `ext_*`)를 둠. 4MB는 DB에 부족 → 32MB로 확대.
- 드라이브 obj+0x38 = NAND 컨텍스트 → 빈 NULL_CTX(STUB_BASE+0xC00).

**아직 남은 장벽: 음악 DB 초기화 실패 → 자동 전원 끔**
- init 태스크 0x1938E4 → 0x1876A4(DB init) 실패 → 메시지 0x383(param 2, 이후 6) → UI 디스패처 0x175012 → 전원 끔 0xF7F48 (~2.4초).
- 0x1876A4 내부: 0x1C21E6 → FFFFFEF1/FEF0, 0x1C313E → -1, 0x18A1A0 → F030500C.
- 0x1C26BC(DB 헤더 검사): 0x1C342E(헤더 필드 읽기, id 0x10012C 등)가 -14(0xFFFFFFF2) → 재생성 경로 0x1C4724가 -1.
- 진단용으로 0x1876A4를 0 반환하게 건너뛰면(`scratchpad/skipdb2.py`) 부팅 완료("Boot sequence complete [1568 ms]") + 오디오 엔진 초기화 + 메뉴 화면까지 감. 정식 해결 아님.
- 다음: 0x1C342E/0x1C4724 안에서 어떤 파일 연산(FS 쓰기/seek/파일 크기)이 실패하는지 추적.

## Phase 4 진행4 (2026-12-13) — 음악 DB 초기화 실패 원인 해결

**원인: e: 드라이브(0x0C)가 너무 작았음**
- 실패 체인: 0x1876A4(DB init) → 0x1C313E(DB 생성) → 0x1C26BC(루트 'a:/' 객체) → 0x1C45EC → 0x1C41D4 → 0x1C4188 → 0x1C3316 → 0x1C5C38(객체 할당) → 0x15A2F2 → 0x159FA0(1KB 캐시 슬롯 적재) → 0x159E38 → 0x159F3E(fseek+ftell 검사) 실패.
- DB 레코드 오프셋 = (100 + n) × 1KB (상수 0x64 @0x1F812C). 첫 레코드가 0x19400.
- DB 데이터 파일 초기 크기 = e: 드라이브 크기(MB) × 2KB (0x15A370: n × 2048.0, 4MB 상한), 부족하면 0x8000씩 한 번 늘림(0x15A39E).
- 32MB → 64KB + 32KB = 96KB < 101KB → seek가 파일 끝에서 멈춰 실패 → 메시지 0x383 → 전원 끔.
- 해결: e:를 64MB로 (약 40MB 이상이면 통과). 실기는 더 큰 숨은 영역이 있었을 것.
- 참고: soft-float double은 r0=하위, r1=상위 워드. 0x40A00000/0x40C80000(r3)은 double 2048.0/12288.0.

**결과**: 0x383 오류/전원 끔 사라짐. 첫 부팅 시 펌웨어가 262곡 DB를 직접 구축 (읽기·쓰기 지속, 12초 이상). 이 동안 화면은 아직 비어 있음.

**기타**
- `U5_VOLATILE=1`: 드라이브 쓰기를 메모리에만 (재현 디버깅).
- `u5machine.py ... run N` 끝에 `screens/`에 PNG+GIF 저장 (`U5_SCREENS=-`로 끔).
- **확인 (80초 실행, 영속 모드)**: "Boot sequence complete [24093 ms]" — 첫 부팅 DB 구축 24초 후 오디오 엔진 초기화, "U5 / www.EmoDio.com" 로고 → Popcon Character 메뉴. 전원 끔 없음.
- e:에 생긴 파일: SETSTOR.DAT, STDBSTR.DAT(1.2MB), STDBDATA.DAT(416KB), STDB*.IDX, RAMLIST.DAT, CMI_TI/AR/AL/GE/TR*.IDX(제목/아티스트/앨범/장르/트랙 인덱스), PLAYQUEUE.DAT.
- 다음: 버튼 입력(GPIO/LRADC) 모델 → 메뉴 이동, 오디오 출력(AUDIOOUT DMA) 캡처.

## Phase 5 (2026-12-13) — 버튼 입력

**버튼 = LRADC 저항 사다리 1채널(ch0), 7단계**
- 드라이버: "BTN Queue"/"BTN Thread" (생성 0x1D75D0, UI 스레드 0x164326이 부팅 직후 호출). LRADC 설정 0x1DF7D0.
- 막혀 있던 이유: 0xEB750이 HW_LRADC_STATUS[16+ch](채널 존재) 확인 → 0이면 F0117001로 포기. LRADC 모델에서 STATUS[23:16]=0xFF.
- ISR 0x1DDCC (IRQ 43): ch6 = 기준, 비율 = ch0*4096/ch6, 디바운스 0x1DD80(차이 ≤0x78), 단계 조회 0x1DE5E: 임계값 [0,155,653,1306,1977,2683,3321,3799], 단계 7 = 안 눌림. 변화 시 메시지 0x40315, 값 = (ch<<24) | (1<<단계).
- LRADC 모델(u5machine.LRADC): CTRL0 SCHEDULE은 즉시 완료(CTRL1 IRQ 비트), DELAY KICK 후 10ms마다 IRQ 43, `press(step, at, hold)`.
- 대응 (화면으로 확인): 3=위, 4=아래, 2=왼쪽, 1=오른쪽, 5=OK(재생), 6=뒤로(곡 목록). 0단계는 쓰는 키가 없음 (정정: …/녹음은 사다리가 아니라 PSWITCH 레벨 3).
- 전원/잠금은 사다리에 없음 → HW_POWER_STS PSWITCH(비트 19:18): 레벨 1 = 전원, 레벨 3 = …/녹음 (문서 끝 "Power and record buttons" 절).

**스냅샷 (snapshot.py)**: CPU 컨텍스트(pickle 가능) + 메모리 + 장치 상태 + 이벤트(바운드 메서드/partial만) + 드라이브 overlay. 부팅 4분 → 재개 수 초. DMA 완료 클로저를 메서드+partial로 바꿈.
- data/menu.snap(첫 설정 화면), player.snap(AUI 안내), nowplaying.snap(재생 화면). (Phase 5-3에서 menu.snap·nowplaying.snap만 새로 만들어 둠)
- 주의: 복원 직후 첫 프레임이 "U5" 로고로 한 번 찍히는 현상(무해, 원인 미확인).

**u5player.py**: `boot <snap>` / `press <snap> ok wait:1000 down ...` → screens/run/. U5_SAVE=경로 로 끝 상태 저장. keytest*.py, sheet.py 보조.

**관찰**: 첫 부팅 설정(Popcon 캐릭터 → 이름 → "No AUI files! Please copy AUI" → POPCON → 재생 화면, 1/248곡, 한글 제목 표시). `cmp_beep_ReadFile: ERROR`(키음 파일 없음). 속도: 가상 1초 ≈ 실제 8초.

## Phase 5-2 (2026-12-13) — 부팅 속도, 음장(DNSe)

**부팅 14초의 원인 = 칩 ID 미구현**
- HW_DIGCTL_CHIPID(0x8001C310)가 0을 돌려줘 펌웨어가 "STMP0"로 인식. pvmi 0xEA898이 칩 ID 상위 16비트가 37xx인지 보고 플래그 [0x1416C]를 세움.
- 플래그 0이면 스케줄러(0x1EE28)가 WFI에서 깰 때마다 65535회 지연 루프 → CPU 시간 거의 전부 소모, 부팅이 가상 14초.
- DIGCTL에 CHIPID=0x37700000 추가 → "STMP3770 REV-TA1", Boot sequence complete 3.0~3.5초.

**ROM 함수 네이티브화 (rom.py)**: memcpy/memmove/memset/memcmp/나눗셈/64비트 곱·시프트/ffz를 keystone으로 ARM 코드로 조립해 0xFFFFA800에 둠(파이썬 훅 대신). test_rom_native.py로 무작위 대조 0건 불일치.
- 0xFFFFB000에 두면 MMU 켠 뒤 잘못 실행됨(r0가 0으로 보임) → 0xFFFFA800(CP15 스텁과 같은 페이지)로.
- 부팅 실제 시간 약 4분 → 약 46초. 부팅 뒤에는 실시간보다 빠름.
- 남은 병목: Unicorn 자체 약 8 MIPS(MMU 켜짐 + 범위 메모리 훅). 벤치: 범위 mem hook이 약 40% 감속, mmio_map은 감속 없음 → 나중에 mmio_map 전환 후보. 근본 해결은 C/Rust 코어.

**음장효과(DNSe) = 소프트웨어**
- 등록: 최종 초기화 훅 0x181E5C → 0x184A9C → ppm_RegisterEffect 0x1A1574(효과 함수 0x124349, Thumb). 실패 시 "DNSe_Effect_Register returns fail".
- 효과 함수 0x124348: 스테레오 PCM을 L/R로 나눔 → 플래그 비트별로 ARM 단계 호출: 0x124440(게인, smulwb), 0x1245F8(채널별), 0x127208, 0x124D98, 0x1281CC → 다시 합침.
- 0x124440~0x129400 ARM 코드 4890명령 중 곱셈/DSP 172개(smlawb 29, smulwb 11, smlawt 8, umull 20, mla 39 ...): 고정소수점 필터.
- STMP3770에는 별도 DSP나 EQ 하드웨어가 없음(오디오 블록은 DAC·볼륨·전원). → 에뮬에서는 AUDIOOUT만 만들면 DNSe도 그대로 돌아감.
- 메뉴 문자열(rsrc, UTF-16): DNSe, Normal, Studio, Rock, Classic, Jazz, Ballad, Club, Dance, Concert, User EQ, Street, 3D, Bass 등.

**알려진 문제 (칩 ID 수정 이후)** — Phase 5-3에서 해결(원인은 타이머 블록 미모델): 첫 실행 설정에서 이름 화면의 OK가 확정되지 않음("Saved" 안 뜸, AUI 안내로 안 넘어감).
- A/B: U5_ROM_PY=1(파이썬 ROM)도 같은 증상 → 네이티브 ROM 탓 아님. U5_CHIPID=0이면 정상("Saved" → AUI 안내).
- 칩 ID가 바꾸는 것은 [0x1416C] 플래그(= WFI 뒤 지연 루프 유무)뿐(0xEB106의 3780/rev 검사는 둘 다 0). 즉 CPU가 느릴 때만 동작 → 에뮬의 어떤 완료 이벤트가 너무 빠르거나 순서가 다른 경쟁 상태로 추정(저장장치 HLE는 즉시 완료).
- 누름 시간(40/300/1200ms)과 무관. 드라이브 읽기/쓰기 횟수는 두 경우 같음. UI 스레드(0x28C8)는 3770에서 큐 대기, 0에서는 READY.
- 스냅샷: menu.snap(캐릭터 선택 화면, 3770). ab_chip0.snap = 칩 ID 0 부팅본.
- 도구: abtest.py, U5_RUN_DIR(화면 저장 폴더), U5_CHIPID, U5_ROM_PY.

## Phase 5-3 (2026-12-13) — 타이머 블록(TIMROT) 모델, 이름 화면 OK 해결

**원인 추적**
- 캐릭터 화면에서 같은 OK(150ms)를 눌렀을 때 UI가 받는 버튼 이벤트가 칩 0은 `0x201`(짧게 누름), 3770은 `0x204`(길게 누름, 125ms 시점).
  이벤트 = (버튼 번호 << 8) | 종류: 1 짧게, 4 길게(hold), 0x10 반복, 8 hold 후 놓음. 이름 화면은 hold OK를 무시해서 "Saved"가 안 떴던 것.
- 버튼 드라이버는 ThreadX 타이머(콜백 0x2252C, `tx_timer_create(..., 5, 5)` @pvmi 0x192B56)로 5틱마다 카운트다운(표 0x137F4)을 줄이고
  0이 되면 0x40314를 UI 큐에 보냄. 누름 → 카운트 5 → 10 → hold.
- 에뮬의 OS 틱은 가짜 1ms(TICK_INSNS)였음: hold가 75ms에 걸림. 칩 0에서는 WFI 뒤 지연 루프가 틱을 잃어 시간이 느리게 흘러서 우연히 동작.

**진짜 원인 = TIMROT 미모델**
- 펌웨어 타이머 드라이버(0xEDE6A)는 ROTCTRL의 TIMn_PRESENT 비트(25~28)를 먼저 보고, 0이면 에러 0xF0107005로 포기 →
  OS 틱 타이머를 한 번도 설정하지 않았음. 그동안 에뮬이 자체 1ms 틱을 넣고 있었던 것.
- OS 틱 초기화(0x232FC): `tick_init(10)` → 소스 SELECT=0xB, PRESCALE=/8(기본 설정 0x1A9AC), RELOAD, count 10(쓸 때 -1 = 9).
  SELECT 0xB = 8 kHz로 읽어야 8k/8 = 1 kHz, 10카운트 = **10 ms 틱**이 됨(0xB=1 kHz면 80ms로 비현실적).
  → SELECT 표: A 32 kHz, B 8 kHz, C 4 kHz, D 1 kHz, F 24 MHz.
- 펌웨어가 찍는 "[%d ms]", "Boot sequence complete [..ms]"는 마이크로초 카운터 기반이라 틱 주기와 무관(0x1FDE0/0x1FE14).

**구현 (u5machine.TIMROT)**: ROTCTRL(PRESENT 비트), TIMCTRLn(SET/CLR/TOG, IRQ/IRQ_EN/UPDATE/RELOAD/PRESCALE/SELECT),
TIMCOUNTn(FIXED_COUNT 쓰기, RUNNING_COUNT 읽기), 만료 시 IRQ 28+n, RELOAD면 재예약. 재설정하면 세대 번호로 이전 만료 취소.
펌웨어가 타이머 0을 돌리기 시작하면 기존 가짜 틱(_tick)은 멈춤. 설정이 바뀔 때마다 `[timrot]` 로그 출력.
- 플레이어: timer0 10ms 틱, timer1 1ms 원샷. 부트 매니저(sec0)도 같은 10ms 틱을 설정, 동작은 전과 같음.

**결과 (칩 ID 3770 그대로)**
- 캐릭터 OK → "Saved" → 이름 화면 OK → "Saved" → "No AUI files!" → OK → POPCON 로고 → 재생 화면(1/248). OK로 재생/일시정지.
- 버튼: 150ms 탭 = 짧게 1번(0x401). 2.5초 누름(위) = 약 0.4초에 hold(0x404), 이후 100ms마다 반복(0x410), 놓으면 0x408.
- 부팅: Boot sequence complete 3.39초(가상), 실제 시간 약 55초.
- 스냅샷 새로 만듦(이전 것은 가짜 틱 상태라 모두 폐기): data/menu.snap(첫 실행 캐릭터 화면), data/nowplaying.snap(재생 화면).
- 남은 것: 재생 시간이 00:00:00에서 안 움직임(오디오 출력 미구현), 키음 파일 오류(cmp_beep_ReadFile).
## Phase 6-1 (2026-12-13) — 오디오 출력: APBX DMA + AUDIOOUT(DAC)

**관찰**: 재생 버튼을 눌러도 오디오 블록 접근이 없었음. DAC는 부팅 중(3.5초) 이미 설정되고 시작됨:
AUDIOOUT CTRL(WORD_LENGTH 16비트, RUN), DACSRR=0x10110037(= 44100 Hz), APBX ch1 NXTCMDAR=0x25B80, SEMA+=12.
APBX를 모델링하지 않아 첫 버퍼가 끝나지 않았고, 플레이어는 DAC 버퍼 자리가 나기를 계속 기다리고 있었음.

**DAC DMA 링**: 디스크립터 3개(0x25B80→0x25B9C→0x25BB8→처음), 각 768바이트(192 스테레오 프레임, 44.1k에서 4.35ms),
cmd 0x0300000E(DMA_READ, CHAIN, IRQONCMPLT, 세마포어 감소 없음 = 끝없이 도는 링).
- IRQ 5 = DAC DMA 완료(ISR 표 0x14300, 항목 8바이트 {fn, ctx}). 핸들러 0x22320: ch1 BAR(0x800240E0)로 재생 위치를 읽고,
  채운 버퍼 수만큼 SEMA를 올리고, CTRL1 CLR 2, IRQ 5 다시 허용. 링 정보 ctx 0x18874 {start 0x25000, size 0x900, wr, rd}.
- 등록된 IRQ: 0, 3, 4(헤드폰 단락 감지, 0x1AE8AE), 5(DAC DMA), 26(APBX ch3), 27, 28(OS 틱), 29(timer1), 43(버튼), 45(LCD DMA), 46.

**구현 (u5machine)**: APBX(APBH와 같은 레이아웃; ch1만 데이터 이동: 디스크립터마다 버퍼를 읽어 AUDIOOUT에 넘기고,
샘플레이트 기준 시간 뒤 완료 → CTRL1 bit1, IRQ 5, CHAIN이면 다음). AUDIOOUT은 쓰기만 추적(읽기는 기존 RAM 폴백),
DACSRR로 Fs 계산(6MHz*BASEMULT/(8*(HOLD+1)*(INT+FRAC/8196))). 재생된 PCM은 m.pcm, u5player가 screens/run/audio.wav로 저장.

**결과**: 재생하면 시간이 흐르고, 20초 재생에서 실제 음악 PCM 20.8초가 녹음됨(0.6초부터 소리, 반복 블록 없음).

**남은 문제 = ROM 샘플레이트 변환기 (#33, #34)**
- 곡은 48 kHz/192 kbps MP3, DAC는 44.1 kHz 고정. 디코더 출력은 ROM SRC를 거쳐 DAC 링으로 감.
- 유일한 사용처: pvmi 0x100C0C(래퍼 0x100D02=#33, 0x100D0A=#34). 바깥 루프 0x100A70(호출원 play 0x2298E, 16프레임씩).
- #33(rb) = 링에 든 양, #34(ctx, dst_rb, n_in, src_rb, n_out) = 변환. 비율 표 pvmi 0x100CF0(Q14): 0~4 = 0x3A0D(40000/44100),
  5 = 0x1000, 6 = 0x2000, 7 = 0x45A9(48000/44100). 현재 state 7(ctx+0x77C).
- 구조체: rbA(0x356D4) {base 0x37CE4, size 0x900, 0x900, 0x6C0, pos, ...}, rbB(0x356E8) {입력 포인터(+0x40씩), 0x12, -1, 0, 0, 48000, 2, 48000, ...}.
- 스텁이 0을 돌려주면 0x100C0C가 0 → 한쪽 경로는 단순 복사(0x100624), 다른 경로는 입력만 넘기고 출력 없음.
  그래서 지금 녹음된 소리는 제대로 변환되지 않은 상태. 화면 시간이 실제보다 빨리 감(20초 재생에 37초 표시),
  디코더가 파일을 실시간의 약 1.3배로 읽음(5초에 약 155 KiB, 192 kbps면 117 KiB).
- 다음: #33/#34 계약을 확정해 선형 보간(또는 더 나은) 리샘플러로 구현.

**Phase 6-2 (2026-12-13) — 속도·음높이 수정: DAC를 곡의 샘플레이트로 구동 (SRC 우회)** (Python 쪽만 해당. C 코어는 #33/#34를 구현했고 우회는 제거됨)
- 증상(사용자): 소리가 살짝 느리고 음높이가 낮음. 원인: 변환기가 빈 함수라 펌웨어가 48 kHz 디코더 출력을 변환 없이
  복사(0x100624 경로)해 DAC 링에 넣고, DAC는 44.1 kHz로 소비 → 44.1/48 = 0.919배(약 -1.4반음).
- 수정(`AUDIOOUT.stream_rate`): ROM #34가 스텁으로 호출되는 동안 DAC 소비 속도를 곡 스트림 설명자의 샘플레이트로 맞춤.
  1.57 펌웨어 기준 샘플레이트 워드 0x356FC, 채널 수 0x35700(ctx 0x34F50+0x784 = rbA, 그 +0x14 = 입력 설명자 rbB).
  값이 8k~96k, 채널 2일 때만 적용, 아니면 DACSRR 값. `U5_SRC_BYPASS=0`이면 끔. #34가 호출되지 않으면(실제 구현 시) 자동 꺼짐.
  `m.pcm_rate`와 audio.wav도 이 레이트(48000)로 기록.
- 검증: nowplaying.snap에서 OK 후 20초 재생 → 화면 시간 00:00:20, audio.wav 20.7초(48 kHz). 이전 "화면 37초" 증상은 사라짐.
- 정정: 이전에 쓴 "디코더가 파일을 1.3배로 읽음" 측정은 틀렸음. 읽기 카운터의 대부분은 FAT 섹터(10, 80번)를 반복해 읽는 것
  (10초에 664회 중 고유 섹터 2개)이지 음악 스트림 읽기가 아니었음.
- 호출 규약 해독(진짜 구현 때 참고): 0x100C0C(ctx, rbA, rbB, 최대16) → #34(ctx, rbA=출력 링, n_in, rbB=입력 설명자, n_out),
  반환 = 소비한 입력 프레임 수(0/-1이면 복사 폴백). 프레임=4바이트, n_in = (n_out*비율Q14 >> 14) + 2.
  rbA = {링 base 0x37CE4, 크기 0x900프레임, 0x900, 표식 0x6C0, 쓰기 위치(+0x10)}, rbB = {입력 포인터, 프레임수+2, -1, 위상 0, 0, 48000, 2, ...}.
## Phase 7 (2026-12-13) — 실시간 프론트엔드 `u5gui.py`, 그리고 속도 조사

**프론트엔드**: tkinter 창(OLED 4배 확대, 버튼, 음량 슬라이더) + 에뮬레이터 스레드(가상 시간을 벽시계에 맞춰 진행)
+ `sounddevice` 오디오(m.pcm을 비우며 소리로 보냄, 샘플레이트가 바뀌면 스트림 재오픈). 버튼은 LRADC `ch[0]`를 직접 바꿔 누름/뗌을
표현(길게 누르기 가능). 헤드리스 시험: 스냅샷 시작 → OK → 48 kHz 소리가 버퍼로 들어옴, 화면 갱신 확인.

**속도 (측정)**: 음악 재생 중 가상 1초에 실제 약 2초(속도 45%). 메뉴 화면은 100%.
- 펌웨어는 가상 시간의 87%를 WFI로 놀지만 실행 구간은 실제로 무거움: 3초(가상)에 emu_start 약 3800번, 합쳐 6초(실제).
  WFI로 끝난 호출 3225번(평균 0.8 ms, 합 2.5초) + 슬라이스(20만 명령)로 끝난 613번(평균 5.5 ms, 합 3.4초).
- Python 쪽 비용은 약 20%(rom `_call` 9천 회/초, MMIO 6천 회/초). 나머지는 emu_start 안(네이티브).
- Unicorn의 `count` 인자는 모든 명령에 훅을 거는 방식이라 느림: 빈 루프 기준 1236 MIPS(제한 없음) vs 225 MIPS(count 사용), 약 5.5배.
  `timeout` 인자는 호출마다 스레드를 만들어 호출당 약 1 ms가 듦(count 없는 7.6 µs, count 12.5 µs와 비교).
- 시도: count 없이 상시 감시 스레드가 `emu_stop()`을 불러 실행을 끊는 방식(`run_rt`). 첫 3초는 100% 속도로 따라왔지만
  가상 약 1.5~4.6초에 `0x217E4`(play 영역)에서 `BEBE`(bkpt) 명령을 실행하고 예외 7이 반복되어 멈춤. 호출 전 TLB 플러시, 호출 길이 1 ms
  제한을 해도 같은 자리. 메모리 내용이 `BEBE`로 채워진 페이지(디버그 채움)를 실행한 것이라, 페이저가 쫓아낸 페이지를 낡은 번역/TLB로
  계속 실행하는 문제로 보임(count 방식은 매 명령 훅 덕에 가려짐). 해결 못 해서 코드는 되돌림. **단서만 기록**:
  count 없는 실행이 되면 약 2배 이상 빨라질 가능성이 큼.
**44.1 kHz 곡에서 "화이트노이즈" (사용자 보고) — 원인은 에뮬 출력이 아니라 창의 소리 경로**
- 에뮬 출력 검증: 트랙 2(이수영 4집 - 라라라, 44.1 kHz/MP3)를 20초 재생한 audio.wav를 miniaudio로 디코딩한 기준 PCM과 상호상관 →
  **정규화 상관 1.000**(오프셋 3.10초). 즉 헤드리스 출력은 비트 단위로 정확하고 SRC 우회·복사 경로도 44.1 kHz에서 문제없음.
  (참고: 스펙트럼 평탄도·좌우 상관 같은 지표만 보면 곡 특성 때문에 잡음처럼 보일 수 있어 기준 디코딩과 직접 비교해야 함.)
- 원인: 창에서는 에뮬이 실제 속도의 약 45%라 소리가 버스트로 들어오고, 오는 대로 재생하면 1초에 수백 번 끊겨(게이팅) 잡음처럼 들림.
- 수정(`u5gui.Audio`): 약 0.6초가 쌓이면 재생을 시작해 끝까지 틀고, 바닥나면 조용히 있다가 다시 0.6초 찰 때까지 대기(히스테리시스).
  45% 속도로 20초 모의: 소리/무음 전환 16번(이전 방식은 수백 번). 소리는 여전히 끊기지만 깨끗한 구간으로 나뉨. 근본 해결은 속도.

**정정 (2026-12-13, 사용자 스냅샷 `data/gui_save.snap`으로 재현): 잡음은 에뮬레이터 자체가 만든다 — 위의 "창 소리 경로가 원인" 진단은 불충분했음**
- 사용자 스냅샷(3/226 `01 Timeless`, 29초 지점)을 창 없이 12초 돌린 `audio.wav`가 잡음: 값이 거의 전부 ±2047/−2048로 포화, 인접 샘플 상관 0.0, RMS 2037로 일정. 기준 디코딩과 상관 0.02.
- 같은 스냅샷에서 `left`(현재 곡 처음부터)로 재시작하면 Timeless는 40초까지 **정상**. 다음 곡으로 가면 곡에 따라 정상/잡음이 갈림:
  3 Timeless 재시작 정상 → 4 겁쟁이 잡음 → 5 죄와벌 정상 → 6 티맥스 잡음. 그 뒤로는 어느 곡이든 잡음(Timeless도).
  스냅샷에서 바로 `right`로 4번에 가면 정상. 즉 **같은 곡·같은 파일이 진입 이력에 따라** 정상이거나 잡음.
- 배제한 원인: (a) 비트레이트/모드/ID3 크기(겁쟁이와 죄와벌은 헤더·블록 구성이 동일), (b) VHD 파일 손상(음악 파일 전부 원본과 일치),
  (c) 샘플레이트 변환(44.1k에서는 #34 호출 자체가 없음, 변환 상태값 0x356CC 등이 정상/잡음에서 동일),
  (d) 읽기 패턴(새 파일 첫 읽기 위치·순서 동일), (e) 눌리는 시점 타이밍(스냅샷에서 0~211 ms 지연 8가지 전부 정상).
- 잡음은 DAC 이전, 디코더 출력 링(0x37CE4, 0x900 프레임)에 이미 들어 있음 → 디코더 내부 상태 문제.
- 단서: 잡음 구간 1.5초 동안 실행되는 코드 페이지에서 0x160000·0x161000(합 8.4%)·0x10C000·0x1BD000·0x17D000이 빠지고 0x10D000 비중이 커짐
  (정상 구간과 달리 페이지 폴트 0건). 디코더가 Huffman 단계 등 일부를 건너뛰고 합성만 돌리는 것으로 보임.
  쓰는 코드도 달라짐: 정상은 0x10DE18/0x10DD34 계열, 잡음은 0x10D4AA(32비트 누적 루프, 576회)와 0x10B3EC(int16 >>4 루프).
- 아직 미확인: 이 분기를 정하는 조건(프레임 거부? 코덱/모드 변수 잔존? 페이저?). 다음 후보: 분기 직전 조건 추적, 정상/잡음 상태에서 디코더 전역 변수 비교.
- 참고: ROM #28(미구현, 0 반환)은 트랙 시작 때마다 같은 인자(0, 0xC0, 0x29F00, DMA 버퍼 3개)로 46번 호출되며 정상/잡음에서 차이 없음.

**해결 (2026-12-13): 원인은 OCOTP 퓨즈 레지스터 미모델링**
- 추적 순서:
  1. 실행 구간마다 Unicorn 번역 캐시·TLB를 전부 비워도 결과가 비트 단위로 같았음 → Unicorn 캐시 문제 아님.
  2. 부가 정보 파서(pvmi 0x10EE34, ARM 코드) 입력을 80프레임 비교 → 두 경로가 완전히 같음 → 비트스트림은 정상.
  3. 같은 곡 70번째 프레임의 블록 순서를 비교 → 2541번째 블록에서 갈림: 0x10D442가 `[ctx+0x36A4] == 1`이면 0x10D450 루프
     (576회, 출력 버퍼에 다른 버퍼를 더함 = 앞서 본 0x10D4AA 누적 루프)를 돈다.
- 이 플래그는 곡 시작 때(`[ctx+0x36A0] & 0x1FFF == 0`) play 0x1D98A가 정함: `HW_OCOTP_SWCAP`(0x8002C100) 비트 4를 읽어 1이면 켬.
  옆 함수 0x1D994는 `HW_OCOTP_CUSTCAP`(0x8002C110) 비트 12를 읽음. 퓨즈 값에 따라 출력을 망가뜨리는 경로로 보임(라이선스/보호 성격으로 추정).
- OCOTP 블록은 모델이 없어 폴링 대응 기본값(`_fallback`: 같은 주소를 7번 넘게 읽으면 0과 0xFFFFFFFF를 번갈아 돌려줌)이 응답했고,
  곡 시작마다 한 번 읽으니 **곡마다 정상/잡음이 번갈아** 나왔음. 진입 이력에 따라 달라 보인 것도 읽은 횟수의 짝/홀 때문.
- 수정: `u5machine.py`의 `fixed` 표에 0x8002C100 = 0, 0x8002C110 = 0 추가. `snapshot.load`가 저장된 `fixed`로 덮어쓰지 않고
  코드 기본값이 이기도록 병합.
- 확인: 스냅샷에서 3 재시작 → 4 → 5 → 6 → 5(빠른 이전) → 6 → 7 전부 음악. 예전에 잡음이던 4 겁쟁이를 miniaudio 기준 디코딩과
  초 단위 비교 → 상관 1.000, 오프셋 일정(비트 일치).
- 주의: 잡음 상태에서 저장된 스냅샷(`data/gui_save.snap` 등)은 플래그가 RAM(ctx+0x36A4)에 이미 켜져 있어,
  곡을 한 번 바꾸거나 다시 시작하기 전까지는 잡음이 남.

## DNSe 외부 이식 조사 (2026-12-13)

**결론: 이식 가능.** DNSe 라이브러리(pvmi 0x124348~0x129400, ARM 코드 + 계수 표)는 외부 의존이 malloc(0xF1A70)/free(0xF1AF6)뿐.
**→ 별도 프로젝트 `E:\00_WORKS\AI\DNSe`로 분리(윈앰프 DSP 플러그인, C 엔진, 비트 일치 확인). 아래는 분리 전 기록.**
`tools/dnse_standalone.py`(현재 DNSe\tools\dnse_ref.py) = 펌웨어·기계 모델 없이 Unicorn에서 라이브러리만 호출해 WAV에 음장 적용(파이썬에서도 실시간의 약 2.8배 속도).

**API (펌웨어 래퍼 DNSe_SetMode 0x184ADC를 그대로 흉내)**
- 효과 처리 0x124348(Thumb): (r1 = 프레임 수 ≤192, r3 = 인터리브 16비트 스테레오, 제자리). L/R로 나눔 → 프리앰프 감쇠 → 플래그 단계 → 합침.
- 플래그 [0x13420]: 0x2 7밴드 EQ(init 0x124538, 값 설정 0x124470(int[7], 0..24, 12=평탄), 처리 0x1245F8, 해제 0x1245BC)
  / 0x4 모듈 A(아마 3D: init 0x127434, 설정 0x127378(a,b,c), 처리 0x127208, 해제 0x127494)
  / 0x8 모듈 B(아마 Bass: init 0x125B3C, 설정 0x125ABC(a,b), 처리 0x124D98, 해제 0x125B90)
  / 0x20 모듈 C(모드 9 전용, 지연선 9개 = 리버브/공간계: init 0x12767C, 처리 0x1281CC, 해제 0x127900).
- 프리앰프 [0x1340C] = 0(효과 없음) / 12(약 -6 dB) / 20(모드 9·User). 표 0x124418(Q14).
- 프리셋 표 pvmi 0x1F01B4, 60바이트 × 모드 0~8: {A en,a,b,c; B en,a,b; EQ en, eq[7]}. 모드 9 = C만, 모드 10 = User(3D×2 → A(…,1,16), Bass×3 → B(…,0), 사용자 EQ).
- 모드 9는 play 섹션 초기화 데이터(0x1EA4 포인터/계수 표 → 지연선 0x18C2C..)가 필요 → play_flat.bin 하위를 먼저 올림.
- 모드 번호 ↔ 메뉴 이름(Normal, Studio, Rock, Classic, Jazz, Ballad, Club, Dance, Concert …)은 rsrc 순서로 추정한 것, 기기에서 미확인.

**측정**: (DNSe\out\u5\로 이동) dnse_response.png(핑크 노이즈 전달 함수, 모노 입력), screens/dnse/*.wav(play20 녹음에 적용).
모드 9만 L/R 차이가 생김(모노 입력에서). 3D 단계가 든 프리셋은 모노 입력에서 1 kHz 부근이 크게 깎임(중앙 성분 처리로 추정).

**이식 경로**: (1) 지금처럼 ARM 코드를 작은 에뮬레이터로 감싸기(정확, 이미 동작) → VST/foobar2000/Android 플러그인에 Unicorn 대신 경량 ARMv5 인터프리터 내장 가능.
(2) 디컴파일해 C로 재작성(약 5천 명령, 고정소수점; 원본 출력과 비트 단위 대조 가능). (3) 측정 기반 근사(EQ는 쉬움, 3D/Bass/리버브는 비선형이라 부정확).
**남은 확인**: 에뮬 안에서 DNSe를 켠 실제 재생 출력과 단독 실행 출력의 비트 일치 비교, 모드↔이름 매핑, 처리 위치(SRC 전/후 = 44.1k 가정).
**주의**: 코드는 삼성 펌웨어 저작물 — 개인 사용은 몰라도 배포는 저작권 문제가 될 수 있음.

## DNSe 메뉴 ↔ 펌웨어 모드 (2026-12-13, 에뮬에서 직접 확인)
- 경로: 메인 메뉴 Settings → Music → DNSe. 스냅샷 data/mainmenu.snap, settings_music.snap, dnse_menu.snap(DNSe 목록, Normal 선택).
- `U5_TRACE_DNSE=1`(u5player.py)이면 SetMode(0x184ADC)·3D/Bass/EQ 설정 인자를 출력. 목록에서 커서만 움직여도 미리듣기로 SetMode가 불림.
- Auto→0(장르별 0x184D78), Normal→0, Studio→1, Rock→2, R&B→7, Dance→8, Concert Hall→9, myDNSe→10. 3~6(Classic/Jazz/Ballad/Club)은 Auto 전용.
- myDNSe: EQ = 메뉴 값(-10..+10)+12 (0x16CA74), 3D/Bass 메뉴 0..4 (0x16DB54~).
- 상세와 플러그인 = E:\00_WORKS\AI\DNSe\README.md.


## C 코어 1단계: CPU (2026-12-13)

`core/u5cpu.c` (+ `u5cpu.h`): ARM926EJ-S(ARMv5TE) ARM+Thumb 인터프리터, CP15, MMU/TLB(섹션·큰/작은/아주작은 페이지, 도메인, AP), IRQ/abort/undef/SWI 예외, 모드별 레지스터 뱅크. 순수 C99, libc 입출력 없음. RAM 영역과 MMIO/HLE 콜백은 호스트가 넘김. 빌드: `core\build.bat` (MSVC x64 -> `core\build\u5core.dll`, 테스트용).

검증: `core/test/cpu_fuzz.py arm|thumb [횟수] [seed]` - 랜덤 명령 1개를 같은 레지스터·메모리로 C 코어와 Unicorn에 넣고 레지스터·CPSR·메모리 비교.
- ARM 3만회, Thumb 3만회: 정의된 인코딩은 일치. 남은 불일치는 모두 하드웨어와 비교할 수 없는 경우.
  - Unicorn이 UNPREDICTABLE 인코딩(SBZ 필드 위반, PC 베이스 write-back 등)을 undef 처리.
  - Unicorn(QEMU)은 정렬 안 된 LDR/STR을 그대로 접근, ARM926은 LDR 회전·STR 정렬 -> 코어는 ARM926 쪽을 따름(하네스는 그런 시도를 건너뜀).
  - Unicorn ARM926 모델이 Thumb-2(CBZ/IT/32비트)를 실행함. 실제 ARM926은 undef.
- 하네스 주의: Unicorn은 코드 바이트를 바꿔도 번역 캐시를 비우지 않아 `ctl_flush_tb()` 필수, 예외 후엔 상태가 오염돼 Uc를 새로 만들어야 함.

의도적 차이/미구현: FCSE(PID) 주소 변환, 정렬 폴트(SCTLR.A), 캐시·쓰기버퍼(전부 no-op), 데이터 abort FAR는 접근 주소(Python 쪽 근사와 다를 수 있음), MCRR/MRRC·코프로세서 0~14는 undef.
다음: 펌웨어 부팅 하네스(`core/` 호스트 + MMIO)와 Unicorn 트레이스 비교.


## C 코어 2단계: C 머신이 펌웨어를 부팅 (2026-12-13)

- `core/u5mach.c`(메모리 맵, MMIO 디코드, 이벤트 큐, 부트 로더, ROM·드라이브 HLE)와 `core/u5dev.c`(주변장치)를 순수 C로 작성했습니다. 호스트 연동은 `u5host` 콜백(로그, 드라이브 읽기/쓰기, LCD 바이트, 오디오 PCM)뿐입니다.
- `core/test/boot_c.py`가 ctypes로 DLL을 불러 `decrypted_157/sec2_play.bin`을 부팅합니다. 드라이브는 휘발(메모리 오버레이)입니다.
- 결과: 가상 8초 부팅이 실제 약 7초(실시간의 112%)에 끝나고 첫 실행 설정 화면(캐릭터 선택)까지 갑니다. Python+Unicorn은 같은 구간에 훨씬 오래 걸렸습니다.
- Python과 같은 로그: `ERROR: 0xf021300a`, 데이터 드라이브 섹터 2049 쓰기, 체크디스크.
- 모델링 안 된 레지스터를 처음 읽으면 `[mmio] unmodelled read`로 남깁니다(ICOLL 제외). 잡음 버그의 교훈입니다.

### C 머신: 재생 검증과 속도 (2026-12-13)

- `boot_c.py 7 --quiet ok ok ok ok ok wait:3000 ok wait:3000 ok wait:15000`: 첫 실행 설정 → AUI 안내 → 재생 화면(1/248) → 재생. 재생한 48 kHz 곡의 소리가 원본 MP3 디코딩과 상관 1.000으로 일치합니다. 알 수 없는 ROM 호출은 샘플레이트 변환기 #33/#34뿐이고 Python과 같은 우회가 적용됩니다.
- CPU 사용량 (같은 작업 = 가상 7초 부팅, 프로세스 CPU 시간): C 7.6초, Python+Unicorn 54초. 약 7배 차이입니다. 둘 다 코어 1개를 가득 쓰므로 CPU 시간이 곧 경과 시간입니다.
- 이 숫자는 부팅(WFI 빨리감기 포함) 기준입니다. 재생 중 비교와 실시간 페이싱(남는 시간 쉬기)은 호스트 연결 단계에서 잽니다.

## C 코어 4단계: 스냅샷과 GUI 연결 (2026-12-13)

- `u5m_save`/`u5m_load`(`core/u5mach.c`): CPU와 주변장치 전체를 고정 순서의 한 함수(`snap_state`, CPU는 `u5_state_io`)로 읽고 써서 저장과 불러오기가 어긋나지 않습니다. 메모리는 0인 4 KB 페이지를 건너뜁니다(원본 약 0.8 MB, zlib 후 약 0.3 MB). 불러오기 전용 새 머신에서도 되도록 드라이브 설정과 HLE 위치(로그 함수, 미디어 테이블)도 저장합니다.
- 왕복 검증: 7초 지점에서 저장 → (A) 그대로 이어서 실행 vs (B) 새 머신에 불러와 이어서 실행. 오디오 PCM, 마지막 화면, 가상 시간이 비트 단위로 같았습니다.
- `core/u5c.py`: ctypes 래퍼(드라이브 오버레이, 호스트 콜백, save/load). `boot_c.py`와 `u5gui.py`가 공유합니다.
- `u5gui.py`는 기본이 C 코어(`CEmulator`), `--py`가 예전 경로. 창 없이 돌린 실시간 시험: 재생 중 속도 100%, 프로세스 CPU 약 30%(코어 하나 기준), 48 kHz 소리 정상 입력, 화면 ▶ 00:00:11.
- 비교(재생 중): Python+Unicorn은 코어를 가득 쓰고도 약 45%였습니다.

## Everyday app (tools/u5app.py), ROM export #28, open issues

**tools/u5app.py** boots the firmware (no snapshot needed) and keeps a profile in `emu/profile/` (`--profile DIR`):
`drive0.ovl` / `drive2.ovl` (sectors the player wrote) and `resume.csnap` (machine state). Start-up resumes from
`resume.csnap`; File > Power cycle cold-boots, Factory reset wipes the profile. Autosave every 60 s and on quit.
The profile holds firmware memory and the user's drive contents, so it is git-ignored.

(Resolved, see "Power and record buttons": settings are written at power-off.) Earlier limit: a *cold* boot on top of a saved
overlay showed the first-run character screen. The boot logs "Device certificate is improper" (it looks for
`c:/devcert.dat`, a per-device WMDRM certificate we do not have; do not forge it), but the drive is not wiped and the
setup flag was not restored, because the player had never been switched off properly.

**ROM export #28 = software volume mixer.** Volume 8 and below is split into a -84 dB master plus a software gain,
and the firmware calls `#28(nch, frames, table, dst)`; the table holds `{u32 src, i16 gain, pad}` x nch (8 bytes each),
samples are packed 16-bit stereo, `out = hi16(sat32(2 * sum(sample * gain)))`. Read off the firmware's own 3- and
4-channel versions (0x1241A4 / 0x124280). Unimplemented, it returned 0, the decoder output froze and the DAC replayed a
568-value loop ("sound drags") from volume 8 down. Implemented in `rom_mix()` (core/u5mach.c); the volume sweep 14 -> 0
now gives varying PCM at every step.

**Open: playback time display alternates between a 1x and a ~2x clock** (seen on 44.1 and 48 kHz tracks; the C
machine and a snapshot of it). Whole LCD frames alternate, so two values are drawn. Ruled out by experiment: timer
period (OS tick 0x13C34 counts exactly 100/s), the DIGCTL microsecond counter (only 30 reads/s), the APBX DAC buffer
address (read 250/s, value irrelevant), CPU/TLB caches. Not yet tried: whether the Python+Unicorn oracle shows it
too, and tracing which code writes the displayed seconds.

## TODO (deferred by the user)
- (resolved) Firmware volume / mute: see "DAC volume" below.
- (resolved) The alternating 1x / 2x playback time: see the section below.

## Playback time alternating 1x / 2x (fixed)
- The elapsed-seconds text is drawn from a parameter slot (word 0x34B30, copied to 0x18648 then 0x87C8 by the UI
  handler of message 0xD02). Its writer is the position routine at 0x12AC0E: `bytes = total - ring_fill`, then it
  calls 0x22F14, which returns AUDIOOUT_CTRL (0x80048000) bit 6 = WORD_LENGTH, and halves the byte count once more
  when the bit is set (bytes -> samples), then divides by the sample rate.
- AUDIOOUT reads returned 0 from the device model and fell into `fallback_read`, whose old polling trick flips a
  register that is read more than 6 times between 0 and 0xFFFFFFFF. Bit 6 therefore alternated and the displayed
  time alternated between the true value and twice that value.
- Fix: `case D_AUDIO` in the register read path returns the stored register (core/u5dev.c). The elapsed word now
  rises once per second; audio output is bit-identical to the previous build (8 s of the 48 kHz track).
- Same family as the OCOTP SWCAP bug: any unmodelled register that is polled more than 6 times is flipped. If a
  register is read and not modelled, give it a model (or log it) instead of relying on the flip.
## Buttons: very short taps are lost (fixed in the front-ends)
- The firmware samples the LRADC button ladder about every 40 ms. A press shorter than ~45 ms of virtual time is never
  seen (measured with the C core: 10/30/40 ms lost, 50 ms and longer work, for all seven buttons). A real key tap in the
  GUI can be that short when the emulator thread applies press and release in the same step.
- `tools/u5gui.py` (CEmulator) and `tools/u5app.py` now keep a button down for at least `MIN_HOLD_S` = 0.09 s of virtual
  time; holds longer than that (long press, e.g. record on the "..." button) are untouched.
- Each registered press makes the firmware log `cmp_beep_ReadFile: ERROR`: it looks for a key-beep sound file we do not
  have (probably part of the AUI/system files). Useful as a "the button was seen" marker.
- `u5app.py` prints the emulator and firmware log to the console; `--quiet` turns it off.

## Power and record buttons, sample-rate converter, key beeps (2026-12-22, C core)

**Buttons.** Power and "..." are not on the LRADC ladder; they are HW_POWER_STS PSWITCH (bits 19:18): level 1 = power
(`u5m_button` step 8), level 3 = "..."/record (step 10). Power tap = lock/unlock (every length from 50 to 1500 ms tested),
hold about 3 s = off. "..." tap = the function chosen in the player's settings, hold = record; while recording OK = pause /
continue, hold "..." = stop and save ("Not Recorded! Record more than 3 sec." when too short).

**Power-off** 0xF7F48(arg): "Powering off.", arg 0 waits for PSWITCH = 0 and writes HW_POWER_RESET = 0x3E770001 (halt
"POWER OFF"); arg 2 resets the chip through HW_CLKCTRL_RESET 0x800400F0 bit 1 (halt "RESET"). It polls the PWM SFTRST bit, which
must read back as written or the shutdown hangs. The user settings are written here.

**What the battery keeps**: the RTC persistent registers and the clock. `u5app.py` stores them in `power.json` and passes them in
at the next boot. Field table 0x1A804: 0x20 = reg1 bit 28 clean shutdown (Checkdisk skipped); 0x29 = reg3 time; 0x2A = reg4
bit 0 -> the player shows a spinner, (probably) tidies the music list and resets itself, so one switch-on can be two boots.

**Splash too fast**: the start-up disk checks run far slower than real time and the app then caught up at full speed. It may now
be at most 50 ms late while booting.

**Recording**: AUDIOIN (0x8004C000) + APBX channel 0 (IRQ 7). The host supplies 16-bit stereo through `audio_in`; `u5gui.Mic` opens
the PC's default input only while the player records. A 440 Hz test tone was recorded, saved as MP3 and decoded as 440.0 Hz.

**Sample-rate converter**: ROM #33 = `rom_src_free`, #34 = `rom_src_run` (windowed sinc, 16 taps), #29 = two-stream mix. The DAC
always runs at its own rate; the 48 kHz bypass is gone. Compared with ffmpeg decodes: 48 kHz track 0.9996-0.9999, 44.1 kHz tracks 1.0000
(three tracks; the first two seconds of one were 0.997-0.9997), constant offset, so no drift.
The YATTA track in the user's queue is a 48 kHz file; with the ROCK effect on only its timing was checked (constant offset).

**Key beeps**: audible, and sample for sample the right AUI files, but **four times too fast**. Not a converter fault: the loader
0x128BFA reads the WAV header and then overwrites it with constants (channels = 2 at 0x128C24, rate = 44100 at 0x128C28/0x128C34),
so everything is played as 44.1 kHz stereo; 345 of the 347 AUI files are 22.05 kHz mono. The user remembers the real player's
beeps as short and high-pitched (2026-12-22, from memory, not compared side by side), which fits, so this is taken as the
firmware's own behaviour and left alone.
The power-on/off sounds (DePerc_PowerOn/Off.wav, 44.1 kHz stereo) play at normal speed: captured output matches the files at 1x
with correlation 1.0. The file streaming path (0x12899E) does honour the header.

**Auto power-off**: the user's profile has it set to 15 s. A test window that sits idle switches itself off after that; do not
mistake it for a button fault.

## Still to do
Android app: sound by ear, microphone, 248 songs, CPU use (see below). Optional: a desktop notice on track change (the data is there, `Device.track`).

## DAC volume (2026-12-22, C core)
- The firmware sets two registers: DACVOLUME 0x80048030 (0xFF = 0 dB, 0.5 dB steps, mute bits 8 right / 24 left) and HPVOL 0x80048050
  (7 bits per channel, 0x0C = 0 dB, 0 = +6 dB, 0.5 dB steps, mute bit 24). `dac_gain` (u5dev.c) adds them; also silent when PWRDN
  has the DAC (bit 12) or headphone (bit 0) off or ANACTRL bit 5 grounds the output. 128-frame ramp on a change.
- Measured: volume 30 = 0 dB, then 2 dB per step (15 = -30 dB, 9 = -42 dB); 8..1 add the software gain of ROM #28; 0 sets both mute bits =
  digital silence. The "dbh" in the firmware log is half decibels. The default volume 15 is therefore quiet on a PC: turn the player up.
- `u5m_audio_reg` reads an AUDIOOUT register (tests). PC sliders now start at 100 %.

## Track information (core/u5track.c, 2026-12-22)
`u5m_track(m, &t)`: state, elapsed ms, total, list position and length, rate, bit rate, file name, ID3 title / artist / album. Portable C,
only reads memory and drive 0, so the Android host can use it as is. Addresses are for firmware 1.57 KR:
- [0x19330] = player context on the heap (until 2026-12-23 [0x147AC] was used, but that is whatever is on the screen) (it moves: 0x34000 without, 0x3C000 with the AUI set); play structure = context + 0xB10:
  +04 state (0 stopped, 3 playing, 4 paused, 5 seeking), +10 file size, +18 file position, +20 elapsed s, +24 elapsed ms, +28 total s,
  +80 rate, +84 channels, +88 kbit/s, +A4 sector of the directory entry (from the partition start).
- 0x133B8 = position (from 0), 0x133C0 = list length; both stay right in menus (several other copies do not).
- The file is found by directory sector + size; the name comes from the long-name entries, tags from ID3v2.2-2.4, then ID3v1. Tags marked
  Latin-1 with high bytes are really CP949 in Korean files: `local_text` flags them and the host converts.
- Checked on 17 tracks against ffmpeg (length, rate, tags; two CP949 files where ffmpeg shows mojibake are right here).

## Folder drive (core/u5folder.c, 2026-12-22)
A host folder shown as the FAT32 data drive, instead of u5data.vhd. Portable C (host callbacks for file access), for the PC and Android.
- FAT and directories are in memory; file contents are read from the host file on demand; what the player writes stays in memory until
  `u5f_commit` puts it into the folder (new file, changed file through a temporary file, rename, delete -> the host's trash).
- The second FAT must be real storage: the firmware's Checkdisk builds its map of used clusters there. Showing a copy of the first one
  made Checkdisk throw every file away. Because of that `u5f_commit` refuses (-3) to delete more than 5 files and a quarter of the folder.
- The drive must not change under a running player. `u5app.py` compares folder and drive at start (`sync(dry)`); if they differ and
  there is a snapshot, it resumes, holds the power button (the firmware saves its settings), takes the changes over and switches on.
- Music list: after a proper power-off the firmware does not look for new files. RTC persistent register 1 bit 28 = "switched off
  properly"; with the bit cleared it checks the disks and rebuilds the list, and keeps the settings. Cleared only when the folder changed.
- Checked: 715 files with long Korean names against an independent FAT reader, the real folder (276 items), rename/swap/half-written files,
  resume, add/remove songs, recording into the folder, 16 GB drive, back to the VHD.

## Android app (android/, core/u5session.c, 2026-12-22)
- `core/u5session.c` = tools/u5app.py's device logic in portable C (power, resume, folder, buttons, saved state), plus u5plat.c for the file
  calls (POSIX and Windows). One state file: registers, changed drive pages, folder drive, snapshot, checksum; replaced as a whole.
- `android/app/src/main/cpp/u5jni.c`: emulator thread, pacing by the wall clock with +-0.5 % from the sound buffer, AAudio in and out.
  Java: `PlayerService` (foreground service, MediaSession, audio focus), `MainActivity` (display, buttons, setup). ndk-build, no libraries.
- `tools/make_phone_zip.py` packs the firmware with the profile's drive changes applied.
- Speed on the PC while playing: 3 to 4 x real time on one core (idle 45 x). Building the list of 248 songs: 36 s of device time, about 1 x.
- Tested on the PC through the same session code (setup, play, resume, power, recording, new songs, damaged state, the real zip).
- First run on a phone (Galaxy S23 Ultra, Android 16, 8 songs): setup, boot, list, playback at 99-100 %, media keys with the screen off,
  sleep and wake, resume after a force-stop (same millisecond) all work. Playing takes about 70 % of one core; the sound buffer ran dry
  once in the session, at a track change right after waking. Not checked: sound by ear, microphone, 248 songs, battery use.
- Two screens: upright (large keys) and lying (`DeviceView`: the pictures and `button_map.png` from design/assets, several fingers at once,
  dots of the display with a 1-pixel gap from size x4 up). Checked on the S23 Ultra: size x5, every button, lock screen, both layouts.
- `[pace]` in logcat (tag u5emu) every 10 s: speed, share of a core, lowest sound buffer, times it ran dry, late wake-ups.
- `adb push` from Windows cuts Korean file names when the target is a folder; push the folder that holds the files instead.
- sdkmanager's .bat splits `ndk;28...` at the semicolon and still exits 0; `android.exe sdk install ndk/28.2.13676358` works.

## Volume at switch-on (2026-12-23)
- The volume setting is at 0x13300 (0..30). It is saved at power-off, but at the start the firmware limits it to 15:
  0x163CEA `cmp r0,#15; bls; movs r0,#15; str r0,[sp,#4]`, then 0x163CF2 sets it, and the switch-on sound plays with it.
- `u5m_set_start_volume(v)` hooks 0x163CEA (only if the code bytes match) and starts with v; 0 = the firmware's own behaviour.
  Writing 0x13300 afterwards is too late: the switch-on sound then still plays at 15 (peak 550 instead of 18424 of 32767).
- Checked at 30: first start with disk check, normal start, off at volume 0, power cycle, resume. At 0: unchanged behaviour.
- Android app: on by default, a check item in the menu; acts at the next switch-on. The PC app does not use it (still 15 at most).
- Android app: the power key switches on only when held 1.5 s; the phone's screen stays on while the player's display is lit
  (2 s grace). Both displays draw through `Dots.java`. Checked on the S23 Ultra: 0.5 and 1.1 s do nothing, 1.8 s switches on.

## Windows program (win/, 2026-12-23)
- `player.cpp` = the loop of u5jni.c with waveOut/waveIn; `main.cpp` = a layered window (UpdateLayeredWindow, per-pixel alpha) drawn from
  design/assets, which `gen.py` turns into resources. Portable: firmware, state and ini are next to the exe. One instance per folder (mutex).
- Snapping is done by moving the window ourselves while dragging (16 px at 96 dpi, the player's outline and not its shadow, work area and screen).
- Dot grid at small sizes: a black gap does not fit, so from 1.5 px per dot half of it is dimmed to 45 %, at 3 px a third to 30 %; from 4 px as on the phone.
- Checked by window messages on a copy: boot, play, all sizes, corners, on top, menu, minimise, power off, 0.6 s / 1.8 s power press, remembered
  place, second start. Playing takes about 40 % of one core, switched off about 0. Not checked: sound by ear, other DPI, two screens, microphone.
- `VERSION` holds the version of both programs; `build_all.bat` builds both into dist/. The APK keeps the PC's debug key, so it installs over the old one.

## Display off (2026-12-23)
Some time after the last key (50 s in a new profile) the firmware sends AE (display off) to the OLED and nothing more; the next key sends AF.
The session ignored both, so the last picture stayed and looked frozen. Now `u5s_screen` is black in between (kept in the state file: bit 1 of the
"on" word), with command parameters skipped properly. At the same moment [0x147AC] stopped pointing at the player context, so `u5m_track` reported
"no track" while playing; the phone app then saw nothing playing, and out of sight it would have gone to sleep. [0x19330] is right while playing,
paused, in menus, dark, woken, after a second start, with and without the AUI set. The Python tools still show the last picture.

## Faster core (2026-12-25, version 0.5)
Playing takes only about 10 M instructions a second, but the interpreter needed some 50 host cycles for each: every instruction was taken apart
again. `core/u5fast.h` decodes each instruction once into a 12-byte record per 1 KiB page of code and jumps from record to record (computed goto
with clang, a switch with MSVC). Rare instructions, MMIO, page faults, unusual addresses go to the old `exec_arm`/`exec_thumb`, now "the
reference" (`u5_set_reference`). Instruction counts and interrupt moments are unchanged, so sound, pictures and snapshots are too.
- Records are dropped when their memory is written: by the CPU (pages with code are not in the table of directly writable RAM) or from outside
  (`u5_ram_written`, called by `u5i_pwrite`; **any new code that writes mapped RAM must call it**).
- The 64 MB SDRAM window is never touched by the firmware. It is now allocated on first use (snapshot format unchanged).
- Times real time, one core, playing with old -> new code: PC 6-8 -> 20-30; S23 Ultra slowest core 2.7 -> 9 (64 bit), 1.6 -> 7.5 (32 bit); middle
  core 9.8 -> 35 and 6.7 -> 33. The first 8 s of a start (all instructions busy): PC 0.7 -> 2.4, slowest phone core about 1.
- Checks: `core/test/fast_fuzz.c` (random code, reference against fast: 390 M instructions on x64, 52 M on the phone, 32 and 64 bit); three scripted
  sessions (first start with setup, two songs with keys, menus, recording, switching off) with equal sound, pictures, log and whole machine state.
- Fixed on the way: the total time of VBR songs was 1000 times too long in the info line and the media session (+28 is ms, not s, when the bit
  rate at +88 is 0; checked with all three VBR songs).
- Tried without gain: -O2 against -O3. Decoded records larger than 12 bytes cost 5 % on small cores (cache).

## Android 8.0 and up, 64 and 32 bit (2026-12-24, version 0.4)
One APK: minSdk 26, arm64-v8a + armeabi-v7a, the paths are chosen at run time. Below 30: storage permission instead of "all files" (no writing
to an SD card there), old full-screen flags, no service type. Below 28: OpenSL ES in both directions instead of AAudio (unreliable in 8.x),
plain bitmaps. AAudio settings of 28 are looked up with dlsym. The keys shrink on small screens (320 x 533 dp fits).
Checked: lint has no NewApi; x86 and x64 builds of the core give the same sound and pictures. On the S23 Ultra, with a test app that forced the
old paths (target 29): permission, setup, both layouts, playing through OpenSL ES, small window, also as a 32-bit app (48-68 % of a core, 64-bit
25-51 %; ran dry 0 while playing). The release code on the same phone: playing, small window. Not checked: a real Android 8-10 device, its speed,
the microphone through OpenSL ES. The PC has no hypervisor, so no virtual device.

## Starting afresh instead of the snapshot (2026-12-23)
`u5sconf.resume` (0 by default; menu item in both programs). The state file is written as before, snapshot included, so nothing is lost when the
phone kills the app. With resume off `u5s_open` continues the snapshot only to hold the power button, unheard and unpaced (0.1-1 s), so that the
firmware saves its settings, and then boots. Player screen after 8-11 s of device time; the firmware goes on with the last song by itself.
With `YPU5_AUI` still in the music folder every boot copies the sounds again (19 s).

## Small windows (2026-12-23)
Windows mini mode: 128 x 64 plus a 4 pixel edge, one physical pixel per dot at any dpi, own place in u5emu.ini (mini, mini_x, mini_y). Checked: size,
at most 16 levels (nothing blurred), keys, sticking, both places kept over a restart. Android: picture-in-picture entered automatically
(setAutoEnterEnabled from 31, onUserLeaveHint on 30), not for our own file dialogs and permission questions; the keys on it come from the media
session. The Android part has only been built, not yet run on a phone.

## Everything from the ROM file alone (2026-12-23)
`tools/make_firmware.py YP-U5.ROM` makes the six files of u5firmware.zip in 2 s: `play` decrypted, the ROM itself as each system drive, two blank
FAT hidden drives. No Live Update run and no VHD needed. Checked from a fresh clone: both builds, first start, setup, play, off and on; sounds
from `YPU5_AUI` in the music folder are taken over in the first start. ndk-build fails when the path has a space. Steps: MANUAL.md.

## New-profile check (2026-12-22)
Empty profile -> first boot (about 20 s of device time, builds the music list) -> first setup with a non-default character -> power off ->
on: no first setup, the character is kept. The power button is ignored while the POPCON start animation runs.
