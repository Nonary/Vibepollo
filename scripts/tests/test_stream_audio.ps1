# Run without Steam, FxSound, a desktop session or admin rights.
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot\..\WatchSteamAudio.ps1"

$endpoint = '{0.0.0.00000000}.{00000000-0000-0000-0000-000000000001}'
$prefix = '[2026-01-01 10:00:00.123]: Info: '
$start = $prefix + 'Selected audio sink: virtual-Stereo' + $endpoint
$stop = $prefix + 'Restoring audio state after terminal app end.'
$retained = $prefix + 'Restoring retained audio state after terminal app end.'
$state = @{ Active = $false; RestoreAt = $null }
function Assert-Step([string]$Line, [int]$Time, [string]$Expected) {
    $eventName = Get-SteamAudioEvent $Line $endpoint
    $actual = Update-SteamAudioState $state $eventName $Time
    if ("$actual" -ne $Expected) { throw "At $Time expected '$Expected', got '$actual'" }
}

Assert-Step $stop 0 ''
Assert-Step ($start.Replace('Info:', 'Debug:')) 1 ''
Assert-Step ($start.Replace('0001}', '0002}')) 2 ''
Assert-Step ($prefix + 'Selected audio sink: Speakers') 3 ''
Assert-Step $start 4 'Start'
Assert-Step $start 5 ''
Assert-Step ($prefix + 'CLIENT DISCONNECTED') 6 ''
Assert-Step $stop 10 ''
Assert-Step '' 2009 ''
Assert-Step $start 2010 ''
Assert-Step '' 2500 ''
Assert-Step $retained 2600 ''
Assert-Step '' 4600 'Restore'
Assert-Step '' 5000 ''
Assert-Step ($start.Replace('Stereo','Surround51')) 6000 'Start'
Assert-Step $stop 7000 ''
Assert-Step '' 9001 'Restore'

# A live file can grow between reads. Never replay a completed session.
$stream = [IO.MemoryStream]::new()
$reader = [IO.StreamReader]::new($stream)
function Append-TestLog([string]$Text) {
    $position = $stream.Position
    $stream.Position = $stream.Length
    $bytes = [Text.Encoding]::UTF8.GetBytes($Text)
    $stream.Write($bytes, 0, $bytes.Length)
    $stream.Position = $position
}
try {
    Append-TestLog "$start`n$stop`n"
    if ((Read-SteamAudioEvent $reader $endpoint) -ne 'Restore') { throw 'Stale start' }
    if (Read-SteamAudioEvent $reader $endpoint) { throw 'Duplicate event' }
    Append-TestLog "$start`n"
    if ((Read-SteamAudioEvent $reader $endpoint) -ne 'Start') { throw 'Missed append' }
} finally {
    $reader.Dispose()
}
'PASS: Steam endpoint filtering, retained audio, reconnect, delayed restore and log replay'
