<#
.SYNOPSIS
Refreshes the vendored PyroWave codec (upstream Themaister/pyrowave plus the
pruned Granite subset its C API needs) and reapplies the local patches.

.DESCRIPTION
Pin the upstream codec and its matching Granite backend. The v1 patch series
is specific to this source revision. The GameStream compatibility identifier
is independent of the library revision.

The result replaces <Destination> completely. Run from any directory:

    powershell -File third-party\pyrowave\vendor-pyrowave.ps1

CMakeLists.txt next to this script (vibeshine's build wrapper) is not touched.
#>
param(
    [string]$Destination = (Join-Path $PSScriptRoot "pyrowave"),
    [string]$PatchDir = (Join-Path $PSScriptRoot "patches/v1"),
    [string]$WorkDir = (Join-Path ([System.IO.Path]::GetTempPath()) "pyrowave-vendor"),
    [string]$PyroWaveCommit = "a32b05e03d70826b19d4d11ff74fe166ed74371b",
    [string]$GraniteCommit = "53090429539bf3404250d18fe58db971f0907c04"
)

$ErrorActionPreference = "Stop"

function Invoke-Git {
    & git @args
    if ($LASTEXITCODE -ne 0) { throw "git $($args -join ' ') failed with exit code $LASTEXITCODE" }
}

function Get-Checkout([string]$Url, [string]$Commit, [string]$Path) {
    if (-not (Test-Path (Join-Path $Path ".git"))) {
        Invoke-Git clone --filter=blob:none $Url $Path
    }
    Invoke-Git -C $Path fetch origin $Commit
    Invoke-Git -C $Path checkout --detach $Commit
}

New-Item -ItemType Directory -Force $WorkDir | Out-Null
$pyroSrc = Join-Path $WorkDir "pyrowave"
$graniteSrc = Join-Path $WorkDir "Granite"

Get-Checkout "https://github.com/Themaister/pyrowave" $PyroWaveCommit $pyroSrc
Get-Checkout "https://github.com/Themaister/Granite" $GraniteCommit $graniteSrc
foreach ($module in @("third_party/volk", "third_party/khronos/vulkan-headers")) {
    Invoke-Git -C $graniteSrc submodule sync $module
    Invoke-Git -C $graniteSrc submodule update --init --depth 1 $module
}

# Assemble outside any git work tree: git apply resolves paths from the top of
# an enclosing repository, which would misplace the patches.
$FinalDestination = $Destination
$Destination = Join-Path $WorkDir "stage"
if (Test-Path $Destination) {
    Remove-Item -Recurse -Force $Destination
}
New-Item -ItemType Directory -Force $Destination | Out-Null

# PyroWave: the library, its C API, the checked-in SPIR-V, the bitstream spec and
# the upstream C API / interop tests. Development tools, evaluation data, the
# Metal port and sample assets are dropped.
$pyroKeep = @(
    "CMakeLists.txt", "LICENSE", "README.md", "checkout_granite.sh", "slangmosh.sh",
    "link.T", "pyrowave-shared.def", "pyrowave.h", "pyrowave_c.cpp",
    "pyrowave_common.cpp", "pyrowave_common.hpp", "pyrowave_config.hpp",
    "pyrowave_decoder.cpp", "pyrowave_decoder.hpp",
    "pyrowave_encoder.cpp", "pyrowave_encoder.hpp",
    "pyrowave_c_test.cpp", "pyrowave_c_interop_test.cpp", "pyrowave_device_validation.cpp",
    "encode_desktop.cpp", "com_ptr.hpp", "yuv4mpeg.cpp", "yuv4mpeg.hpp"
)
foreach ($item in $pyroKeep) {
    Copy-Item (Join-Path $pyroSrc $item) (Join-Path $Destination $item)
}
foreach ($dir in @("bitstream", "shaders", "pkg-config")) {
    Copy-Item -Recurse (Join-Path $pyroSrc $dir) (Join-Path $Destination $dir)
}
New-Item -ItemType Directory -Force (Join-Path $Destination "eval-results") | Out-Null
Copy-Item (Join-Path $pyroSrc "eval-results\pyrowave_regression_results.h") (Join-Path $Destination "eval-results")

# Granite: only what granite-vulkan, granite-util, granite-math and the video
# scaler (colour conversion for the scaled encode path) compile against.
$graniteDst = Join-Path $Destination "Granite"
New-Item -ItemType Directory -Force $graniteDst | Out-Null
Get-ChildItem -File $graniteSrc | ForEach-Object { Copy-Item $_.FullName $graniteDst }
$graniteKeep = @("application", "compiler", "ecs", "event", "filesystem", "math", "path",
                 "threading", "toolchains", "util", "vulkan", "video")
foreach ($dir in $graniteKeep) {
    Copy-Item -Recurse (Join-Path $graniteSrc $dir) (Join-Path $graniteDst $dir)
}
$thirdDst = Join-Path $graniteDst "third_party"
New-Item -ItemType Directory -Force $thirdDst | Out-Null
Get-ChildItem -File (Join-Path $graniteSrc "third_party") | ForEach-Object { Copy-Item $_.FullName $thirdDst }
foreach ($dir in @("dirent", "renderdoc", "stb", "volk")) {
    Copy-Item -Recurse (Join-Path $graniteSrc "third_party\$dir") (Join-Path $thirdDst $dir)
}
$headersSrc = Join-Path $graniteSrc "third_party\khronos\vulkan-headers"
$headersDst = Join-Path $thirdDst "khronos\vulkan-headers"
New-Item -ItemType Directory -Force $headersDst | Out-Null
Get-ChildItem -File $headersSrc | ForEach-Object { Copy-Item $_.FullName $headersDst }
Copy-Item -Recurse (Join-Path $headersSrc "include") (Join-Path $headersDst "include")
if (Test-Path (Join-Path $headersSrc "cmake")) {
    Copy-Item -Recurse (Join-Path $headersSrc "cmake") (Join-Path $headersDst "cmake")
}
# vulkan.hpp and its C++ module siblings are several MB and unused by the C code paths.
Get-ChildItem -Recurse (Join-Path $headersDst "include") -Include *.hpp, *.cppm | Remove-Item -Force

Get-ChildItem -Recurse -Force $Destination -Include .git, .github, .gitmodules | Remove-Item -Recurse -Force

# Local patches, applied in name order. Each one documents why it exists.
if (Test-Path $PatchDir) {
    foreach ($patch in (Get-ChildItem $PatchDir -Filter *.patch | Sort-Object Name)) {
        Write-Host "Applying $($patch.Name)"
        Invoke-Git -C $Destination apply --whitespace=nowarn -p1 $patch.FullName
    }
}

if (Test-Path $FinalDestination) {
    Remove-Item -Recurse -Force $FinalDestination
}
Move-Item $Destination $FinalDestination
$Destination = $FinalDestination

@"
PyroWave codec, vendored by vendor-pyrowave.ps1. Do not edit by hand; add a
patch under patches/v1/ and rerun the script instead.

pyrowave:        $PyroWaveCommit (https://github.com/Themaister/pyrowave)
Granite:         $GraniteCommit (https://github.com/Themaister/Granite)
volk:            $(& git -C $graniteSrc rev-parse HEAD:third_party/volk)
vulkan-headers:  $(& git -C $graniteSrc rev-parse HEAD:third_party/khronos/vulkan-headers)

The library implements upstream bitstream v1. GameStream retains the original
186f0393 compatibility identifier for deployed hosts and clients.

The patches/v1 series carries native integration changes, shader source changes
and the corresponding compiled SPIR-V for this revision.
"@ | Set-Content -Encoding utf8 (Join-Path (Split-Path $Destination) "VENDOR.txt")

Write-Host "PyroWave vendored into $Destination"
