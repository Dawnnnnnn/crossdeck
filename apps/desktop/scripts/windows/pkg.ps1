param(
  [Parameter(Mandatory = $true)]
  [string]$Version,
  [ValidateSet("x64", "x86")]
  [string]$Arch = "x64",
  [switch]$Portable,
  [string]$BuildRoot = (Join-Path $PSScriptRoot "..\..\..\..\build"),
  [string]$VdaDir = ""
)

$ErrorActionPreference = "Stop"

function Normalize-AppVersion {
  param(
    [Parameter(Mandatory = $true)]
    [string]$InputVersion
  )

  $prefix = ""
  $body = $InputVersion

  if ($body.StartsWith("v")) {
    $prefix = "v"
    $body = $body.Substring(1)
  }

  if ($body -match '^([0-9]+(\.[0-9]+){1,3})-([0-9]{8})-([0-9]+)$') {
    return "${prefix}$($Matches[1])-$($Matches[4])-$($Matches[3])"
  }

  return $InputVersion
}

function Convert-To-WindowsVersion {
  param(
    [Parameter(Mandatory = $true)]
    [string]$InputVersion
  )

  $body = $InputVersion -replace '^v', ''
  $baseMatch = [regex]::Match($body, '^[0-9]+(?:\.[0-9]+){0,3}')
  if (!$baseMatch.Success) {
    return "0.0.0.0"
  }

  $parts = [System.Collections.Generic.List[int]]::new()
  foreach ($part in $baseMatch.Value.Split('.')) {
    $value = [int]$part
    if ($value -gt 65535) {
      $value = 0
    }
    $parts.Add($value)
  }
  while ($parts.Count -lt 4) {
    $parts.Add(0)
  }

  return ($parts -join '.')
}

$normalizedVersion = Normalize-AppVersion -InputVersion $Version
$windowsVersion = Convert-To-WindowsVersion -InputVersion $normalizedVersion
$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$Arch = $Arch.ToLowerInvariant()
$releaseDir = (Resolve-Path -LiteralPath (Join-Path $BuildRoot "windows\$Arch\release")).Path

$application = Get-Item -LiteralPath (Join-Path $releaseDir "CrossDeck.exe")
if (($application.VersionInfo.FileDescription -eq "CrossDeck Portable") -ne $Portable.IsPresent) {
  throw "The CrossDeck build in $releaseDir does not match the requested package type."
}

# Check the application and runtime DLLs, not the NSIS bootstrap or the
# virtual display driver bundle (which deliberately contains both architectures).
$requiredFiles = @("CrossDeck.exe", "crossdeck_service.exe", "crossdeck_session_helper.exe",
    "crossdeck_privacy_cursor_helper.exe", "crossdeck_privacy_window.dll", "slint_cpp.dll", "wgc_plugin.dll")
if (!$Portable) {
  $requiredFiles += @("crossdeck_updater.exe", "crossdeck_unlock.dll", "crossdeck_install_files.exe")
}
$payload = @(foreach ($name in $requiredFiles) { Join-Path $releaseDir $name })
$payload += @(Get-ChildItem -LiteralPath $releaseDir -File -Filter "*.dll" |
    Where-Object { $_.Name -notin $requiredFiles } | ForEach-Object FullName)
$expectedMachine = if ($Arch -eq "x86") { 0x014c } else { 0x8664 }
foreach ($file in $payload) {
  $reader = [System.IO.BinaryReader]::new([System.IO.File]::OpenRead($file))
  try {
    $reader.BaseStream.Position = 0x3c
    $reader.BaseStream.Position = $reader.ReadInt32()
    if ($reader.ReadUInt32() -ne 0x4550 -or $reader.ReadUInt16() -ne $expectedMachine) {
      throw "Expected a Windows $Arch binary: $file"
    }
  } finally {
    $reader.Dispose()
  }
}

$driverDir = Join-Path $releaseDir "usbmmidd_v2"
foreach ($file in "deviceinstaller.exe", "deviceinstaller64.exe", "Win32\usbmmIdd.dll", "x64\usbmmIdd.dll") {
  if (!(Test-Path -LiteralPath (Join-Path $driverDir $file) -PathType Leaf)) {
    throw "Missing virtual display driver file: $driverDir\$file"
  }
}

