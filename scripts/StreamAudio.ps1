# Optional VibePollo user-session hook. Run without elevation.
[CmdletBinding()]
param([Parameter(Mandatory)][ValidateSet('Start','Restore')][string]$Action)

$ErrorActionPreference = 'Stop'
$session = (Get-Process -Id $PID).SessionId
if ($session -eq 0) { return }
$exe = Join-Path ([Environment]::GetFolderPath('ProgramFiles')) 'FxSound LLC\FxSound\FxSound.exe'
if (!(Test-Path -LiteralPath $exe -PathType Leaf)) { return }
$marker = "RestoreFxSound-$session"
$key = $null
$gate = [Threading.Mutex]::new($false, 'Local\VibepolloFxAudio')
$owned = $false
try {
    try { $owned = $gate.WaitOne(4000) }
    catch [Threading.AbandonedMutexException] { $owned = $true }
    if (!$owned) { return }
    $key = [Microsoft.Win32.Registry]::CurrentUser.CreateSubKey('Software\Vibepollo\StreamAudio')
    $running = @(Get-Process -Name FxSound -ErrorAction SilentlyContinue |
        Where-Object { $_.SessionId -eq $session -and $_.Path -eq $exe })
    if ($Action -eq 'Start') {
        if (!$running.Count) { return }
        $key.SetValue($marker, 1, [Microsoft.Win32.RegistryValueKind]::DWord)
        foreach ($app in $running) {
            if (!$app.HasExited) {
                Stop-Process -InputObject $app -ErrorAction Stop
                [void]$app.WaitForExit(2000)
            }
        }
    } elseif ($key.GetValue($marker, 0) -eq 1) {
        if (!$running.Count) {
            Start-Process -FilePath $exe -WorkingDirectory (Split-Path $exe) -WindowStyle Hidden
        }
        $key.DeleteValue($marker, $false)
    }
} catch {
    # Never prevent the stream from starting because this optional helper failed.
    Write-Warning 'The optional FxSound hook could not complete. Check the user session and audio output.'
} finally {
    if ($key) { $key.Dispose() }
    if ($owned) { $gate.ReleaseMutex() }
    $gate.Dispose()
}
