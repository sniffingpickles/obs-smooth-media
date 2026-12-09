# Checks GitHub for the latest Smooth Media Source and runs its installer.
# -Force reinstalls even when up to date, which also moves an install into
# the plugin folder current OBS versions expect. The properties page runs
# this script for its Update and Fix buttons and passes -RunningVersion, the
# version OBS has loaded, which may differ from the registry (a portable OBS
# or a manual copy).
param(
    [switch]$CheckOnly,
    [switch]$Force,
    [string]$RunningVersion = ""
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"
# Windows PowerShell draws download progress so slowly that it stalls the
# download; older systems also default to TLS versions GitHub refuses.
$ProgressPreference = "SilentlyContinue"
[Net.ServicePointManager]::SecurityProtocol =
    [Net.ServicePointManager]::SecurityProtocol -bor
    [Net.SecurityProtocolType]::Tls12

$Repository = "sniffingpickles/obs-smooth-media"
$AssetName = "obs-smooth-media-windows-x64-setup.exe"
$RegistryPath = "HKLM:\Software\Smooth Media Source"

Add-Type -AssemblyName System.Windows.Forms

# Started from OBS with a hidden window: an owner that stays on top keeps
# the dialogs from opening behind OBS.
$script:Owner = $null
function Get-Owner {
    if (-not $script:Owner) {
        $script:Owner = New-Object System.Windows.Forms.Form
        $script:Owner.TopMost = $true
        $script:Owner.ShowInTaskbar = $false
    }
    return $script:Owner
}

function Show-Message {
    param(
        [Parameter(Mandatory = $true)][string]$Message,
        [System.Windows.Forms.MessageBoxIcon]$Icon =
            [System.Windows.Forms.MessageBoxIcon]::Information
    )

    [System.Windows.Forms.MessageBox]::Show(
        (Get-Owner),
        $Message,
        "Smooth Media Source Updater",
        [System.Windows.Forms.MessageBoxButtons]::OK,
        $Icon
    ) | Out-Null
}

try {
    $installedVersion = "0.0.0"
    if ($RunningVersion -match '^[0-9]+(\.[0-9]+){1,3}$') {
        $installedVersion = $RunningVersion
    } elseif (Test-Path -LiteralPath $RegistryPath) {
        $value = Get-ItemProperty -LiteralPath $RegistryPath -Name Version `
            -ErrorAction SilentlyContinue
        if ($value -and $value.Version) {
            $installedVersion = [string]$value.Version
        }
    }

    $headers = @{
        Accept = "application/vnd.github+json"
        "X-GitHub-Api-Version" = "2022-11-28"
        "User-Agent" = "obs-smooth-media-updater"
    }
    if ($CheckOnly -and
        -not [string]::IsNullOrWhiteSpace($env:GITHUB_TOKEN)) {
        $headers.Authorization = "Bearer $env:GITHUB_TOKEN"
    }
    $release = Invoke-RestMethod `
        -Uri "https://api.github.com/repos/$Repository/releases/latest" `
        -Headers $headers `
        -TimeoutSec 30
    $releaseVersion = ([string]$release.tag_name) -replace '^v', ''

    $newer = [version]$releaseVersion -gt [version]$installedVersion
    if (-not $newer -and -not $Force) {
        if ($CheckOnly) {
            Write-Output "Installed version $installedVersion is current."
            exit 0
        }
        Show-Message "Smooth Media Source $installedVersion is up to date."
        exit 0
    }

    $asset = @($release.assets) |
        Where-Object { $_.name -eq $AssetName } |
        Select-Object -First 1
    if (-not $asset) {
        throw "The latest release does not contain the Windows installer."
    }
    if ([string]$asset.digest -notmatch '^sha256:([0-9a-fA-F]{64})$') {
        throw "GitHub did not provide a valid installer digest."
    }
    $expectedHash = $Matches[1].ToLowerInvariant()

    if ($CheckOnly) {
        Write-Output "Update $releaseVersion is available with a valid digest."
        exit 0
    }

    $question = if ($newer) {
        "Smooth Media Source $releaseVersion is available. Install it now?`n`n" +
        "OBS has to be closed while it installs. Your sources keep their settings."
    } else {
        "Reinstall Smooth Media Source $releaseVersion now?`n`n" +
        "This puts it in the plugin folder your OBS expects. OBS has to be " +
        "closed while it installs. Your sources keep their settings."
    }
    $choice = [System.Windows.Forms.MessageBox]::Show(
        (Get-Owner),
        $question,
        "Smooth Media Source Updater",
        [System.Windows.Forms.MessageBoxButtons]::YesNo,
        [System.Windows.Forms.MessageBoxIcon]::Question
    )
    if ($choice -ne [System.Windows.Forms.DialogResult]::Yes) {
        exit 0
    }

    $downloadPath = Join-Path $env:TEMP `
        "obs-smooth-media-$releaseVersion-windows-x64-setup.exe"
    Remove-Item -LiteralPath $downloadPath -Force -ErrorAction SilentlyContinue
    Invoke-WebRequest -Uri $asset.browser_download_url -OutFile $downloadPath `
        -UseBasicParsing -TimeoutSec 120

    $downloadHash = Get-FileHash -LiteralPath $downloadPath -Algorithm SHA256
    $actualHash = $downloadHash.Hash.ToLowerInvariant()
    if ($actualHash -ne $expectedHash) {
        Remove-Item -LiteralPath $downloadPath -Force -ErrorAction SilentlyContinue
        throw "The downloaded installer failed SHA-256 verification."
    }

    try {
        Start-Process -FilePath $downloadPath -Verb RunAs
    } catch [System.ComponentModel.Win32Exception] {
        if ($_.Exception.NativeErrorCode -eq 1223) {
            # the Windows permission prompt was declined
            Show-Message ("The update was not installed: Setup needs " +
                "permission to change files for OBS. Click Update again " +
                "and choose Yes when Windows asks.")
            exit 0
        }
        throw
    }
} catch {
    if ($CheckOnly) {
        Write-Error $_.Exception.Message
        exit 1
    }
    Show-Message $_.Exception.Message `
        ([System.Windows.Forms.MessageBoxIcon]::Error)
    exit 1
}
