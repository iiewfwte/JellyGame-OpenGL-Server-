# JellyGame-OpenGL

Unity로 제작한 JellyGame을 C++17로 이식하는 프로젝트입니다. Windows x64는 GLFW와 OpenGL 3.3 Core를 사용하고, Android는 SDL3와 Vulkan을 사용합니다. 두 앱은 게임 규칙·맵·UI·오디오 데이터와 C++ 런타임을 공유합니다. [소스 구조](docs/컴파일_소스_분석_보고서.md) · [파일별 상세 분석](docs/컴파일_소스_상세_분석.md) · [이식 계획](docs/소스_이식_계획.md)

## 현재 개발 상태

**2026년 12월 24일 · 전용 서버**　`JellyGameServer`가 여러 방의 경기를 판정하며 앱과 브라우저가 웹소켓으로 접속합니다. [**진행 현황**](docs/서버_클라이언트_진행_현황.md) · [실행 방법](docs/전용_서버_3단계_접속과_경기_구현_및_검증.md#실행-방법) · [웹 접속 규격](docs/웹_접속_규격_1단계_구현_및_검증.md) · 앱에서 방 열기 [Windows](docs/앱_서버_내장_3단계_구현_및_검증.md) · [Android](docs/앱_서버_내장_4단계_Android_구현_및_검증.md) · [서버 PC 운영과 부하 시험](docs/서버_PC_운영과_부하_시험_5단계.md)

**2026년 12월 23일 · C++ 공통 코어**　9단계 WASM 빌드와 Firefox 재생을 검증했습니다. 다음 작업은 10단계에서 네이티브와 WASM의 초콜릿 접촉 이벤트 차이를 추적하고 웹 싱글플레이 전환을 검증하는 것입니다. 실제 JellyPang·JellyGameWeb 연동은 6·8단계에 남아 있습니다.

[앱·코어 구현 계획](docs/CPP_공통_게임_코어/CPP_공통_게임_코어_기반_Windows_Android_앱_및_코어_구현_계획.md) · [앱·웹·서버 통합 계획](docs/CPP_공통_게임_코어/CPP_공통_게임_코어_기반_앱_웹_서버_통합_및_단계별_개발_계획.md) · [재생 예제와 JSON 스키마](tests/fixtures/core/README.md)

| 공통 코어 단계 | 구현 및 검증 결과 | 확인할 범위 |
| --- | --- | --- |
| [1~3 · 코어 분리](docs/CPP_공통_게임_코어/CPP_공통_게임_코어_1_3단계_구현_및_검증.md) | 그래픽 없이 Jolt 전체 맵을 재생하고 Windows에서 저장된 상태를 표시했습니다. | Android에서 같은 파일의 화면과 재진입 비교 |
| [4 · 다중 플레이어](docs/CPP_공통_게임_코어/CPP_공통_게임_코어_4단계_구현_및_검증.md) · [5 · 모드 판정](docs/CPP_공통_게임_코어/CPP_공통_게임_코어_5단계_구현_및_검증.md) | 한 월드에서 두 명의 입력과 접촉을 처리합니다. 클래식·잡아먹기·서바이벌·색채우기의 순위와 종료를 시험했습니다. | 실제 참가자와 네 모드의 결과 대조 |
| [6 · 앱 호스트](docs/CPP_공통_게임_코어/CPP_공통_게임_코어_6단계_앱_구현_및_검증.md) | [역할별 세션](docs/CPP_공통_게임_코어/CPP_공통_게임_코어_6_1단계_구현_및_검증.md)과 ONLINE 메뉴를 연결했습니다. [120경기 반복 시험](docs/CPP_공통_게임_코어/CPP_공통_게임_코어_6단계_안정화_및_검증.md)에서 양쪽 결과가 일치했습니다. [S22 한 대의 모의 방](docs/CPP_공통_게임_코어/CPP_공통_게임_코어_6단계_S22_실기기_검증.md)에서 직접 연결·중계 전환을 검증했습니다. | 별도 기기 간 LAN과 웹 혼합 방 |
| [7 · 전용 호스트](docs/CPP_공통_게임_코어/CPP_공통_게임_코어_7단계_전용_호스트_구현_및_검증.md) · [8 · IPC](docs/CPP_공통_게임_코어/CPP_공통_게임_코어_8단계_전용_호스트_IPC_연동_및_검증.md) | Linux와 Windows 교차 빌드에서 [두 명 입력](tests/fixtures/core/headless-replay.json)을 재생했습니다. Firefox 시험 페이지 4개와 모의 서버로 두 방의 재시작·장애 격리를 확인했습니다. | 실제 서버에서 호스트 배정·회수와 웹 두 명의 완주 |
| [9 · WASM](docs/CPP_공통_게임_코어/CPP_공통_게임_코어_9단계_WASM_빌드_및_검증.md) | Node와 Firefox에서 7,500틱 경기를 각각 두 번 재생해 월드 재생성 결과가 일치했습니다. | Linux와 WASM의 첫 이벤트 차이인 4,370~4,371틱 `ChocolateExit` 조사 |

전용 호스트와 WASM 시험에는 [판정용 콘텐츠 35개](tests/fixtures/core/content-manifest.txt)가 필요합니다. 9단계에서 경기 도중 생성기가 사용하는 충돌 메시를 추가했습니다. 이전 목록으로 구성한 시험 폴더도 갱신해야 합니다. Windows Jolt 빌드의 `--host-replay`로 키보드 한 명과 저장 입력 한 명을 함께 실행할 수 있습니다.

### Unity 소스 이식과 Android 성능

Windows와 Android에서 기본 싱글플레이의 타이틀, 전체 맵, 성공·실패와 재시작이 연결되어 있습니다. 소스 이식 계획의 11단계 구현을 Windows Release와 Android 10·17 에뮬레이터에서 검증했고, 갤럭시 S22 ARM64 계측 빌드에서도 화면·조작과 결과·재시작을 확인했습니다. S22의 전체 맵 재생에서는 Windows와 다른 흡수 이벤트와 점수가 재현됐습니다. 저사양 ARM64 실기기 성능 검증과 12단계 배포 검증이 남아 있습니다. 무한 시간·무한 스테이지·멀티플레이어 .io 모드는 확장 계획에 있습니다. [이식 진행 상황](docs/소스_이식_계획.md#현재-진행-상황) · [S22 실기기 검증](docs/11단계_재개_기록.md#2026-12-07-갤럭시-s22-실기기-검증) · [확장 계획](docs/게임_시스템_확장_계획.md)

Android Vulkan에 월드 컬러 포맷, 그림자 해상도, 미니맵과 Bloom 최적화를 반영했습니다. S22 20분 교차 검증에서 통합판의 종료 배터리 온도는 기존판보다 4.0°C·4.6°C 낮았고, 후반의 같은 Lv.2 구간은 양쪽 모두 약 59.7 FPS였습니다. 흰 구형 사탕의 모델이 강체 회전을 따라가도록 Windows와 Android를 수정하고 S22에서 직접 굴려 확인했습니다. 이후 수동 플레이에서 관측한 그림자 깜빡임의 원인은 조사 중입니다. [렌더링 교차 검증](docs/S22_기준_계측과_성장_검증_기록.md#12월-20일-s22-lv2-렌더링-통합-20분-교차-검증) · [사탕 굴림과 그림자 깜빡임](docs/S22_기준_계측과_성장_검증_기록.md#12월-21일-s22-흰-사탕-굴림과-그림자-깜빡임)

## 새 PC에서 GitHub 저장소로 빌드하고 실행하기

기존 PC의 `build` 폴더와 Unity 원본 프로젝트는 필요하지 않습니다. 저장소의 `Simulation.zip`에서 게임 데이터를 한 번 꺼낸 뒤, 원하는 플랫폼의 빌드 절차를 따릅니다. 처음 빌드할 때는 외부 라이브러리를 내려받을 인터넷 연결이 필요합니다.

### 공통 준비

Windows PowerShell에서 Git과 `tar.exe`를 사용합니다. 일부 맵 파일의 경로가 길어지면 Windows에서 파일을 읽지 못할 수 있으므로 `C:\dev`처럼 짧은 영문 경로에서 저장소를 받습니다. 이미 저장소를 받았다면 저장소 루트에서 압축 해제 명령부터 실행합니다.

```powershell
git clone https://github.com/hun1hun1/JellyGame-OpenGL.git
Set-Location .\JellyGame-OpenGL
```

`Simulation.zip`에는 5단계 당시의 실행 파일과 DLL도 들어 있습니다. 아래 명령은 현재 소스로 빌드한 앱에서 사용할 `content` 폴더만 추출합니다.

```powershell
$package = '.\build\stage6-20261203\release-package'
New-Item -ItemType Directory -Force -Path $package | Out-Null
tar.exe -xf .\Simulation.zip -C $package content/
Get-ChildItem "$package\content" -Name
```

`content` 바로 아래에 `play.json`, `presentation.json`, `map-assets.json`과 `data`, `play`, `source`, `ui`, `visual` 폴더가 보이면 준비가 끝납니다. 이후 명령은 모두 저장소 루트에서 실행합니다.

### Windows x64 빌드 및 실행

Visual Studio 2022의 **C++를 사용한 데스크톱 개발**, CMake 3.21 이상, vcpkg를 설치합니다. `cmake`를 실행할 수 있는 PowerShell에서 `VCPKG_ROOT`를 `vcpkg.exe`가 있는 폴더로 지정합니다. 아래 예시 경로는 PC에 맞게 바꿉니다.

```powershell
$env:VCPKG_ROOT = 'C:\dev\vcpkg'
cmake --preset vs2022-x64
cmake --build --preset vs2022-x64-release
& .\build\vs2022-x64\Release\JellyGameOpenGL.exe --stage5-play '.\build\stage6-20261203\release-package\content'
```

타이틀이 표시되면 아무 키를 누르고 메인 메뉴에서 **Start**를 선택합니다. 실행 파일을 더블클릭해 바로 시작하려면 추출한 `content` 폴더를 `build\vs2022-x64\Release\content`로 복사합니다.

게임 창을 열지 않고 맵, UI, 오디오와 게임 진행을 검증하려면 위 실행 명령의 `--stage5-play`를 `--stage5-verify`로 바꿉니다. 검증에 성공하면 종료 코드가 `0`입니다.

### VS Code에서 구성 및 빌드

VS Code에서 프로젝트 폴더를 열고 CMake Tools 명령 **CMake: Select Configure Preset**에서 **Visual Studio 2022 x64**를, **CMake: Select Build Preset**에서 **Visual Studio 2022 x64 Release**를 선택합니다. VS Code를 시작하기 전에 `VCPKG_ROOT`를 설정하거나 Git에서 제외하는 `CMakeUserPresets.json`에 PC별 경로를 지정합니다.

프리셋의 출력 폴더는 `build/vs2022-x64`입니다. `build` 아래에는 Unity 실행용 데이터와 비교 이미지도 들어 있으므로, VS Code에서 전체 `build` 폴더를 지우는 메뉴를 실행하기 전에 대상 경로를 확인합니다.

Windows 기본 구성은 PhysX를 사용합니다. Windows에서도 Jolt를 사용하려면 `JELLYGAME_USE_JOLT=ON`을 설정하고 `STAGE7_DEPENDENCIES`에 `JoltPhysics-5.7.0`의 상위 폴더를 지정합니다. Android 빌드 스크립트가 이 소스를 내려받은 경우 상위 폴더는 `build/stage7`입니다. 전체 맵 재생 테스트를 등록하려면 `JELLYGAME_STAGE9_CONTENT`에 위에서 추출한 `content` 경로를 지정합니다. [Jolt 구성과 검증](docs/9단계_검증_기록.md#다시-실행하는-방법)

### Android APK 빌드 및 실행

[공통 준비](#공통-준비)만 마치면 Windows 빌드를 건너뛸 수 있습니다. JDK 17과 Android SDK의 Platform 36, Build Tools 36.0.0, Platform Tools, NDK `30.0.16248370`, CMake `4.1.2` 및 Ninja를 준비합니다. `JAVA_HOME`과 `ANDROID_HOME`은 실제 설치 경로로 지정합니다.

```powershell
$env:JAVA_HOME = 'C:\Program Files\Java\jdk-17'
$env:ANDROID_HOME = "$env:LOCALAPPDATA\Android\Sdk"
& .\android\stage7\Build.ps1
```

`Build.ps1`은 기본 경로에서 추출한 `content`를 읽고 Gradle과 SDL3, Jolt 등 의존성을 `build/stage7`에 내려받습니다. 다른 위치에 추출했다면 `-Content`에 `play.json`이 있는 폴더를 지정합니다.

빌드가 끝나면 Android 10(API 29) 이상과 Vulkan 1.1을 지원하는 기기 또는 에뮬레이터 한 대를 연결해 Debug APK를 설치하고 실행합니다. 실기기에서는 USB 디버깅을 허용합니다.

```powershell
$adb = "$env:ANDROID_HOME\platform-tools\adb.exe"
& $adb install -r .\build\stage10\JellyGameAndroidStage10-debug.apk
& $adb shell am start -n com.jellygame.stage7/.JellyGameActivity
```

## Android 앱 빌드와 검증

Android 앱은 API 29 이상과 Vulkan 1.1을 요구하며, 게임 실행용 ARM64와 에뮬레이터용 x86_64를 빌드할 수 있습니다. APK에는 공용 맵·UI·오디오와 Android용 SPIR-V 셰이더가 함께 들어갑니다. [SDK 준비 및 APK 빌드](android/stage7/README.md) · [Android 10·17 에뮬레이터 검증](docs/11단계_재개_기록.md#android-가상-기기-검증)

[모바일 발열 해소 계획](docs/모바일_발열_해소_계획.md)에 수동 30 FPS와 선택형 자동 성능 조절을 반영했습니다.

- 12월 15~16일 S22에서 Unity와 C++ Vulkan을 빌드별 20분씩 Lv.1 시작 위치 2회, 자연 성장 3회 비교했습니다. [12월 17일 로그 재분석](docs/S22_기준_계측과_성장_검증_기록.md#12월-17일-자연-성장-로그-재분석)에서 C++ 자연 성장 2·3회차 후반의 표시율 하락은 Lv.2에서 두드러졌습니다. [지속 발열과 표시 지연의 원인 후보](docs/모바일_발열_해소_계획.md#s22-vulkan-발열-및-표시-지연-원인-후보)는 아직 검증 중입니다.
- 12월 18~19일 S22 C++ Vulkan에서 동일 Lv.2 체크포인트로 병목을 계측하고 Cloth 제약, Jolt 접촉, 동적 메시 전송, 프레임 제한기, 젤리 AI 이웃 검사를 개선했습니다. 최적화 전후 20분씩 비교한 한 쌍에서 전체 Lv.2 표시 간격 P99는 33.47→16.75ms였습니다. 두 실행의 공통 `SEVERE` 구간에서는 실제 표시율이 59.18→58.31 FPS, P99가 16.75→33.50ms였습니다. 최적화 후 지연은 마지막 재생에 집중됐으며 원인과 반복 재현 여부는 미확인입니다. [S22 최적화 및 장시간 결과](docs/S22_기준_계측과_성장_검증_기록.md#12월-19일-s22-lv2-최적화-전후-검증)
- S8에서는 API 28·Vulkan 1.0 시험 APK로 게임 진입·재시작과 수동 30·60 FPS 단기 성능을 확인했습니다.

[S22 Lv.1 2회차](docs/S22_기준_계측과_성장_검증_기록.md#12월-16일-s22-lv1-시작-위치-20분-비교-2회차) · [자연 성장 3회 종합](docs/S22_기준_계측과_성장_검증_기록.md#s22-lv2-자연-성장-13회차-종합) · [S8 단기 계측](docs/S8_실기기_호환성_조사.md#12월-14일과-15일-s8-vulkan-단기-계측) · [기기별 비교 계측 계획](docs/모바일_비교_계측_계획.md)

11단계 Android 시험 APK와 검증 로그는 시험 환경의 로컬 `build/` 산출물입니다. [11단계 검증 기록과 시험 APK](docs/11단계_재개_기록.md#android-빌드)

## 5단계 타이틀과 게임 실행

[공통 준비](#공통-준비)에서 추출한 데이터로 실행합니다. Unity에서 직접 내보낸 경우 `$data`를 `.\build\unity-export\Stage 4 화면`으로 바꿉니다.

```powershell
$exe = '.\build\vs2022-x64\Release\JellyGameOpenGL.exe'
$data = '.\build\stage6-20261203\release-package\content'
& $exe --stage5-play $data
```

아무 키로 로딩을 시작하고, 메인 메뉴에서 **Start**를 클릭합니다. 프롤로그 그림 세 장이 각각 멈춘 뒤 키를 한 번씩 누르면 게임이 시작됩니다. 게임에서 `Esc`로 설정을 열고 닫거나 우측의 물음표로 도움말을 열 수 있습니다. 설정과 결과에서 **다시 하기**를 누르면 새 판이 시작됩니다. 게임이나 결과에서 `Tab`을 누르면 **타이틀로**와 **게임 종료** 메뉴가 열립니다.

실행 파일 옆에 5단계까지 추출한 데이터를 `content` 폴더로 두면 실행 인수 없이 타이틀로 들어갑니다. 개발 폴더에서도 기존 추출 위치를 자동으로 찾습니다. [5단계 에셋 생성 및 검증](tools/unity-export/README.md#5단계-화면과-오디오)

## 4단계 게임 화면 실행

저장소 루트의 PowerShell에서 실행합니다.

```powershell
$exe = '.\build\vs2022-x64\Release\JellyGameOpenGL.exe'
$data = '.\build\unity-export\Stage 4 화면'
& $exe --stage4-play $data
```

2단계의 조작 키에 더해 `F6`으로 직교·원근 투영을 전환하고, `F8`으로 렌즈 왜곡을 미리 볼 수 있습니다. 고정 카메라 비교 화면은 `--view idle --capture <PNG 경로>`로 저장하며, 같은 폴더에 `*.minimap.png`를 함께 생성합니다. [원본 Unity 데이터 추출과 화면 비교](tools/unity-export/README.md#4단계-게임-화면)

## 3단계 전체 맵 실행

저장소 루트에서 다음 명령을 실행합니다.

```powershell
$exe = '.\build\vs2022-x64\Release\JellyGameOpenGL.exe'
$data = '.\build\unity-export\Stage 3 전체 맵'
& $exe --stage3-play $data
```

아래 2단계와 같은 키로 조작합니다. 전체 맵에서는 젤리가 순찰·배회하고, 네 소환기가 주기적으로 젤리를 생성합니다. `--trace <CSV 경로>`를 주면 순찰·배회, 소환, 환경 접촉과 흡수 이벤트를 기록합니다. 전체 맵 데이터 생성 및 자동 검증은 [Unity 에셋 내보내기](tools/unity-export/README.md#3단계-전체-맵)에 있습니다.

## 2단계 플레이 실행

저장소 루트에서 다음 명령을 실행합니다.

```powershell
$exe = '.\build\vs2022-x64\Release\JellyGameOpenGL.exe'
$data = '.\build\unity-export\Stage 2 플레이'
& $exe --stage2-play $data
```

| 입력 | 동작 |
| --- | --- |
| `WASD` 또는 방향키 | 카메라 기준으로 이동합니다. |
| `Space` | 점프합니다. 젤리와 부딪히면 흡수를 시작합니다. |
| `P` | 일시정지 또는 재개합니다. |
| `R`, 숫자 `1`∼`5` | 원본의 색·레벨 리셋과 레벨 지정 경로를 실행합니다. |
| `O` | 테스트 입력입니다. 저울이 읽는 색과 레벨을 목표값으로 설정합니다. |
| `Enter`, `F5`, `Esc` | 결과에서 재시작, 즉시 재시작, 창 닫기에 사용합니다. |

저울을 직접 시험하려면 `& $exe --stage2-play $data --checkpoint scale`로 실행한 뒤 저울 위에서 `O`를 누릅니다. `--trace <CSV 경로>`로 이벤트를 기록할 수 있습니다.

## 저울 클리어 판정

저울판이 끝까지 눌리고 플레이어가 접촉을 유지하는 동안, 판정 색과 현재 레벨이 목표 색 및 목표 레벨과 동시에 일치하면 성공합니다. 목표에 도달한 뒤 색이나 레벨이 바뀌면 저울은 갱신된 값을 사용합니다. 성공 판정 시점의 경과 시간이 120초 이하면 별 3개, 초과하면 별 2개입니다.

일반적인 색 변화에서는 약 0.5초의 보간이 끝난 다음 업데이트에 판정 색이 갱신됩니다. 그전에는 HUD나 모델에 보이는 색과 저울이 읽는 색이 다를 수 있습니다. 흰 젤리를 흡수하면 판정 색이 즉시 흰색으로 초기화됩니다.

`O`는 저울 밖에서도 판정 색과 현재 레벨을 목표값으로 설정합니다. 이 입력으로 바뀐 값은 다음 색·레벨 갱신이나 세션 초기화 전까지 판정에 쓰일 수 있습니다. `O`를 눌러도 모델의 색과 크기는 직접 바뀌지 않습니다. [Unity 기준 빌드 기록](docs/Unity_기준_빌드_기록.md)

## 1단계 테스트 씬 실행

Unity 샘플 데이터를 내보내고 Windows x64 Release를 빌드한 뒤 저장소 루트에서 실행합니다.

```powershell
& '.\build\vs2022-x64\Release\JellyGameOpenGL.exe' --stage1-sample '.\build\unity-export\Stage 1 데이터'
```

테스트 씬에서 `P`는 게임 시계를 일시정지하거나 재개하고, `Esc`는 창을 닫습니다. 추출·빌드·검증 명령은 [Unity 에셋 내보내기](tools/unity-export/README.md)에 있습니다.
