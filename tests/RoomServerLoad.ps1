# 이 PC에서 서버를 실행해 방을 채우고, 참가자가 받은 상태와 서버의 CPU·메모리를 표시합니다.
param(
    [string]$BuildDir = 'build/vs2022-x64-jolt',
    [Parameter(Mandatory)][string]$Content,
    [int]$Rooms = 16,
    [int]$Seconds = 40,
    # 0이면 모드별 원래 시간입니다.
    [int]$MatchSeconds = 0,
    # 서버가 쓸 논리 프로세서 수입니다. 느린 PC를 흉내 낼 때 지정합니다. 0이면 제한하지 않습니다.
    [int]$ServerThreads = 0,
    [int]$Port = 5055
)
$ErrorActionPreference = 'Stop'
$arguments = @('--host', '127.0.0.1', '--port', $Port, '--content', "`"$((Resolve-Path $Content).Path)`"")
if ($MatchSeconds) {
    $arguments += '--match-seconds', $MatchSeconds
}
$output = [IO.Path]::GetTempFileName()
$server = Start-Process "$BuildDir/hosts/server/Release/JellyGameServer.exe" $arguments -PassThru -NoNewWindow -RedirectStandardOutput $output
try {
    $all = [Environment]::ProcessorCount
    if ($ServerThreads) {
        $server.ProcessorAffinity = [IntPtr]([long][math]::Pow(2, $ServerThreads) - 1)
    }
    Start-Sleep 1
    $client = Start-Process "$BuildDir/Release/RoomServerLoad.exe" "127.0.0.1:$Port", $Rooms, $Seconds -PassThru -NoNewWindow
    $null = $client.Handle
    if ($ServerThreads) {
        $client.ProcessorAffinity = [IntPtr]([long][math]::Pow(2, $all) - [long][math]::Pow(2, $ServerThreads))
    }
    $samples = @()
    $clock = [Diagnostics.Stopwatch]::StartNew()
    $lastCpu = $server.TotalProcessorTime.TotalSeconds
    $lastTime = 0
    while (-not $client.WaitForExit(1000)) {
        $server.Refresh()
        if ($server.HasExited) {
            throw 'The server stopped during the test.'
        }
        $cpu = $server.TotalProcessorTime.TotalSeconds
        $time = $clock.Elapsed.TotalSeconds
        $samples += [pscustomobject]@{
            Cores = ($cpu - $lastCpu) / ($time - $lastTime); MB = $server.PrivateMemorySize64 / 1MB
            Threads = $server.Threads.Count; Handles = $server.HandleCount
        }
        $lastCpu = $cpu
        $lastTime = $time
    }
    # 입장과 투표를 뺀 측정 구간입니다.
    $measured = $samples | Select-Object -Last $Seconds
    $cores = $measured | Measure-Object Cores -Average -Maximum
    # 경기를 불러올 때 잠시 늘어나므로, 계속 느는지는 네 구간의 중앙값으로 봅니다.
    $quarter = [math]::Max(1, [math]::Floor($measured.Count / 4))
    $memory = 0..3 | ForEach-Object {
        $part = @($measured | Select-Object -Skip ($_ * $quarter) -First $quarter | Sort-Object MB)
        '{0:n0}' -f $part[[math]::Floor($part.Count / 2)].MB
    }
    'server CPU: {0:n2} cores on average, {1:n2} at most, of {2}' -f $cores.Average, $cores.Maximum, $(if ($ServerThreads) { $ServerThreads } else { $all })
    'server memory: {0} MB (median of each quarter), {1:n0} MB at most, {2} threads, {3} handles' -f ($memory -join ', '),
        ($measured | Measure-Object MB -Maximum).Maximum, $measured[-1].Threads, $measured[-1].Handles
    $problems = Select-String $output -Pattern 'error|failed|cancelled: (?!empty|player_left)|too many|no messages|refused|ignored'
    "server problems: $(@($problems).Count)"
    $problems | Select-Object -First 5 | ForEach-Object Line
    exit $client.ExitCode
} finally {
    if (-not $server.HasExited) {
        $server.Kill()
        $server.WaitForExit()
    }
    Remove-Item $output
}
