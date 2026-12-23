# 서버 PC 운영과 부하 시험 5단계

**2026년 12월 24일**　`JellyGameServer`를 서버 PC에서 계속 실행하는 방법을 정하고, 방 16개에 64명이 접속한 최대 부하를 측정했습니다. **시험한 PC에서는 64명이 끊김 없이 경기했습니다.** 먼저 부족해질 자원은 CPU가 아니라 네트워크입니다.

서버 PC는 Windows x64로 가정했습니다. 실제 서버 PC에서는 아직 실행하지 않았습니다.

## 서버 PC에 설치

1. 한 폴더에 아래 파일을 모읍니다. 예: `C:\JellyGameServer`

   | 파일 | 가져올 위치 |
   | --- | --- |
   | `JellyGameServer.exe` | `build/vs2022-x64-jolt/hosts/server/Release` |
   | `RunServer.ps1` | [hosts/server](../hosts/server/RunServer.ps1) |
   | `content` 폴더 | 게임 데이터. 약 182MB |

2. [Visual C++ 재배포 패키지 x64](https://learn.microsoft.com/cpp/windows/latest-supported-vc-redist)를 설치합니다.
3. 관리자 PowerShell에서 접속 포트를 열고 절전을 끕니다.

   ```powershell
   New-NetFirewallRule -DisplayName 'JellyGame Server' -Direction Inbound -Protocol TCP -LocalPort 5000 -Action Allow
   powercfg /change standby-timeout-ac 0
   ```

4. 서버를 실행합니다. 화면에 표시된 주소로 앱과 웹이 접속합니다.

   ```powershell
   powershell -ExecutionPolicy Bypass -File C:\JellyGameServer\RunServer.ps1
   ```

PC를 켤 때 자동으로 시작하려면 관리자 PowerShell에서 한 번 등록합니다. 서버는 권한이 제한된 `LOCAL SERVICE` 계정으로 실행됩니다.

```powershell
$action = New-ScheduledTaskAction -Execute 'powershell.exe' -Argument '-NoProfile -ExecutionPolicy Bypass -File C:\JellyGameServer\RunServer.ps1'
$settings = New-ScheduledTaskSettingsSet -ExecutionTimeLimit 0 -AllowStartIfOnBatteries
$account = New-ScheduledTaskPrincipal -UserId 'LOCAL SERVICE' -LogonType ServiceAccount
Register-ScheduledTask -TaskName 'JellyGameServer' -Action $action -Trigger (New-ScheduledTaskTrigger -AtStartup) -Settings $settings -Principal $account
```

## 운영

| 할 일 | 방법 |
| --- | --- |
| 상태 확인 | 브라우저에서 `http://<서버 주소>:5000/api/rooms`를 엽니다. 방마다 단계와 인원이 나옵니다. |
| 종료 | 실행 창에서 `Ctrl+C`를 누릅니다. 진행 중인 경기는 결과 없이 취소됩니다. |
| 비정상 종료 | 5초 뒤 자동으로 다시 실행합니다. 진행 중이던 경기와 방은 사라집니다. |
| 로그 | `logs/server-날짜.log`에 입장, 퇴장, 경기, 오류가 남습니다. 30일이 지나면 지웁니다. 재시작한 시각은 `logs/restarts.log`에 남습니다. |
| 새 버전 적용 | 서버를 종료하고 `JellyGameServer.exe`와 `content`를 바꾼 뒤 다시 실행합니다. |

포트, 데이터 위치, 로그 위치와 보관 기간은 `RunServer.ps1`의 `-Port`, `-Content`, `-Logs`, `-KeepDays`로 바꿉니다. 로그에는 참가자 닉네임이 포함됩니다.

## 부하 시험 결과

서버와 가상 참가자를 같은 PC(Ryzen 5 5600X, 12스레드, 메모리 32GB)에서 실행했습니다. 참가자는 방마다 4명이며 초당 약 50회 이동과 점프를 보냈습니다. 방들은 네 모드를 고르게 나누어 진행했습니다.

| 조건 | 서버 CPU 평균 | 상태 간격 99% / 최대 | 100ms 초과 | 응답 시간 99% |
| --- | --- | --- | --- | --- |
| 방 1개, 4명, 25초 | 코어 0.05개 | 61 / 61ms | 없음 | 0.2ms |
| 방 8개, 32명, 25초 | 0.26개 | 61 / 65ms | 없음 | 0.4ms |
| 방 16개, 64명, 25초 | 0.66개 | 61 / 62ms | 없음 | 0.5ms |
| 방 16개, 64명, 160초, 모드별 원래 시간 | 0.84개 | 63 / 125ms | 163,396회 중 16회 | 2.4ms |
| 방 16개, 서버를 2스레드로 제한 | 0.64개 | 63 / 107ms | 26,776회 중 4회 | 2.6ms |
| 방 16개, 서버를 1스레드로 제한 | 0.48개 | 70 / 124ms | 26,852회 중 40회 | 41ms |

상태는 50ms마다 보냅니다. 모든 조건에서 접속 끊김, 경기 취소와 서버 오류가 없었습니다. 경기 진행은 실제 시간보다 최대 28ms 늦었습니다.

### 반복 경기와 메모리

방 16개에서 15초 경기를 10분 동안 반복했습니다. 333경기를 오류 없이 마쳤고 상태 간격은 361,079회 중 4회만 100ms를 넘었습니다(최대 101ms).

서버 메모리를 네 구간으로 나눈 중앙값은 480, 526, 517, 494MB로 계속 늘지 않았습니다. 여러 방이 동시에 맵을 불러올 때는 최대 802MB까지 썼으므로 서버 PC에 메모리 여유를 2GB 이상 두는 것을 권합니다.

### 네트워크 사용량

| 모드 | 한 사람이 받는 양 | 압축할 경우 |
| --- | --- | --- |
| 클래식, 잡아먹기 | 3.6Mbps | 1.0Mbps |
| 색채우기 | 3.3Mbps | 0.9Mbps |
| 서바이벌 | 1.1Mbps | 0.2Mbps |

- 64명이 모두 클래식을 하면 서버에서 약 **230Mbps**가 나갑니다. 서버 PC는 유선 기가비트로 연결해야 합니다.
- 인터넷에 공개하면 업로드 회선이 먼저 부족해집니다. 예를 들어 업로드가 100Mbps이면 클래식 참가자는 약 25명까지입니다.
- 지금은 웹소켓 압축이 꺼져 있습니다. 압축값은 실제 상태 메시지를 따로 deflate로 압축해 계산했으며, 서버에서 압축할 때의 CPU 부담은 재지 않았습니다.

### 최대 인원

방 16개, 방마다 4명인 기본값을 유지합니다. CPU에는 여유가 있지만 이보다 많은 방은 시험하지 않았습니다.

### 다시 측정하기

```powershell
powershell -ExecutionPolicy Bypass -File tests\RoomServerLoad.ps1 -Content <content 폴더> -Rooms 16 -Seconds 160
```

`-ServerThreads 2`는 서버의 CPU를 제한하고, `-MatchSeconds 15`는 경기를 짧게 반복합니다. 다른 PC의 서버에는 `RoomServerLoad.exe <주소:포트> <방 수> <초>`로 접속합니다. 이때 서버의 CPU와 메모리는 표시되지 않습니다.

## 바뀐 코드

- [ServerMain.cpp](../hosts/server/ServerMain.cpp): 날짜별 로그를 쓰는 `--log <폴더>` 옵션을 추가했습니다. 시작 실패도 기록합니다.
- [RunServer.ps1](../hosts/server/RunServer.ps1): 서버를 실행하고 비정상 종료 시 다시 시작합니다.
- [RoomServerLoad.cpp](../tests/RoomServerLoad.cpp), [RoomServerLoad.ps1](../tests/RoomServerLoad.ps1): 부하 시험 도구입니다. 시간이 오래 걸려 자동 시험에는 넣지 않았습니다.

방과 경기 처리 코드는 바꾸지 않았습니다. Windows의 등록된 시험 29개가 모두 통과했습니다. 서버 강제 종료 후 재시작, `Ctrl+C` 종료와 포트 충돌 기록도 확인했습니다.

## 확인하지 못한 범위

- 실제 서버 PC에서의 실행, 위의 방화벽과 자동 시작 등록. 이 PC의 설정을 바꾸지 않으려고 명령의 인자만 확인했습니다.
- 여러 PC와 휴대폰이 실제 네트워크로 동시에 접속하는 부하, 네트워크 지연과 손실
- 며칠 이상의 연속 실행
- HTTPS 웹 페이지에서의 접속. 서버는 WSS를 지원하지 않으므로 인증서를 처리하는 프록시가 필요하며, 웹 주소가 정해지는 2단계에서 구성합니다.
- 인터넷 공개에 필요한 접속 인증과 과도한 접속 차단
