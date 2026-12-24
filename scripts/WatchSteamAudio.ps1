# Optional per-user watcher. See docs/browser-touch-streaming.md before running.
[CmdletBinding()]
param([string]$LogDirectory = "$env:ProgramFiles\Apollo\config\logs")

function Get-SteamAudioEvent([string]$Line, [string]$Endpoint) {
    if ($Line -notmatch '^\[\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d{3}\]: Info: (.+)$') { return }
    $message = $Matches[1]
    if ($message -match '^Selected audio sink: virtual-[^{}]+(\{.+\})$' -and $Matches[1] -eq $Endpoint) {
        return 'Start'
    }
    if ($message -match '^Restoring (retained )?audio state after terminal app end\.$') {
        return 'Restore'
    }
}

function Read-SteamAudioEvent([IO.StreamReader]$Reader, [string]$Endpoint) {
    $latest = $null
    while (!$Reader.EndOfStream) {
        $eventName = Get-SteamAudioEvent ($Reader.ReadLine()) $Endpoint
        if ($eventName) { $latest = $eventName }
    }
    return $latest
}

function Update-SteamAudioState([hashtable]$State, [string]$EventName, [long]$NowMs) {
    if ($EventName -eq 'Start') {
        $State.RestoreAt = $null
        if (!$State.Active) {
            $State.Active = $true
            return 'Start'
        }
    }
    if (!$State.Active) { return }
    if ($EventName -eq 'Restore' -and $null -eq $State.RestoreAt) {
        $State.RestoreAt = $NowMs + 2000
    }
    if ($null -ne $State.RestoreAt -and $NowMs -ge $State.RestoreAt) {
        $State.Active = $false
        $State.RestoreAt = $null
        return 'Restore'
    }
}

function Watch-SteamAudio {
    $ErrorActionPreference = 'Stop'
    $session = (Get-Process -Id $PID).SessionId
    if (!$session) { throw 'Run this in the interactive user session.' }
    $helper = Join-Path $PSScriptRoot 'StreamAudio.ps1'
    if (!(Test-Path -LiteralPath $helper -PathType Leaf)) { throw 'Missing StreamAudio.ps1' }
    $devices = @(Get-PnpDevice -Class AudioEndpoint -PresentOnly | Where-Object {
        $_.Status -eq 'OK' -and $_.FriendlyName -like '*Steam Streaming Speakers*' -and
        $_.InstanceId -like 'SWD\MMDEVAPI\{0.0.0.00000000}.*'
    })
    if ($devices.Count -ne 1) { throw 'Expected one active Steam Streaming Speakers output.' }
    $endpoint = $devices[0].InstanceId.Split('\')[-1]
    $mutex = [Threading.Mutex]::new($false, 'Local\VibepolloSteamWatch')
    try { $owned = $mutex.WaitOne(0) }
    catch [Threading.AbandonedMutexException] { $owned = $true }
    if (!$owned) { $mutex.Dispose(); return }

    $clock = [Diagnostics.Stopwatch]::StartNew()
    $state = @{ Active = $false; RestoreAt = $null }
    $reader = $null
    $path = $null
    $lastHost = 0
    try {
        while ($true) {
            $process = Get-Process -Name sunshine -ErrorAction SilentlyContinue |
                Where-Object SessionId -eq $session | Select-Object -First 1
            $eventName = $null
            if ($lastHost -and $lastHost -ne $process.Id) {
                $eventName = 'Restore'
                if ($reader) { $reader.Dispose(); $reader = $null }
            }
            $lastHost = [int]$process.Id
            if ($process -and (Test-Path -LiteralPath $LogDirectory -PathType Container)) {
                $log = Get-ChildItem -LiteralPath $LogDirectory -Filter 'sunshine-*.log' -File |
                    Sort-Object LastWriteTimeUtc -Descending | Select-Object -First 1
                if ($log) {
                    try {
                        # Directory metadata may lag the open file during capture.
                        if (!$reader -or $path -ne $log.FullName -or $created -ne $log.CreationTimeUtc -or
                            $reader.BaseStream.Length -lt $reader.BaseStream.Position) {
                            if ($reader) { $reader.Dispose(); $reader = $null }
                            $share = [IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete
                            $reader = [IO.StreamReader]::new([IO.File]::Open($log.FullName, 'Open', 'Read', $share))
                            $path = $log.FullName
                            $created = $log.CreationTimeUtc
                        }
                        $latest = Read-SteamAudioEvent $reader $endpoint
                        if ($latest) { $eventName = $latest }
                    } catch [IO.IOException] {
                        # Rotation may replace the file between enumeration and open.
                        if ($reader) { $reader.Dispose(); $reader = $null }
                    }
                }
            }
            $action = Update-SteamAudioState $state $eventName $clock.ElapsedMilliseconds
            if ($action) { & $helper $action }
            Start-Sleep -Milliseconds 650
        }
    } finally {
        if ($reader) { $reader.Dispose() }
        if ($state.Active) { & $helper Restore }
        $mutex.ReleaseMutex()
        $mutex.Dispose()
    }
}

if ($MyInvocation.InvocationName -ne '.') { Watch-SteamAudio }
