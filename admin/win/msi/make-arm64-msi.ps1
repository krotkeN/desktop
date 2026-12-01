# SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Assembles a native Windows ARM64 (.msi) installer using WiX v5 (`wix build -arch arm64`)
# from the CMake-installed `msi/` sources and a flattened staged application directory.
# Supports optional Authenticode signing (binaries before MSI assembly, then the final MSI).

[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$MsiSourceDir,

    [Parameter(Mandatory = $true)]
    [string]$HarvestAppDir,

    [Parameter(Mandatory = $true)]
    [string]$OutputMsi,

    [string]$CertPath = "",
    [string]$CertPassword = "",
    [string]$TimestampUrl = "http://timestamp.digicert.com",
    [string]$WorkDir = ""
)

$ErrorActionPreference = 'Stop'

function Resolve-SignTool {
    $cmd = Get-Command signtool.exe -ErrorAction SilentlyContinue | Select-Object -ExpandProperty Source
    if ($cmd) { return $cmd }
    $kitsRoot = "${env:ProgramFiles(x86)}\Windows Kits\10\bin"
    if (Test-Path $kitsRoot) {
        $candidate = Get-ChildItem -Path $kitsRoot -Recurse -Filter "signtool.exe" -ErrorAction SilentlyContinue |
            Where-Object { $_.FullName -match '\\arm64\\' } |
            Sort-Object FullName -Descending |
            Select-Object -First 1 -ExpandProperty FullName
        if ($candidate) { return $candidate }
    }
    throw "signtool.exe not found in PATH or Windows 10/11 SDK."
}

function Invoke-AuthenticodeSign([string[]]$Files, [string]$SignToolExe) {
    if (-not $CertPath) { return }
    if (-not (Test-Path $CertPath)) {
        throw "Signing certificate not found at: $CertPath"
    }
    $batchSize = 25
    for ($i = 0; $i -lt $Files.Count; $i += $batchSize) {
        $end = [Math]::Min($i + $batchSize - 1, $Files.Count - 1)
        $batch = $Files[$i..$end]
        $signArgs = @("sign", "/f", $CertPath, "/fd", "SHA256")
        if ($CertPassword) {
            $signArgs += @("/p", $CertPassword)
        }
        if ($TimestampUrl) {
            $signArgs += @("/tr", $TimestampUrl, "/td", "SHA256")
        }
        $signArgs += $batch
        & $SignToolExe @signArgs
        if ($LASTEXITCODE -ne 0) {
            throw "signtool.exe failed while signing batch starting at $($batch[0])"
        }
    }
}

$MsiSourceDir = (Resolve-Path $MsiSourceDir).Path
$HarvestAppDir = (Resolve-Path $HarvestAppDir).Path

if (-not $WorkDir) {
    $WorkDir = Join-Path ([System.IO.Path]::GetTempPath()) ("nc-arm64-msi-" + [Guid]::NewGuid().ToString("N"))
}
if (Test-Path $WorkDir) {
    Remove-Item -Recurse -Force $WorkDir
}
New-Item -ItemType Directory -Force -Path $WorkDir | Out-Null

$outDir = Split-Path -Parent $OutputMsi
if ($outDir -and -not (Test-Path $outDir)) {
    New-Item -ItemType Directory -Force -Path $outDir | Out-Null
}

Copy-Item -Path "$MsiSourceDir\*" -Destination $WorkDir -Recurse -Force

# 1. Optional pre-MSI Authenticode signing of staged PE binaries (preserving Microsoft's own CRT signatures)
$signTool = $null
if ($CertPath) {
    $signTool = Resolve-SignTool
    $allPe = @(Get-ChildItem -Path $HarvestAppDir -Recurse -Include *.exe,*.dll | Select-Object -ExpandProperty FullName)
    $helperDll = Join-Path $WorkDir "NCMsiHelper64.dll"
    if (Test-Path $helperDll) {
        $allPe += $helperDll
    }
    $toSign = @()
    $skippedMs = 0
    foreach ($pe in $allPe) {
        $sig = Get-AuthenticodeSignature -FilePath $pe
        if ($sig.Status -eq 'Valid' -and $sig.SignerCertificate.Subject -match 'O=Microsoft Corporation') {
            $skippedMs++
            continue
        }
        $toSign += $pe
    }
    Write-Host "Authenticode-signing $($toSign.Count) PE binaries before MSI assembly (preserved $skippedMs Microsoft-signed binaries)..."
    if ($toSign.Count -gt 0) {
        Invoke-AuthenticodeSign -Files $toSign -SignToolExe $signTool
    }
} else {
    Write-Host "No signing certificate supplied; building unsigned ARM64 MSI."
}

