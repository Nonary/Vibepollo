# Exercise the MSI coordinator and the retained 1.6.5 path in Windows
# PowerShell. Only inventory and the location of the device tree are synthetic.
param([string]$RepositoryRoot, [string]$Scratch)
$ErrorActionPreference = 'Stop'
$driver = Join-Path $RepositoryRoot 'src_assets/windows/drivers/sunshine/install.ps1'
$tokens = $null; $errors = $null
$ast = [Management.Automation.Language.Parser]::ParseFile($driver, [ref]$tokens, [ref]$errors)
if ($errors.Count) { throw $errors[0] }
$guard = @($ast.EndBlock.Statements | Where-Object { $_.Extent.Text.Contains('Test-SafeDriverInstall -InfPath') })
if ($guard.Count -ne 1) { throw 'Expected one display installation guard' }

# Use only the production guard and its read-side dependencies. No device,
# service, driver staging or certificate operations are available in this child.
$functions = @{}
foreach ($name in @('Get-InfComponentVersion','ConvertTo-DriverComponentVersion','Get-DriverInstallSafetyInventory',
        'Test-SafeDriverInstall','Get-RetainedSunshineInventory','Get-SunshineDeviceHealth','Repair-RetainedSunshineDevice',
        'Initialize-DriverStateRegistryAccess','Grant-RegistryKeyAccess','Get-DriverStateRegistryAcl')) {
    $node = $ast.Find({param($n) $n -is [Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -eq $name}.GetNewClosure(), $true)
    if (!$node) { throw "Missing production helper $name" }
    $functions[$name] = $node.Extent.Text
}
# Read a real machine key with spaces without ever granting access to it.
. ([scriptblock]::Create($functions['Get-DriverStateRegistryAcl']))
$machineAcl = Get-DriverStateRegistryAcl -Path 'HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager'
if ($machineAcl -isnot [System.Security.AccessControl.RegistrySecurity]) { throw 'Expected a machine registry ACL' }

$subkey = 'Software\retained-display-' + [guid]::NewGuid().ToString('N')
$root = "HKCU:\$subkey"
$init = $functions['Initialize-DriverStateRegistryAccess']
$init = $init.Replace('HKLM:\SYSTEM\CurrentControlSet\Enum\ROOT\DISPLAY', $root)
$init = $init.Replace('HKLM:\', 'HKCU:\').Replace('HKEY_LOCAL_MACHINE\', 'HKEY_CURRENT_USER\')
if (!$init.Contains($root) -or $init.Contains('HKLM:')) { throw 'Device tree was not redirected' }
$functions['Initialize-DriverStateRegistryAccess'] = $init
$child = @'
param([switch]$InstallerBestEffort, [int]$DailyUnsignedPolicy)
$ErrorActionPreference = 'Stop'
$hardwareId = 'Root\SunshineVirtualDisplay'
$userModeDriversSid = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
$infPath = Join-Path $PSScriptRoot 'SunshineVirtualDisplayDriver.inf'
$catPath = 'unused.cat'
function Get-SharedDriverInventory {
    $device = [pscustomobject]@{ DeviceID='ROOT\DISPLAY\0001'; Present=$true; ConfigManagerErrorCode=0; DriverVersion='1.6.5.0' }
    [pscustomobject]@{ Devices=@($device); Packages=@() }
}
function Set-Acl { throw 'An already granted ACL must not be rewritten' }
function New-Item { throw 'An existing device key must not be recreated' }
'@
$child += [Environment]::NewLine + ($functions.Values -join [Environment]::NewLine) + [Environment]::NewLine + $guard[0].Extent.Text
[IO.File]::WriteAllText((Join-Path $Scratch 'sunshine/install.ps1'), $child)
@('[Version]', 'DriverVer=10/29/2026,1.6.5.0') | Set-Content -LiteralPath (Join-Path $Scratch 'sunshine/SunshineVirtualDisplayDriver.inf')
try {
    $parameters = "$root\0001\Device Parameters"
    $device = [Microsoft.Win32.Registry]::CurrentUser.CreateSubKey("$subkey\0001")
    try {
        $device.SetValue('HardwareID', [string[]]@('Root\SunshineVirtualDisplay'), [Microsoft.Win32.RegistryValueKind]::MultiString)
        $device.CreateSubKey('Device Parameters').Dispose()
    } finally { $device.Dispose() }
    $key = [Microsoft.Win32.Registry]::CurrentUser.OpenSubKey("$subkey\0001\Device Parameters",
        [Microsoft.Win32.RegistryKeyPermissionCheck]::ReadWriteSubTree,
        [System.Security.AccessControl.RegistryRights]'ReadPermissions, ChangePermissions')
    try {
        $acl = $key.GetAccessControl()
        $rule = [System.Security.AccessControl.RegistryAccessRule]::new(
            [Security.Principal.WindowsIdentity]::GetCurrent().User, 'ReadKey, WriteKey, CreateSubKey, SetValue', 'ContainerInherit', 'None', 'Allow')
        $acl.SetAccessRule($rule)
        $key.SetAccessControl($acl)
    } finally { $key.Dispose() }
    $log = & (Join-Path $Scratch 'install-bundled-drivers.ps1') -InstallSudovda 0 -InstallGamepad 0 -DailyUnsignedPolicy 1 6>&1 3>&1 | Out-String -Width 32768
    if ($log -notmatch [regex]::Escape("Driver state registry access is ready at $parameters.") -or
        !$log.Contains('Present equal/newer device reports healthy') -or $log.Contains('VIRTUAL_DISPLAY_DRIVER_WARNING')) {
        throw "Equal-version retained display upgrade failed: $log"
    }
    Write-Output 'PASS retained 1.6.5.0 registry ACL through bundled driver coordinator'
} finally {
    [Microsoft.Win32.Registry]::CurrentUser.DeleteSubKeyTree($subkey, $false)
}
