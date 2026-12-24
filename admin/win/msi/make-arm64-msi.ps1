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
if (-not [System.IO.Path]::IsPathRooted($OutputMsi)) {
    $OutputMsi = [System.IO.Path]::GetFullPath((Join-Path (Get-Location).Path $OutputMsi))
} else {
    $OutputMsi = [System.IO.Path]::GetFullPath($OutputMsi)
}

$workBase = if ($WorkDir) {
    New-Item -ItemType Directory -Force -Path $WorkDir | Out-Null
    (Resolve-Path $WorkDir).Path
} else {
    [System.IO.Path]::GetTempPath()
}
$ownedWorkDir = Join-Path $workBase ("nc-arm64-msi-" + [Guid]::NewGuid().ToString("N"))
New-Item -ItemType Directory -Force -Path $ownedWorkDir | Out-Null

$outDir = Split-Path -Parent $OutputMsi
if ($outDir -and -not (Test-Path $outDir)) {
    New-Item -ItemType Directory -Force -Path $outDir | Out-Null
}

try {
Copy-Item -Path "$MsiSourceDir\*" -Destination $ownedWorkDir -Recurse -Force

# 1. Optional pre-MSI Authenticode signing of staged PE binaries (preserving Microsoft's own CRT signatures)
$signTool = $null
if ($CertPath) {
    $signTool = Resolve-SignTool
    $allPe = @(Get-ChildItem -Path $HarvestAppDir -Recurse -Include *.exe,*.dll | Select-Object -ExpandProperty FullName)
    $helperDll = Join-Path $ownedWorkDir "NCMsiHelper64.dll"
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
$nextcloudWxs = Join-Path $ownedWorkDir "Nextcloud.wxs"
$winShellExtWxs = Join-Path $ownedWorkDir "WinShellExt.wxs"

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

# Convert WiX v3 authoring files in scratch directory to WiX v5 schema.
# Note: `wix convert` exits with the count of conversions applied (not 0), so check output for `error WIX`.
$wixFiles = @(Get-ChildItem -Path "$ownedWorkDir\*" -Include *.wxs,*.wxi,*.wxl -File)
if ($wixFiles.Count -eq 0) {
    throw "No WiX files found to convert in $ownedWorkDir"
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

# Ensure converted Nextcloud.wxs matches original ALLUSERS scope and uses ARM64 Util CA
$ncContent = Get-Content $nextcloudWxs -Raw
$isDualPurposeScope = $false
if ($ncContent -match '<Property\s+Id="ALLUSERS"\s+Value="2"\s*/>') {
    $isDualPurposeScope = $true
    $ncContent = $ncContent -replace '<Package\s+', '<Package Scope="perUserOrMachine" '
    $ncContent = $ncContent -replace '<Property\s+Id="ALLUSERS"\s+Value="2"\s*/>\s*', ''
}
$ncContent = $ncContent -replace 'Wix4UtilCA_X86', 'Wix4UtilCA_A64'
$ncContent = $ncContent -replace 'Wix4UtilCA_X64', 'Wix4UtilCA_A64'
$ncContent = $ncContent -replace 'WixCA', 'Wix4UtilCA_A64'
Set-Content -Path $nextcloudWxs -Value $ncContent -Encoding utf8

# 3. Generate WiX v5 `collect.wxs` with fresh per-build component GUIDs (matching upstream
#    `heat.exe -gg` in commit 4ce5dd8e2f so upgrades over a legacy product never share component GUIDs).
$oemWxiPath = Join-Path $ownedWorkDir "OEM.wxi"
$oemWxiContent = Get-Content $oemWxiPath -Raw
$appExeMatch = [regex]::Match($oemWxiContent, '<\?define\s+AppExe\s*=\s*"([^"]+)"\s*\?>')
if (-not $appExeMatch.Success) {
    throw "Could not determine AppExe from $oemWxiPath"
}
$appExeName = $appExeMatch.Groups[1].Value
$mainExePath = Join-Path $HarvestAppDir $appExeName
if (-not (Test-Path $mainExePath)) {
    throw "Expected main executable not found in harvest directory: $mainExePath"
}

$excludedTopLevel = @($appExeName, "NCContextMenu.dll", "NCOverlays.dll")
$excludedAnyDepth = @("vc_redist.x86.exe", "vc_redist.x64.exe", "vc_redist.arm64.exe")

$harvestPrefix = $HarvestAppDir.TrimEnd('\', '/') + '\'
$harvestedFiles = @(
    Get-ChildItem -Path $HarvestAppDir -Recurse -File |
        Sort-Object FullName |
        Where-Object {
            $rel = $_.FullName.Substring($harvestPrefix.Length)
            if ($excludedAnyDepth -contains $_.Name) { return $false }
            if ($rel -notmatch '[\\/]' -and ($excludedTopLevel -contains $_.Name)) { return $false }
            return $true
        }
)
if ($harvestedFiles.Count -eq 0) {
    throw "No files found to harvest under $HarvestAppDir"
}

$collectWxs = Join-Path $ownedWorkDir "collect.wxs"
$xmlSettings = New-Object System.Xml.XmlWriterSettings
$xmlSettings.Indent = $true
$xmlSettings.Encoding = New-Object System.Text.UTF8Encoding($false)

$writer = [System.Xml.XmlWriter]::Create($collectWxs, $xmlSettings)
try {
    $wixNs = "http://wixtoolset.org/schemas/v4/wxs"
    $writer.WriteStartDocument()
    $writer.WriteStartElement("Wix", $wixNs)
    $writer.WriteProcessingInstruction("include", "OEM.wxi")
    $writer.WriteStartElement("Fragment", $wixNs)
    $writer.WriteStartElement("ComponentGroup", $wixNs)
    $writer.WriteAttributeString("Id", "ClientFiles")
    $writer.WriteAttributeString("Directory", "INSTALLDIR")

    # Main executable component with fixed File Id referenced by WixShellExecTarget
    $writer.WriteStartElement("Component", $wixNs)
    $writer.WriteAttributeString("Id", "MainExecutableComponent")
    $writer.WriteAttributeString("Guid", ("{" + [Guid]::NewGuid().ToString().ToUpperInvariant() + "}"))
    $writer.WriteAttributeString("Bitness", "always64")
    $writer.WriteStartElement("File", $wixNs)
    $writer.WriteAttributeString("Id", "MainExecutable")
    $writer.WriteAttributeString("Source", $mainExePath)
    $writer.WriteAttributeString("KeyPath", "yes")
    $writer.WriteEndElement() # File
    $writer.WriteEndElement() # Component

    $fileIdx = 0
    foreach ($file in $harvestedFiles) {
        $fileIdx++
        $rel = $file.FullName.Substring($harvestPrefix.Length)
        $relDir = Split-Path -Parent $rel

        $writer.WriteStartElement("Component", $wixNs)
        $writer.WriteAttributeString("Id", "ClientFileComponent_$fileIdx")
        $writer.WriteAttributeString("Guid", ("{" + [Guid]::NewGuid().ToString().ToUpperInvariant() + "}"))
        $writer.WriteAttributeString("Bitness", "always64")
        if (-not [string]::IsNullOrEmpty($relDir)) {
            $writer.WriteAttributeString("Subdirectory", $relDir)
        }
        $writer.WriteStartElement("File", $wixNs)
        $writer.WriteAttributeString("Id", "ClientFile_$fileIdx")
        $writer.WriteAttributeString("Source", $file.FullName)
        $writer.WriteAttributeString("KeyPath", "yes")
        $writer.WriteEndElement() # File
        $writer.WriteEndElement() # Component
    }

    $writer.WriteEndElement() # ComponentGroup
    $writer.WriteEndElement() # Fragment
    $writer.WriteEndElement() # Wix
    $writer.WriteEndDocument()
} finally {
    $writer.Dispose()
}
Write-Host "Generated collect.wxs with $($harvestedFiles.Count + 1) unique-GUID components."

# 4. Build native ARM64 MSI with WiX v5
$productCode = "{" + ([Guid]::NewGuid().ToString().ToUpperInvariant()) + "}"
Write-Host "Building native ARM64 MSI ($OutputMsi) with ProductCode=$productCode ..."

Push-Location $ownedWorkDir
try {
    $wixSources = @(
        "NCMsiHelper.wxs",
        "WinShellExt.wxs",
        "collect.wxs",
        "Nextcloud.wxs",
        "RegistryCleanupCustomAction.wxs"
    )
    if (Test-Path (Join-Path $ownedWorkDir "InstallScopeDlg.wxs")) {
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
    if (Test-Path (Join-Path $ownedWorkDir "InstallScopeDlg_en-us.wxl")) {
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

# 5. Preserve upstream per-machine default for dual-purpose packages (ALLUSERS=2 without MSIINSTALLPERUSER=1)
#    and verify MSI Summary Information Template targets Arm64.
$expectedAllUsers = if ($isDualPurposeScope) { "2" } else { "1" }
$installer = $null
$db = $null
$summary = $null
$delView = $null
$propView = $null
try {
    $installer = New-Object -ComObject WindowsInstaller.Installer
    $openMode = if ($isDualPurposeScope) { 1 } else { 0 }
    $db = $installer.GetType().InvokeMember("OpenDatabase", "InvokeMethod", $null, $installer, @($OutputMsi, $openMode))

    if ($isDualPurposeScope) {
        # WiX v5 Scope="perUserOrMachine" injects MSIINSTALLPERUSER=1, which flips the default to
        # per-user and suppresses upstream's NcInstallScopeDlg. Remove it so ALLUSERS=2 defaults
        # to per-machine just like upstream WiX v3 authoring.
        $delView = $db.GetType().InvokeMember("OpenView", "InvokeMethod", $null, $db, @("DELETE FROM Property WHERE Property = 'MSIINSTALLPERUSER'"))
        $delView.GetType().InvokeMember("Execute", "InvokeMethod", $null, $delView, @($null)) | Out-Null
        $delView.GetType().InvokeMember("Close", "InvokeMethod", $null, $delView, @()) | Out-Null
        $db.GetType().InvokeMember("Commit", "InvokeMethod", $null, $db, @()) | Out-Null
    }

    $summary = $db.GetType().InvokeMember("SummaryInformation", "GetProperty", $null, $db, @(0))
    $template = $summary.GetType().InvokeMember("Property", "GetProperty", $null, $summary, @(7))
    Write-Host "MSI SummaryInformation Template (PID_TEMPLATE): $template"
    if ($template -notmatch 'Arm64') {
        throw "Built MSI does not target Arm64! Template was: $template"
    }

    $props = @{}
    $propView = $db.GetType().InvokeMember("OpenView", "InvokeMethod", $null, $db, @("SELECT Property, Value FROM Property WHERE Property = 'ALLUSERS' OR Property = 'MSIINSTALLPERUSER'"))
    $propView.GetType().InvokeMember("Execute", "InvokeMethod", $null, $propView, @($null)) | Out-Null
    while ($true) {
        $rec = $propView.GetType().InvokeMember("Fetch", "InvokeMethod", $null, $propView, @())
        if (-not $rec) { break }
        $k = $rec.GetType().InvokeMember("StringData", "GetProperty", $null, $rec, @(1))
        $v = $rec.GetType().InvokeMember("StringData", "GetProperty", $null, $rec, @(2))
        $props[$k] = $v
        [System.Runtime.InteropServices.Marshal]::ReleaseComObject($rec) | Out-Null
    }
    $propView.GetType().InvokeMember("Close", "InvokeMethod", $null, $propView, @()) | Out-Null
    Write-Host "MSI scope properties: ALLUSERS=$($props['ALLUSERS']), MSIINSTALLPERUSER=$($props['MSIINSTALLPERUSER'])"
    if ($props['ALLUSERS'] -ne $expectedAllUsers) {
        throw "Unexpected ALLUSERS value '$($props['ALLUSERS'])' (expected '$expectedAllUsers')"
    }
    if ($props.ContainsKey('MSIINSTALLPERUSER')) {
        throw "Unexpected MSIINSTALLPERUSER='$($props['MSIINSTALLPERUSER'])' present in MSI Property table"
    }
} finally {
    if ($propView) { [System.Runtime.InteropServices.Marshal]::ReleaseComObject($propView) | Out-Null }
    if ($delView) { [System.Runtime.InteropServices.Marshal]::ReleaseComObject($delView) | Out-Null }
    if ($summary) { [System.Runtime.InteropServices.Marshal]::ReleaseComObject($summary) | Out-Null }
    if ($db) { [System.Runtime.InteropServices.Marshal]::ReleaseComObject($db) | Out-Null }
    if ($installer) { [System.Runtime.InteropServices.Marshal]::ReleaseComObject($installer) | Out-Null }
}

# 6. Optional post-MSI Authenticode signing of final installer
if ($CertPath) {
    Write-Host "Authenticode-signing final MSI: $OutputMsi"
    Invoke-AuthenticodeSign -Files @($OutputMsi) -SignToolExe $signTool
}

Write-Host "Native ARM64 MSI created successfully: $OutputMsi ($((Get-Item $OutputMsi).Length) bytes)"
} finally {
    if ($ownedWorkDir -and (Test-Path $ownedWorkDir)) {
        Remove-Item -Recurse -Force $ownedWorkDir -ErrorAction SilentlyContinue
    }
}
