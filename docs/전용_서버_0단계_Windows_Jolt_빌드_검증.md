# 전용 서버 0단계 · Windows Jolt 빌드 검증

**2026년 12월 23일 · 커밋 `1302ca1`**　서버 개발을 시작하기 전의 기준 결과입니다. Visual Studio 2022로 Windows x64 Release를 Jolt 구성으로 빌드했고, 등록된 테스트 21개가 모두 통과했습니다. 소스 코드는 변경하지 않았습니다.

## 환경

| 항목 | 사용한 값 |
| --- | --- |
| 컴파일러 | Visual Studio 2022 Community, MSVC 19.44.35211 |
| CMake | 3.31.6 (Visual Studio 포함) |
| vcpkg | [vcpkg-configuration.json](../vcpkg-configuration.json)의 기준 커밋 `28e5bf8` |
| Jolt | 5.7.0, [Build.ps1](../android/stage7/Build.ps1)에 기록된 SHA-256과 일치 |
| 콘텐츠 | `Simulation.zip`의 `content`, [판정용 파일 목록](../tests/fixtures/core/content-manifest.txt) 누락 없음 |
| Python | 3.13.5 (전용 호스트 프로세스·IPC 테스트에 사용) |

Visual Studio에 포함된 vcpkg는 사용할 수 없었습니다. 스크립트가 기준 커밋의 포트보다 오래되어 `glm` 설치 중 `Operation REMOVE_DUPLICATES not recognized` 오류가 발생했습니다. 기준 커밋의 vcpkg를 `build/tools/vcpkg`에 받아 해결했습니다.

## 다시 실행하는 방법

저장소 루트의 PowerShell에서 실행합니다. `cmake`와 `ctest`는 Visual Studio 2022 개발자 PowerShell에서 바로 사용할 수 있습니다. Jolt 압축 파일은 `build/stage7`에, 콘텐츠는 [README의 공통 준비](../README.md#공통-준비)에 따라 풀어 둡니다.

```powershell
git clone https://github.com/microsoft/vcpkg build/tools/vcpkg
git -C build/tools/vcpkg checkout 28e5bf83bbb7b48c379731f2d5b379b11f87dcc4
.\build\tools\vcpkg\bootstrap-vcpkg.bat -disableMetrics

$env:VCPKG_ROOT = "$PWD\build\tools\vcpkg"
$dependencies = "$PWD/build/stage7".Replace('\', '/')
$content = "$PWD/build/stage6-20261203/release-package/content".Replace('\', '/')
cmake --preset vs2022-x64 -B build/vs2022-x64-jolt -DJELLYGAME_USE_JOLT=ON -DBUILD_TESTING=ON `
    -DJELLYGAME_REQUIRE_REPLAY=ON "-DSTAGE7_DEPENDENCIES=$dependencies" "-DJELLYGAME_STAGE9_CONTENT=$content"
cmake --build build/vs2022-x64-jolt --config Release --parallel
ctest --test-dir build/vs2022-x64-jolt -C Release -j 6 --output-on-failure
```

## 결과

| 범위 | 테스트 | 결과 |
| --- | --- | --- |
| 규칙·입력·프로토콜 | `StageOneRuntime`, `StageTwoRules`, `StageThreeRules`, `StageFourMotion`, `SessionInput`, `CoreProtocol` | 6개 통과 |
| 전체 맵·코어 | `StageNineFullMap`, `ClassicHostReplay`, `ModeRules`, `MultiplayerWorld`, `CoreReplay` | 5개 통과 |
| 전용 호스트 | `HeadlessReplay`, `HeadlessProcess`, `HeadlessIpc` | 3개 통과 |
| 세션·온라인 | `ConnectionRouter`, `SessionSoak`, `OnlineGame`, `ClientSessionController`, `WorldView`, `MultiplayerSession`, `PlaybackCadence` | 7개 통과 |

`JellyGameHeadless`는 이번에 Visual Studio로 빌드한 Windows 실행 파일로 시험했습니다. 이전 기록은 MinGW 교차 빌드를 Wine에서 실행한 결과였습니다.

`JellyGameOpenGL.exe --stage5-play`를 10초간 실행해 창이 응답하고 종료 코드 0으로 닫히는 것을 확인했습니다. 플레이와 화면 내용은 확인하지 않았습니다.

## 확인하지 못한 범위

- `HeadlessWebRoom`은 이 PC에 Node.js가 없어 등록되지 않았습니다.
- 온라인 테스트는 모의 서버와 `127.0.0.1`을 사용합니다. 실제 서버와 다른 기기의 접속은 확인하지 않았습니다.
- Unity 기준 빌드와의 화면·동작 대조와 Android 빌드는 수행하지 않았습니다.
