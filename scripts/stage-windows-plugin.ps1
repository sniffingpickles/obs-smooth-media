# Assembles the Windows plugin folder that the installer, the release zip and
# manual installs use. The folder goes into C:\ProgramData\obs-studio\plugins
# (or a portable OBS's plugins folder) as it is:
#
#   obs-smooth-media\
#     obs-smooth-media.dll            the loader, loaded by OBS 33 and newer
#     bin\64bit\obs-smooth-media.dll  the same loader, loaded by OBS 30 to 32
#     data\                           locale, icons, manifest.json, update.ps1
#     data\bin\obs-smooth-media-ffmpegNN.dll   one plugin build per FFmpeg
#
# The loader picks the build that matches the FFmpeg of the running OBS.

param(
    [Parameter(Mandatory = $true)][string]$Loader,
    [Parameter(Mandatory = $true)][string[]]$Builds,
    [Parameter(Mandatory = $true)][string]$Destination
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$root = Split-Path -Parent $PSScriptRoot
$name = "obs-smooth-media"

$loaderFile = Get-Item -LiteralPath $Loader
if ($loaderFile.Name -ne "$name.dll") {
    throw "The loader must be named $name.dll (got $($loaderFile.Name))"
}
$buildFiles = @($Builds | ForEach-Object { Get-Item -Path $_ })
if ($buildFiles.Count -eq 0) {
    throw "No plugin builds were given"
}
foreach ($build in $buildFiles) {
    if ($build.Name -notmatch "^$name-ffmpeg\d+\.dll$") {
        throw "Unexpected plugin build name: $($build.Name)"
    }
}

if (Test-Path -LiteralPath $Destination) {
    Remove-Item -LiteralPath $Destination -Recurse -Force
}
$legacyBin = Join-Path $Destination "bin\64bit"
$data = Join-Path $Destination "data"
$dataBin = Join-Path $data "bin"
New-Item -ItemType Directory -Force -Path $legacyBin, $dataBin | Out-Null

Copy-Item -LiteralPath $loaderFile.FullName -Destination $Destination
Copy-Item -LiteralPath $loaderFile.FullName -Destination $legacyBin
foreach ($build in $buildFiles) {
    Copy-Item -LiteralPath $build.FullName -Destination $dataBin
}
Copy-Item -Path (Join-Path $root "data\*") -Destination $data -Recurse -Force
Copy-Item -LiteralPath (Join-Path $root "installer\windows\update.ps1") `
    -Destination $data

$manifest = Get-Content -LiteralPath (Join-Path $data "manifest.json") -Raw |
    ConvertFrom-Json
$cmake = Get-Content -LiteralPath (Join-Path $root "CMakeLists.txt") -Raw
if ($cmake -notmatch "project\($name VERSION ([0-9]+\.[0-9]+\.[0-9]+)\)") {
    throw "The plugin version was not found in CMakeLists.txt"
}
if ($manifest.version -ne $Matches[1]) {
    throw "data\manifest.json says $($manifest.version), CMakeLists.txt says $($Matches[1])"
}

Get-ChildItem -LiteralPath $Destination -Recurse -File |
    ForEach-Object { $_.FullName.Substring($Destination.Length).TrimStart('\') }
