# SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Generates a Nextcloud Desktop updater XML feed (`updateinfo.xml`) compatible with
# `OCC::UpdateInfo::parseString()` and `OCC::NSISUpdater` (`src/gui/updater/updateinfo.cpp`).

[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$Version,

    [Parameter(Mandatory = $true)]
    [string]$VersionString,

    [Parameter(Mandatory = $true)]
    [string]$DownloadUrl,

    [Parameter(Mandatory = $true)]
    [string]$WebUrl,

    [Parameter(Mandatory = $true)]
    [string]$OutputPath
)

$ErrorActionPreference = 'Stop'

if ($Version -notmatch '^\d+\.\d+\.\d+(\.\d+)?$') {
    throw "Invalid numeric version for updateinfo.xml: '$Version' (expected Major.Minor.Patch[.Build])"
}
if ($DownloadUrl -notmatch '^https://') {
    throw "Invalid DownloadUrl: '$DownloadUrl' (must use https://)"
}
if ($WebUrl -notmatch '^https://') {
    throw "Invalid WebUrl: '$WebUrl' (must use https://)"
}

$outDir = Split-Path -Parent $OutputPath
if ($outDir -and -not (Test-Path $outDir)) {
    New-Item -ItemType Directory -Force -Path $outDir | Out-Null
}

$settings = New-Object System.Xml.XmlWriterSettings
$settings.Indent = $true
$settings.Encoding = New-Object System.Text.UTF8Encoding($false)

$writer = [System.Xml.XmlWriter]::Create($OutputPath, $settings)
try {
    $writer.WriteStartDocument()
    $writer.WriteStartElement("owncloudclient")
    $writer.WriteElementString("version", $Version)
    $writer.WriteElementString("versionstring", $VersionString)
    $writer.WriteElementString("web", $WebUrl)
    $writer.WriteElementString("downloadurl", $DownloadUrl)
    $writer.WriteEndElement()
    $writer.WriteEndDocument()
} finally {
    $writer.Dispose()
}

# Validate generated XML structure
[xml]$doc = Get-Content -Path $OutputPath -Raw
if ($doc.DocumentElement.Name -ne "owncloudclient") {
    throw "Generated XML root element is not <owncloudclient>"
}
foreach ($field in @("version", "versionstring", "web", "downloadurl")) {
    if ([string]::IsNullOrWhiteSpace($doc.owncloudclient.$field)) {
        throw "Generated XML is missing required <$field> element"
    }
}
Write-Host "Generated and validated $OutputPath (version=$Version)"
