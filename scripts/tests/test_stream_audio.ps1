# Run without Steam, FxSound, a desktop session or admin rights.
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot\..\WatchSteamAudio.ps1"

$endpoint = '{0.0.0.00000000}.{00000000-0000-0000-0000-000000000001}'
$prefix = '[2026-01-01 10:00:00.123]: Info: '
$start = $prefix + 'Assigned audio sink: virtual-Stereo' + $endpoint
$stop = $prefix + 'Restoring audio state after terminal app end.'
$retained = $prefix + 'Restoring retained audio state after terminal app end.'
$state = @{ Active = $false; RestoreAt = $null }
function Assert-Step([string]$Line, [int]$Time, [string]$Expected) {
    $eventName = Get-SteamAudioEvent $Line $endpoint
    $actual = Update-SteamAudioState $state $eventName $Time
    if ("$actual" -ne $Expected) { throw "At $Time expected '$Expected', got '$actual'" }
}

Assert-Step $stop 0 ''
Assert-Step ($start.Replace('Assigned', 'Selected')) 0 ''
Assert-Step ($start.Replace('Info:', 'Debug:')) 1 ''
Assert-Step ($start.Replace('0001}', '0002}')) 2 ''
Assert-Step ($prefix + 'Assigned audio sink: Speakers') 3 ''
Assert-Step $start 4 'Start'
Assert-Step $start 5 ''
Assert-Step ($prefix + 'CLIENT DISCONNECTED') 6 ''
Assert-Step $stop 10 ''
Assert-Step '' 2009 ''
if (Update-SteamAudioState $state '' 2010 -ReadPending) { throw 'Restored during rotation' }
Assert-Step $start 2660 ''
Assert-Step '' 2700 ''
Assert-Step $retained 2800 ''
Assert-Step '' 4800 'Restore'
Assert-Step '' 5000 ''
Assert-Step ($start.Replace('Stereo','Surround 5.1')) 6000 'Start'
Assert-Step $stop 7000 ''
if (Update-SteamAudioState $state '' 9001 -ReadPending) { throw 'Restored before retry' }
Assert-Step '' 9651 'Restore'

# The reader returns only the final event if a quick reconnect and its
# terminal restore both arrive during one poll interval.
Assert-Step $start 10000 'Start'
Assert-Step $stop 10650 ''
Assert-Step $retained 12600 ''
Assert-Step '' 13250 ''
Assert-Step '' 14599 ''
Assert-Step '' 14600 'Restore'

# A live file can grow between reads. Never replay a completed session.
$stream = [IO.MemoryStream]::new()
$reader = [IO.StreamReader]::new($stream)
$cursor = @{}
function Append-TestLog([string]$Text) {
    $position = $stream.Position
    $stream.Position = $stream.Length
    $bytes = [Text.Encoding]::UTF8.GetBytes($Text)
    $stream.Write($bytes, 0, $bytes.Length)
    $stream.Position = $position
}
try {
    Append-TestLog "$start`n$stop`n"
    if ((Read-SteamAudioEvent $reader $endpoint $cursor) -ne 'Restore') { throw 'Stale start' }
    if (Read-SteamAudioEvent $reader $endpoint $cursor) { throw 'Duplicate event' }
    Append-TestLog $start.Substring(0, 40)
    if (Read-SteamAudioEvent $reader $endpoint $cursor) { throw 'Incomplete event' }
    Append-TestLog ($start.Substring(40) + "`r`n")
    if ((Read-SteamAudioEvent $reader $endpoint $cursor) -ne 'Start') { throw 'Missed append' }
} finally {
    $reader.Dispose()
}

function Assert-RotationRetry([string]$Failure) {
    $next = $cursor.Clone()
    try {
        [void](Read-SteamAudioLog $directory $started $endpoint $next)
        throw $Failure
    } catch [IO.IOException] {
        if ($_.Exception.Message -ne 'Log rotated') { throw }
    }
}

$directory = Join-Path ([IO.Path]::GetTempPath()) ([guid]::NewGuid().ToString())
[void][IO.Directory]::CreateDirectory($directory)
try {
    $path = Join-Path $directory 'sunshine-20260101-100000-123.log'
    [IO.File]::WriteAllText($path, "$start`n")
    $created = (Get-Item -LiteralPath $path).CreationTimeUtc
    $cursor = @{}
    if (Read-SteamAudioLog $directory $created.AddSeconds(1) $endpoint $cursor) { throw 'Previous host replayed' }
    $started = $created.AddSeconds(-1)
    if ((Read-SteamAudioLog $directory $started $endpoint $cursor) -ne 'Start') { throw 'Missed current host' }
    [IO.File]::AppendAllText($path, $retained.Substring(0, 40))
    [IO.File]::Move($path, "$path.1")
    [IO.File]::WriteAllText($path, $retained.Substring(40) + "`n", [Text.Encoding]::UTF8)
    if ((Read-SteamAudioLog $directory $started $endpoint $cursor) -ne 'Restore') { throw 'Missed rotation' }
    if (Read-SteamAudioLog $directory $started $endpoint $cursor) { throw 'Replayed rotation' }

    # Rotate after listing the parts. The replacement already exceeds the
    # saved offset and would skip the appended event on the following read.
    [IO.File]::AppendAllText($path, "$start`n")
    & {
        function Get-ChildItem([string]$LiteralPath, [string]$Filter, [switch]$File) {
            Microsoft.PowerShell.Management\Get-ChildItem -LiteralPath $LiteralPath -Filter $Filter -File
            if ($Filter.EndsWith('.log.*')) {
                [IO.File]::Move($path, "$path.2")
                [IO.File]::WriteAllText($path, ('x' * 512) + "`n")
            }
        }
        Assert-RotationRetry 'Accepted a stale part list'
    }
    if ((Read-SteamAudioLog $directory $started $endpoint $cursor) -ne 'Start') { throw 'Missed raced rotation' }
    if (Read-SteamAudioLog $directory $started $endpoint $cursor) { throw 'Replayed raced rotation' }

    # A reconnect may already be in the next part while the old handle is
    # still open. Pause between renaming it and creating the replacement.
    [IO.File]::AppendAllText($path, "$stop`n")
    & {
        function Read-SteamAudioEvent($Reader, $Endpoint, $Cursor) {
            [void]$Reader.ReadToEnd()
            [IO.File]::Move($path, "$path.3")
            return 'Restore'
        }
        Assert-RotationRetry 'Missed rotation during read'
    }
    Assert-RotationRetry 'Treated the gap between files as an idle log'
    [IO.File]::WriteAllText($path, "$start`n")
    if ((Read-SteamAudioLog $directory $started $endpoint $cursor) -ne 'Start') { throw 'Missed reconnect after gap' }
    if (Read-SteamAudioLog $directory $started $endpoint $cursor) { throw 'Replayed reconnect after gap' }
} finally {
    [IO.Directory]::Delete($directory, $true)
}
'PASS: Steam endpoint filtering, retained audio, reconnect, delayed restore, log replay and rotation'
