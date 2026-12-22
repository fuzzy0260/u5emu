# YP-U5 안드로이드 앱

`core/`의 C 코드를 그대로 컴파일해서 쓰는 앱입니다. 외부 라이브러리는 없습니다. Android 11 이상, 64비트 ARM.

## 설치
1. PC에서 `python tools/make_phone_zip.py`를 실행합니다. `data/u5firmware.zip`이 생깁니다(펌웨어 + `profile`의 기기 설정). **펌웨어가 들어 있으니 공유하지 마세요.**
2. 폰에 `YP-U5` 폴더를 만들고 `U5Data`의 내용(`Music`, `Playlists` ...)을 복사합니다. 다른 폴더를 쓰려면 앱 메뉴에서 바꿉니다.
3. `u5firmware.zip`과 APK를 폰에 복사하고 APK를 설치합니다.
4. 앱을 열어 모든 파일 접근 권한을 허용하고 `u5firmware.zip`을 고릅니다.

## 빌드
```powershell
$env:JAVA_HOME = "E:\Android\jdk-21.0.13.1+2"; $env:ANDROID_HOME = "E:\Android\Sdk"
E:\Android\gradle-8.9\bin\gradle.bat assembleDebug
```
NDK 28.2.13676358이 필요합니다. 결과: `app/build/outputs/apk/debug/app-debug.apk`

## 동작
- 화면을 꺼도 재생됩니다. 알림과 잠금 화면에 곡명, 재생 시간, 이전/재생/다음이 나옵니다.
- 미디어 버튼은 기기 버튼(OK, 좌, 우)을 누르는 것과 같습니다. 그래서 기기가 **재생 화면**에 있을 때만 맞게 동작하고, 메뉴 화면이나 잠금 상태에서는 그 화면의 버튼으로 동작합니다.
- 화면이 꺼져 있고 재생 중이 아니면 5초 뒤 상태를 저장하고 에뮬레이터를 멈춥니다.
- 곡을 넣거나 뺀 뒤에는 메뉴의 `껐다 켜기`를 누르거나 앱을 다시 켜면 목록이 갱신됩니다.
- 기기에서 지운 파일은 음악 폴더의 `.u5trash`로 옮겨집니다. 이름이 점으로 시작하는 파일은 기기에 보이지 않습니다.