# 2. Prepare upstream WiX v3 sources for clean `wix convert` -> WiX v5 compilation
$nextcloudWxs = Join-Path $WorkDir "Nextcloud.wxs"
$platformWxi = Join-Path $WorkDir "Platform.wxi"
$winShellExtWxs = Join-Path $WorkDir "WinShellExt.wxs"
$ncMsiHelperWxs = Join-Path $WorkDir "NCMsiHelper.wxs"

# Resolve preprocessor-templated attributes before `wix convert` so WiX v5 converts cleanly:
# - ProgramFiles64Folder lets `wix convert` emit <StandardDirectory Id="ProgramFiles64Folder">
# - Win64="yes" avoids WIX0043 on Win64="$(var.PlatformWin64)"
# - DirectoryRef Id="INSTALLDIR" avoids WIX0070 on removed TARGETDIR references
$ncPre = Get-Content $nextcloudWxs -Raw
$ncPre = $ncPre.Replace('$(var.PlatformProgramFilesFolder)', 'ProgramFiles64Folder')
$ncPre = $ncPre -replace 'Win64="\$\(var\.PlatformWin64\)"', 'Win64="yes"'
$ncPre = $ncPre.Replace('<DirectoryRef Id="TARGETDIR">', '<DirectoryRef Id="INSTALLDIR">')
Set-Content -Path $nextcloudWxs -Value $ncPre -Encoding utf8

$shellPre = Get-Content $winShellExtWxs -Raw
$shellPre = $shellPre -replace 'Win64="\$\(var\.PlatformWin64\)"', 'Win64="yes"'
Set-Content -Path $winShellExtWxs -Value $shellPre -Encoding utf8

# Convert WiX v3 authoring files in scratch WorkDir to WiX v5 schema.
# Note: `wix convert` exits with the count of conversions applied (not 0), so check output for `error WIX`.
$wixFiles = @(Get-ChildItem -Path "$WorkDir\*" -Include *.wxs,*.wxi,*.wxl -File)
if ($wixFiles.Count -eq 0) {
    throw "No WiX files found to convert in $WorkDir"
}
foreach ($f in $wixFiles) {
    Write-Host "Converting $($f.Name) to WiX v5 schema..."
    $prevEAP = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        $convOut = & wix convert $f.FullName 2>&1
        $convExit = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $prevEAP
    }
    $convOut | ForEach-Object { Write-Host $_ }
    $convErrors = @($convOut | Where-Object { $_ -match '\berror\s+WIX\d+' })
    if ($convErrors.Count -gt 0) {
        throw "wix convert reported errors on $($f.Name) (exit code $convExit)"
    }
}

# Fix preprocessor values for WiX v5 `Bitness` attribute ("always64" / "always32" instead of "yes" / "no")
$platformContent = Get-Content $platformWxi -Raw
$platformContent = $platformContent -replace 'PlatformWin64\s*=\s*"yes"', 'PlatformWin64 = "always64"'
$platformContent = $platformContent -replace 'PlatformWin64\s*=\s*"no"', 'PlatformWin64 = "always32"'
Set-Content -Path $platformWxi -Value $platformContent -Encoding utf8

# Ensure converted Nextcloud.wxs matches original ALLUSERS scope and uses ARM64 Util CA
$ncContent = Get-Content $nextcloudWxs -Raw
if ($ncContent -match '<Property\s+Id="ALLUSERS"\s+Value="2"\s*/>') {
    $ncContent = $ncContent -replace '<Package\s+', '<Package Scope="perUserOrMachine" '
    $ncContent = $ncContent -replace '<Property\s+Id="ALLUSERS"\s+Value="2"\s*/>\s*', ''
}
$ncContent = $ncContent -replace 'Wix4UtilCA_X86', 'Wix4UtilCA_A64'
$ncContent = $ncContent -replace 'Wix4UtilCA_X64', 'Wix4UtilCA_A64'
$ncContent = $ncContent -replace 'WixCA', 'Wix4UtilCA_A64'
$ncContent = $ncContent -replace '\s+Win64="yes"', ' Bitness="always64"'
$ncContent = $ncContent -replace '\s+Win64="no"', ' Bitness="always32"'
$ncContent = $ncContent -replace '\s+Win64="\$\(var\.PlatformWin64\)"', ' Bitness="$(var.PlatformWin64)"'
Set-Content -Path $nextcloudWxs -Value $ncContent -Encoding utf8

