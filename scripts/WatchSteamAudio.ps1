# Optional per-user watcher. See docs/browser-touch-streaming.md before running.
[CmdletBinding()]
param([string]$LogDirectory = "$env:ProgramFiles\Apollo\config\logs")

function Get-SteamAudioEvent([string]$Line, [string]$Endpoint) {
    if ($Line -notmatch '^\[\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d{3}\]: Info: (.+)$') { return }
    $message = $Matches[1]
    # Selection precedes routing and can still be cancelled without a restore.
    if ($message -match '^Assigned audio sink: virtual-[^{}]+(\{.+\})$' -and $Matches[1] -eq $Endpoint) {
        return 'Start'
    }
    if ($message -match '^Restoring (retained )?audio state after terminal app end\.$') {
        return 'Restore'
    }
}

function Read-SteamAudioEvent([IO.StreamReader]$Reader, [string]$Endpoint, [hashtable]$Cursor) {
    # ReadLine treats a temporary EOF as a line ending, even in the middle of a message.
    $text = $Reader.ReadToEnd()
    if (!$text) { return }
    $lines = @(($Cursor.Partial + $text) -split '\r?\n')
    $Cursor.Partial = $lines[-1]
    for ($i = $lines.Count - 2; $i -ge 0; $i--) {
        $eventName = Get-SteamAudioEvent $lines[$i] $Endpoint
        if ($eventName) { return $eventName }
    }
}

function Read-SteamAudioLog([string]$Directory, [datetime]$HostStartedUtc, [string]$Endpoint, [hashtable]$Cursor) {
    # A previous host may have crashed after selecting Steam. Never replay its log.
    $log = Get-ChildItem -LiteralPath $Directory -Filter 'sunshine-*.log' -File |
        Where-Object { $_.Extension -eq '.log' -and $_.CreationTimeUtc -ge $HostStartedUtc } |
        Sort-Object CreationTimeUtc -Descending | Select-Object -First 1
    if (!$log) {
        # The host renames the active file before creating its replacement.
        if ($Cursor.Path -and (Test-Path -LiteralPath "$($Cursor.Path).$($Cursor.Part)")) {
            throw [IO.IOException]::new('Log rotated')
        }
        return
    }
    if ($Cursor.Path -ne $log.FullName) {
        $Cursor.Clear()
        $Cursor.Path = $log.FullName
        $Cursor.Part = 1
        $Cursor.Offset = 0
    }

    # The host renames the active file to .log.1, .log.2, etc. It can rotate
    # mid-message. Finish the old part before consuming the new active file.
    $parts = @(Get-ChildItem -LiteralPath $Directory -Filter "$($log.Name).*" -File |
        Where-Object { $_.Extension -match '^\.\d+$' } |
        Sort-Object { [int]$_.Extension.Substring(1) })
    $latest = $null
    foreach ($file in ($parts + $log)) {
        $active = $file.FullName -eq $log.FullName
        if (!$active) {
            $part = [int]$file.Extension.Substring(1)
            if ($part -lt $Cursor.Part) { continue }
            if ($part -gt $Cursor.Part) {
                # Older parts have already expired.
                $Cursor.Part = $part
                $Cursor.Offset = 0
                $Cursor.Partial = ''
            }
        }
        $share = [IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete
        $stream = [IO.File]::Open($file.FullName, 'Open', 'Read', $share)
        try {
            if ($stream.Length -lt $Cursor.Offset) {
                throw [IO.IOException]::new('Log rotated')
            }
            $stream.Position = $Cursor.Offset
            $reader = [IO.StreamReader]::new($stream)
            try {
                $eventName = Read-SteamAudioEvent $reader $Endpoint $Cursor
                # A rotation since enumeration can leave us reading either the
                # old handle or a longer replacement at the wrong offset. Retry
                # with the original cursor before acting on either result.
                if ($active -and (Test-Path -LiteralPath "$($log.FullName).$($Cursor.Part)")) {
                    throw [IO.IOException]::new('Log rotated')
                }
                if ($eventName) { $latest = $eventName }
                $Cursor.Offset = $stream.Position
            } finally { $reader.Dispose() }
        } finally { $stream.Dispose() }
        if (!$active) {
            $Cursor.Part++
            $Cursor.Offset = 0
        }
    }
    return $latest
}

function Update-SteamAudioState([hashtable]$State, [string]$EventName, [long]$NowMs, [switch]$ReadPending) {
    if ($EventName -eq 'Start') {
        $State.RestoreAt = $null
        if (!$State.Active) {
            $State.Active = $true
            return 'Start'
        }
    }
    if (!$State.Active) { return }
    # The cursor emits each event once. A new restore can follow a reconnect
    # in the same batch, so count the delay from the latest terminal event.
    if ($EventName -eq 'Restore') {
        $State.RestoreAt = $NowMs + 2000
    }
    # A raced read can hide a reconnect just as the restore delay expires.
    if (!$ReadPending -and $null -ne $State.RestoreAt -and $NowMs -ge $State.RestoreAt) {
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
    $cursor = @{}
    $lastHost = 0
    try {
        while ($true) {
            $process = Get-Process -Name sunshine -ErrorAction SilentlyContinue |
                Where-Object SessionId -eq $session | Select-Object -First 1
            $eventName = $null
            $readPending = $false
            if ($lastHost -ne [int]$process.Id) {
                if ($lastHost) { $eventName = 'Restore' }
                $cursor.Clear()
                $lastHost = [int]$process.Id
                $started = $process.StartTime
                if ($process -and !$started) {
                    $started = (Get-CimInstance Win32_Process -Filter "ProcessId=$lastHost").CreationDate
                }
            }
            if ($process -and $started -and (Test-Path -LiteralPath $LogDirectory -PathType Container)) {
                try {
                    $next = $cursor.Clone()
                    $latest = Read-SteamAudioLog $LogDirectory $started.ToUniversalTime() $endpoint $next
                    $cursor = $next
                    if ($latest) { $eventName = $latest }
                } catch [IO.IOException] {
                    # A file may disappear during rotation. Retry from the last complete read.
                    $readPending = $true
                }
            }
            $action = Update-SteamAudioState $state $eventName $clock.ElapsedMilliseconds -ReadPending:$readPending
            if ($action) { & $helper $action }
            Start-Sleep -Milliseconds 650
        }
    } finally {
        if ($state.Active) { & $helper Restore }
        $mutex.ReleaseMutex()
        $mutex.Dispose()
    }
}

if ($MyInvocation.InvocationName -ne '.') { Watch-SteamAudio }
