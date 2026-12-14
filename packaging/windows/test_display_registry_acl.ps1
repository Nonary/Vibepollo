#Requires -Version 5.1
#Requires -PSEdition Desktop
#Requires -RunAsAdministrator
param([string]$RepositoryRoot = (Resolve-Path (Join-Path $PSScriptRoot '../..')).Path)

$ErrorActionPreference = 'Stop'
$driverScript = Join-Path $RepositoryRoot 'src_assets/windows/drivers/sunshine/install.ps1'
$tokens = $null
$errors = $null
$ast = [Management.Automation.Language.Parser]::ParseFile($driverScript, [ref]$tokens, [ref]$errors)
if ($errors.Count -ne 0) { throw 'Sunshine display installer must parse.' }
$grant = $ast.Find({
    param($node)
    $node -is [Management.Automation.Language.FunctionDefinitionAst] -and $node.Name -eq 'Grant-RegistryKeyAccess'
}, $true)
if (!$grant) { throw 'Sunshine registry ACL helper is missing.' }
. ([scriptblock]::Create($grant.Extent.Text))

# Exercise the same HKLM handle as the MSI action using an isolated key.
$hive = [Microsoft.Win32.Registry]::LocalMachine
$subKey = 'SOFTWARE\SunshineDisplayAclTest-' + [guid]::NewGuid().ToString('N')
$key = $hive.CreateSubKey($subKey)
$key.Dispose()
try {
    $sid = 'S-1-5-84-0-0-0-0-0'
    Grant-RegistryKeyAccess -Path "HKLM:\$subKey" -Identity $sid -InheritToChildKeys

    $key = $hive.OpenSubKey($subKey)
    try {
        $acl = $key.GetAccessControl([System.Security.AccessControl.AccessControlSections]::Access)
        $rules = @($acl.GetAccessRules($true, $false, [System.Security.Principal.SecurityIdentifier]) |
            Where-Object { $_.IdentityReference.Value -eq $sid })
        $rights = [System.Security.AccessControl.RegistryRights]'ReadKey, WriteKey, CreateSubKey, SetValue'
        if ($rules.Count -ne 1 -or
            $rules[0].AccessControlType -ne [System.Security.AccessControl.AccessControlType]::Allow -or
            $rules[0].RegistryRights -ne $rights -or
            $rules[0].InheritanceFlags -ne [System.Security.AccessControl.InheritanceFlags]::ContainerInherit) {
            throw 'The driver state key is missing its expected inheritable access rule.'
        }
    } finally {
        $key.Dispose()
    }
} finally {
    $hive.DeleteSubKey($subKey)
}
Write-Host 'Sunshine display registry ACL regression passed.'