$shellExtContent = Get-Content $winShellExtWxs -Raw
$shellExtContent = $shellExtContent -replace '\s+Win64="\$\(var\.PlatformWin64\)"', ' Bitness="$(var.PlatformWin64)"'
Set-Content -Path $winShellExtWxs -Value $shellExtContent -Encoding utf8

# 3. Generate WiX v5 `collect.wxs` using built-in <Files> harvesting
$collectWxs = Join-Path $WorkDir "collect.wxs"
@'
<?xml version="1.0" encoding="utf-8"?>
<Wix xmlns="http://wixtoolset.org/schemas/v4/wxs">
  <?include OEM.wxi?>
  <Fragment>
    <ComponentGroup Id="ClientFiles" Directory="INSTALLDIR">
      <Component Id="MainExecutableComponent" Guid="*" Bitness="always64">
        <File Id="MainExecutable" Source="$(var.HarvestAppDir)\$(var.AppExe)" KeyPath="yes" />
      </Component>
      <Files Include="$(var.HarvestAppDir)\**">
        <Exclude Files="$(var.HarvestAppDir)\$(var.AppExe)" />
        <Exclude Files="$(var.HarvestAppDir)\NCContextMenu.dll" />
        <Exclude Files="$(var.HarvestAppDir)\NCOverlays.dll" />
        <Exclude Files="$(var.HarvestAppDir)\vc_redist.x86.exe" />
        <Exclude Files="$(var.HarvestAppDir)\vc_redist.x64.exe" />
        <Exclude Files="$(var.HarvestAppDir)\vc_redist.arm64.exe" />
      </Files>
    </ComponentGroup>
  </Fragment>
</Wix>
'@ | Set-Content -Path $collectWxs -Encoding utf8

# 4. Build native ARM64 MSI with WiX v5
$productCode = "{" + ([Guid]::NewGuid().ToString().ToUpperInvariant()) + "}"
Write-Host "Building native ARM64 MSI ($OutputMsi) with ProductCode=$productCode ..."

Push-Location $WorkDir
try {
    $wixSources = @(
        "NCMsiHelper.wxs",
        "WinShellExt.wxs",
        "collect.wxs",
        "Nextcloud.wxs",
        "RegistryCleanupCustomAction.wxs"
    )
    if (Test-Path (Join-Path $WorkDir "InstallScopeDlg.wxs")) {
        $wixSources += "InstallScopeDlg.wxs"
    }

    $wixArgs = @(
        "build",
        "-arch", "arm64",
        "-ext", "WixToolset.UI.wixext",
        "-ext", "WixToolset.Util.wixext",
        "-d", "codepage=1252",
        "-d", "ProductCode=$productCode",
        "-d", "Platform=arm64",
        "-d", "HarvestAppDir=$HarvestAppDir",
        "-culture", "en-us",
        "-sw1076",
        "-o", $OutputMsi
    )
    if (Test-Path (Join-Path $WorkDir "InstallScopeDlg_en-us.wxl")) {
        $wixArgs += @("-loc", "InstallScopeDlg_en-us.wxl")
    }
    $wixArgs += $wixSources
    & wix @wixArgs
    if ($LASTEXITCODE -ne 0) {
        throw "wix build failed with exit code $LASTEXITCODE"
    }
} finally {
    Pop-Location
}

if (-not (Test-Path $OutputMsi)) {
    throw "Expected output MSI not created at $OutputMsi"
}

# 5. Verify MSI Summary Information Template targets Arm64
$installer = New-Object -ComObject WindowsInstaller.Installer
$db = $installer.GetType().InvokeMember("OpenDatabase", "InvokeMethod", $null, $installer, @($OutputMsi, 0))
$summary = $db.GetType().InvokeMember("SummaryInformation", "GetProperty", $null, $db, @(0))
$template = $summary.GetType().InvokeMember("Property", "GetProperty", $null, $summary, @(7))
Write-Host "MSI SummaryInformation Template (PID_TEMPLATE): $template"
if ($template -notmatch 'Arm64') {
    throw "Built MSI does not target Arm64! Template was: $template"
}
[System.Runtime.InteropServices.Marshal]::ReleaseComObject($summary) | Out-Null
[System.Runtime.InteropServices.Marshal]::ReleaseComObject($db) | Out-Null
[System.Runtime.InteropServices.Marshal]::ReleaseComObject($installer) | Out-Null

# 6. Optional post-MSI Authenticode signing of final installer
if ($CertPath) {
    Write-Host "Authenticode-signing final MSI: $OutputMsi"
    Invoke-AuthenticodeSign -Files @($OutputMsi) -SignToolExe $signTool
}

Write-Host "Native ARM64 MSI created successfully: $OutputMsi ($((Get-Item $OutputMsi).Length) bytes)"