$vdaStagedDir = $null
if ($Arch -eq "x64") {
  $vdaSourceDir = $null
  if (![string]::IsNullOrWhiteSpace($VdaDir)) {
    if (!(Test-Path -LiteralPath $VdaDir -PathType Container)) {
      throw "Specified CrossDeckVda directory not found: $VdaDir"
    }
    $vdaSourceDir = (Resolve-Path -LiteralPath $VdaDir).Path
  } else {
    foreach ($candidate in @(
        (Join-Path $releaseDir "crossdeck_vda"),
        (Join-Path $PSScriptRoot "..\..\resources\windows\crossdeck_vda"))) {
      if (Test-Path -LiteralPath $candidate -PathType Container) {
        $vdaSourceDir = (Resolve-Path -LiteralPath $candidate).Path
        break
      }
    }
  }

  if ($null -ne $vdaSourceDir) {
    $expectedVdaThumbprint = "06FAD5BE53F60335BD89396275110B73E7A782F2"
    $vdaFiles = @("CrossDeckVda.dll", "CrossDeckVda.inf", "CrossDeckVda.cat", "CrossDeckVda.cer")
    foreach ($file in $vdaFiles) {
      $fullPath = Join-Path $vdaSourceDir $file
      if (!(Test-Path -LiteralPath $fullPath -PathType Leaf)) {
        throw "Missing CrossDeckVda driver file: $fullPath"
      }
    }

    $vdaDllPath = Join-Path $vdaSourceDir "CrossDeckVda.dll"
    $vdaReader = [System.IO.BinaryReader]::new([System.IO.File]::OpenRead($vdaDllPath))
    try {
      $vdaReader.BaseStream.Position = 0x3c
      $vdaReader.BaseStream.Position = $vdaReader.ReadInt32()
      if ($vdaReader.ReadUInt32() -ne 0x4550 -or $vdaReader.ReadUInt16() -ne 0x8664) {
        throw "Expected a Windows x64 CrossDeckVda binary: $vdaDllPath"
      }
    } finally {
      $vdaReader.Dispose()
    }

    $vdaCerPath = Join-Path $vdaSourceDir "CrossDeckVda.cer"
    $vdaCert = [System.Security.Cryptography.X509Certificates.X509Certificate2]::new($vdaCerPath)
    try {
      if ($vdaCert.Thumbprint -ine $expectedVdaThumbprint) {
        throw "CrossDeckVda.cer SHA-1 thumbprint mismatch: got $($vdaCert.Thumbprint), expected $expectedVdaThumbprint"
      }
    } finally {
      $vdaCert.Dispose()
    }

    foreach ($signedName in @("CrossDeckVda.dll", "CrossDeckVda.cat")) {
      $signedPath = Join-Path $vdaSourceDir $signedName
      $sig = Get-AuthenticodeSignature -LiteralPath $signedPath
      if ($null -eq $sig -or $null -eq $sig.SignerCertificate -or
          $sig.Status -eq "NotSigned" -or $sig.Status -eq "HashMismatch") {
        throw "Invalid Authenticode signature on ${signedPath}: status=$($sig.Status)"
      }
      if ($sig.SignerCertificate.Thumbprint -ine $expectedVdaThumbprint) {
        throw "Unexpected signer thumbprint on ${signedPath}: got $($sig.SignerCertificate.Thumbprint), expected $expectedVdaThumbprint"
      }
    }

    $vdaStageDir = Join-Path $releaseDir "crossdeck_vda"
    if ($vdaSourceDir.TrimEnd('\') -ine $vdaStageDir.TrimEnd('\')) {
      New-Item -ItemType Directory -Path $vdaStageDir -Force | Out-Null
      foreach ($file in $vdaFiles) {
        Copy-Item -LiteralPath (Join-Path $vdaSourceDir $file) -Destination (Join-Path $vdaStageDir $file) -Force
      }
    }
    $vdaStagedDir = $vdaStageDir
  }
}

$vbCable = Join-Path $releaseDir "VBCABLE_Driver_Pack46.zip"
if (!(Test-Path -LiteralPath $vbCable -PathType Leaf)) { throw "Missing VB-CABLE driver package: $vbCable" }

if ($Portable) {
  $payload += $driverDir
  if ($null -ne $vdaStagedDir) {
    $payload += $vdaStagedDir
  }
  $payload += $vbCable
  $archive = Join-Path $scriptDir "crossdeck-win-$Arch-portable-$normalizedVersion.zip"
  $temporary = Join-Path $scriptDir ("portable-" + [guid]::NewGuid() + ".zip")
  try {
    Compress-Archive -LiteralPath $payload -DestinationPath $temporary
    Move-Item -LiteralPath $temporary -Destination $archive -Force
  } finally {
    if (Test-Path -LiteralPath $temporary) { Remove-Item -LiteralPath $temporary }
  }
  return
}

$repairScript = [System.IO.Path]::GetTempFileName()
Push-Location $scriptDir
try {
  # Pin the identity before extracting anything on the destination machine.
  $serviceBuild = & (Join-Path $releaseDir "crossdeck_service.exe") --build-id
  if ($LASTEXITCODE -ne 0 -or $serviceBuild -isnot [string] -or
      $serviceBuild -notmatch '^[a-zA-Z0-9._/: -]+$') {
    throw "The packaged service did not report a valid build identity for $Version."
  }
  $serviceVersion = Normalize-AppVersion -InputVersion ($serviceBuild.Split('/')[0])
  if ($serviceVersion.TrimStart('v') -ne $normalizedVersion.TrimStart('v')) {
    throw "The service version $serviceVersion differs from the package version $normalizedVersion."
  }
  $template = [System.IO.File]::ReadAllText((Join-Path $scriptDir "Repair-CrossDeck-Service.cmd.in"))
  $messages = [System.IO.File]::ReadAllText((Join-Path $scriptDir "repair_languages.cmd.in"))
  $script = $template.Replace('@REPAIR_MESSAGES@', $messages).Replace('@PACKAGE_BUILD_ID@', $serviceBuild) -replace '\r?\n', "`r`n"
  [System.IO.File]::WriteAllText($repairScript, $script, [System.Text.UTF8Encoding]::new($false))
  $nsisArgs = @(
    "/DVERSION=$normalizedVersion",
    "/DVERSION_NUMERIC=$windowsVersion",
    "/DSERVICE_BUILD_ID=$serviceBuild",
    "/DREPAIR_SCRIPT=$repairScript",
    "/DTARGET_ARCH=$Arch",
    "/DAPP_BUILD_DIR=$releaseDir"
  )
  if ($null -ne $vdaStagedDir) {
    $nsisArgs += "/DHAS_CROSSDECK_VDA=1"
  }
  $nsisArgs += "nsis_script.nsi"
  & makensis @nsisArgs
  if ($LASTEXITCODE -ne 0) {
    exit $LASTEXITCODE
  }
} finally {
  Pop-Location
  Remove-Item -LiteralPath $repairScript -Force
}
