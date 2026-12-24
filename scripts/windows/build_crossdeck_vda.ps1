param(
  [string]$Version = "1.7.13.0",
  [string]$OutputDir = "build\crossdeck_vda",
  [string]$WdkNugetDir = "build\wdk-nuget",
  [string]$WdkPackageVersion = "10.0.26100.6584",
  [string]$CertPfxPath = "",
  [string]$CertPfxBase64 = $env:WINDOWS_VDA_CERT_PFX_BASE64,
  [string]$CertPassword = $env:WINDOWS_VDA_CERT_PASSWORD,
  [string]$ExpectedThumbprint = "06FAD5BE53F60335BD89396275110B73E7A782F2",
  [switch]$AllowUnsigned,
  [switch]$SkipVerifyTrust
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

function Convert-To-DriverVersion {
  param(
    [Parameter(Mandatory = $true)]
    [string]$InputVersion
  )

  $body = $InputVersion.Trim() -replace '^v', ''
  $parts = [System.Collections.Generic.List[int]]::new()

  if ($body -match '^(\d+)\.(\d+)\.(\d+)-(\d+)-\d{8}$') {
    $parts.Add([int]$Matches[1])
    $parts.Add([int]$Matches[2])
    $parts.Add([int]$Matches[3])
    $parts.Add([int]$Matches[4])
  } elseif ($body -match '^(\d+)\.(\d+)\.(\d+)-\d{8}-(\d+)$') {
    $parts.Add([int]$Matches[1])
    $parts.Add([int]$Matches[2])
    $parts.Add([int]$Matches[3])
    $parts.Add([int]$Matches[4])
  } elseif ($body -match '^(\d+)\.(\d+)\.(\d+)-(\d+)$') {
    $parts.Add([int]$Matches[1])
    $parts.Add([int]$Matches[2])
    $parts.Add([int]$Matches[3])
    $parts.Add([int]$Matches[4])
  } else {
    $baseMatch = [regex]::Match($body, '^\d+(?:\.\d+){0,3}')
    if (-not $baseMatch.Success) {
      throw "Invalid driver version format: $InputVersion"
    }
    foreach ($token in $baseMatch.Value.Split('.')) {
      $parts.Add([int]$token)
    }
    while ($parts.Count -lt 4) {
      $parts.Add(0)
    }
  }

  for ($i = 0; $i -lt $parts.Count; $i++) {
    if ($parts[$i] -lt 0 -or $parts[$i] -gt 65535) {
      $parts[$i] = 0
    }
  }

  return ($parts -join '.')
}

function Resolve-RequiredPath {
  param(
    [Parameter(Mandatory = $true)]
    [string]$Path,
    [Parameter(Mandatory = $true)]
    [string]$Label,
    [ValidateSet("Any", "Leaf", "Container")]
    [string]$PathType = "Any"
  )

  if (-not (Test-Path -LiteralPath $Path -PathType $PathType)) {
    throw "Missing required $Label at: $Path"
  }
  return (Resolve-Path -LiteralPath $Path).Path
}

function Ensure-WdkNugetPackages {
  param(
    [Parameter(Mandatory = $true)]
    [string]$TargetDir,
    [Parameter(Mandatory = $true)]
    [string]$PkgVersion,
    [Parameter(Mandatory = $true)]
    [string]$TempWorkDir
  )

  New-Item -ItemType Directory -Force -Path $TargetDir | Out-Null

  $packages = @(
    @{ Id = "Microsoft.Windows.WDK.x64"; Sentinel = "c\Include\10.0.26100.0\um\iddcx\1.10\IddCx.h" },
    @{ Id = "Microsoft.Windows.SDK.CPP"; Sentinel = "c\Include\10.0.26100.0\um\Windows.h" },
    @{ Id = "Microsoft.Windows.SDK.CPP.x64"; Sentinel = "c\um\x64\OneCoreUAP.Lib" }
  )

  $missing = @()
  foreach ($pkg in $packages) {
    $pkgDir = Join-Path $TargetDir "$($pkg.Id).$PkgVersion"
    $sentinel = Join-Path $pkgDir $pkg.Sentinel
    if (-not (Test-Path -LiteralPath $sentinel -PathType Leaf)) {
      $missing += $pkg.Id
    }
  }

  if ($missing.Count -eq 0) {
    Write-Host "Reusing cached WDK/SDK NuGet packages ($PkgVersion) at $TargetDir"
    return
  }

  $nugetCmd = Get-Command nuget.exe -ErrorAction SilentlyContinue
  $nugetExe = if ($nugetCmd) { $nugetCmd.Source } else { "" }
  if (-not $nugetExe) {
    $candidates = @(
      "C:\ProgramData\Chocolatey\bin\nuget.exe",
      "C:\Tools\nuget.exe"
    )
    $nugetExe = $candidates | Where-Object { Test-Path -LiteralPath $_ -PathType Leaf } | Select-Object -First 1
  }
  if (-not $nugetExe) {
    $nugetExe = Join-Path $TempWorkDir "nuget.exe"
    Write-Host "Downloading nuget.exe to $nugetExe..."
    & curl.exe -fsSL --retry 3 --retry-delay 5 "https://dist.nuget.org/win-x86-commandline/latest/nuget.exe" -o $nugetExe
    if ($LASTEXITCODE -ne 0) {
      throw "Failed to download nuget.exe (exit code $LASTEXITCODE)"
    }
  }

  foreach ($pkgId in $missing) {
    Write-Host "Installing NuGet package $pkgId ($PkgVersion)..."
    for ($attempt = 1; $attempt -le 3; $attempt++) {
      & $nugetExe install $pkgId -Version $PkgVersion -OutputDirectory $TargetDir -NonInteractive -DirectDownload
      if ($LASTEXITCODE -eq 0) { break }
      if ($attempt -eq 3) {
        throw "Failed to install NuGet package $pkgId ($PkgVersion) after 3 attempts"
      }
      Write-Host "nuget install $pkgId attempt $attempt failed; retrying in 5s..."
      Start-Sleep -Seconds 5
    }
  }
}

function Import-Vs2022X64Env {
  $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
  if (-not (Test-Path -LiteralPath $vswhere -PathType Leaf)) {
    throw "vswhere.exe not found at $vswhere"
  }

  $vsPath = & $vswhere -products * -version "[17.0,18.0)" -latest `
    -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
  if (-not $vsPath) {
    $vsPath = & $vswhere -products * -latest `
      -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
  }
  if (-not $vsPath) {
    throw "Visual Studio with x64 C++ build tools not found."
  }

  $vcvars64 = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat"
  if (-not (Test-Path -LiteralPath $vcvars64 -PathType Leaf)) {
    throw "vcvars64.bat not found at $vcvars64"
  }

  Write-Host "Importing VS x64 toolchain from: $vsPath"
  $envLines = & cmd.exe /d /s /c "`"$vcvars64`" >nul && set"
  if ($LASTEXITCODE -ne 0) {
    throw "vcvars64.bat failed with exit code $LASTEXITCODE"
  }

  foreach ($line in $envLines) {
    $eqIdx = $line.IndexOf('=')
    if ($eqIdx -gt 0) {
      $name = $line.Substring(0, $eqIdx)
      $value = $line.Substring($eqIdx + 1)
      [System.Environment]::SetEnvironmentVariable($name, $value, "Process")
    }
  }
}

function Invoke-SignToolFile {
  param(
    [Parameter(Mandatory = $true)]
    [string]$SignToolExe,
    [Parameter(Mandatory = $true)]
    [string]$PfxPath,
    [Parameter(Mandatory = $true)]
    [AllowEmptyString()]
    [string]$Password,
    [Parameter(Mandatory = $true)]
    [string]$TargetFile
  )

  $tsaServers = @(
    "http://timestamp.digicert.com",
    "http://timestamp.sectigo.com"
  )

  $leafName = Split-Path -Leaf $TargetFile
  foreach ($tsa in $tsaServers) {
    for ($attempt = 1; $attempt -le 2; $attempt++) {
      Write-Host "Signing $leafName (SHA-256 + RFC3161 TSA $tsa, attempt $attempt)..."
      $signArgs = @("sign", "/v", "/fd", "SHA256", "/f", $PfxPath)
      if ($Password.Length -gt 0) {
        $signArgs += @("/p", $Password)
      }
      $signArgs += @("/tr", $tsa, "/td", "SHA256", $TargetFile)
      & $SignToolExe @signArgs
      if ($LASTEXITCODE -eq 0) {
        return
      }
      Start-Sleep -Seconds 3
    }
  }

  Write-Host "::warning::RFC3161 timestamp servers unreachable while signing $leafName; falling back to SHA-256 signature without timestamp."
  $fallbackArgs = @("sign", "/v", "/fd", "SHA256", "/f", $PfxPath)
  if ($Password.Length -gt 0) {
    $fallbackArgs += @("/p", $Password)
  }
  $fallbackArgs += @($TargetFile)
  & $SignToolExe @fallbackArgs
  if ($LASTEXITCODE -ne 0) {
    throw "signtool sign failed for $TargetFile (exit code $LASTEXITCODE)"
  }
}

function Add-CertToMachineStoreIfMissing {
  param(
    [Parameter(Mandatory = $true)]
    [string]$StoreName,
    [Parameter(Mandatory = $true)]
    [System.Security.Cryptography.X509Certificates.X509Certificate2]$Certificate
  )

  $store = [System.Security.Cryptography.X509Certificates.X509Store]::new(
    $StoreName,
    [System.Security.Cryptography.X509Certificates.StoreLocation]::LocalMachine
  )
  $store.Open([System.Security.Cryptography.X509Certificates.OpenFlags]::ReadWrite)
  try {
    $existing = $store.Certificates.Find(
      [System.Security.Cryptography.X509Certificates.X509FindType]::FindByThumbprint,
      $Certificate.Thumbprint,
      $false
    )
    if ($existing.Count -gt 0) {
      return $false
    }
    $store.Add($Certificate)
    return $true
  } finally {
    $store.Close()
  }
}

function Remove-CertFromMachineStoreByThumbprint {
  param(
    [Parameter(Mandatory = $true)]
    [string]$StoreName,
    [Parameter(Mandatory = $true)]
    [string]$Thumbprint
  )

  $store = [System.Security.Cryptography.X509Certificates.X509Store]::new(
    $StoreName,
    [System.Security.Cryptography.X509Certificates.StoreLocation]::LocalMachine
  )
  $store.Open([System.Security.Cryptography.X509Certificates.OpenFlags]::ReadWrite)
  try {
    $foundCerts = $store.Certificates.Find(
      [System.Security.Cryptography.X509Certificates.X509FindType]::FindByThumbprint,
      $Thumbprint,
      $false
    )
    foreach ($cert in $foundCerts) {
      $store.Remove($cert)
    }
  } finally {
    $store.Close()
  }
}

$repoRoot = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot "..\..")).Path
$driverSrcDir = Resolve-RequiredPath -Path (Join-Path $repoRoot "drivers\crossdeck_vda") -Label "driver source directory" -PathType Container
$driverVersion = Convert-To-DriverVersion -InputVersion $Version
$driverVersionComma = $driverVersion.Replace('.', ',')
$driverDateUtc = (Get-Date).ToUniversalTime().ToString("MM/dd/yyyy")

$resolvedNugetDir = if ([System.IO.Path]::IsPathRooted($WdkNugetDir)) {
  $WdkNugetDir
} else {
  Join-Path $repoRoot $WdkNugetDir
}
$resolvedOutputDir = if ([System.IO.Path]::IsPathRooted($OutputDir)) {
  $OutputDir
} else {
  Join-Path $repoRoot $OutputDir
}

$workDir = Join-Path ([System.IO.Path]::GetTempPath()) ("crossdeck-vda-" + [guid]::NewGuid().ToString("N"))
New-Item -ItemType Directory -Force -Path $workDir | Out-Null

$addedRootCert = $false
$addedPublisherCert = $false
$verifiedThumbprint = ""
$pfxCertObj = $null
$publicCertObj = $null

try {
  Write-Host "Building CrossDeckVda x64 driver (DriverVer=$driverDateUtc,$driverVersion)..."

  Ensure-WdkNugetPackages -TargetDir $resolvedNugetDir -PkgVersion $WdkPackageVersion -TempWorkDir $workDir
  Import-Vs2022X64Env

  $vcToolsDir = $env:VCToolsInstallDir
  if (-not $vcToolsDir) {
    throw "VCToolsInstallDir is not set after importing VS x64 environment."
  }
  $vcToolsDir = $vcToolsDir.TrimEnd('\')

  $wdkRoot = Resolve-RequiredPath -Path (Join-Path $resolvedNugetDir "Microsoft.Windows.WDK.x64.$WdkPackageVersion") -Label "WDK NuGet package" -PathType Container
  $sdkCppRoot = Resolve-RequiredPath -Path (Join-Path $resolvedNugetDir "Microsoft.Windows.SDK.CPP.$WdkPackageVersion") -Label "SDK CPP NuGet package" -PathType Container
  $sdkX64Root = Resolve-RequiredPath -Path (Join-Path $resolvedNugetDir "Microsoft.Windows.SDK.CPP.x64.$WdkPackageVersion") -Label "SDK CPP x64 NuGet package" -PathType Container

  $wdkIncUmdf = Resolve-RequiredPath -Path (Join-Path $wdkRoot "c\Include\wdf\umdf\2.25") -Label "WDK UMDF 2.25 include" -PathType Container
  $wdkIncIddcx = Resolve-RequiredPath -Path (Join-Path $wdkRoot "c\Include\10.0.26100.0\um\iddcx\1.10") -Label "WDK IddCx 1.10 include" -PathType Container
  $wdkIncUm = Resolve-RequiredPath -Path (Join-Path $wdkRoot "c\Include\10.0.26100.0\um") -Label "WDK um include" -PathType Container
  $wdkIncShared = Resolve-RequiredPath -Path (Join-Path $wdkRoot "c\Include\10.0.26100.0\shared") -Label "WDK shared include" -PathType Container

  $sdkIncUm = Resolve-RequiredPath -Path (Join-Path $sdkCppRoot "c\Include\10.0.26100.0\um") -Label "SDK um include" -PathType Container
  $sdkIncShared = Resolve-RequiredPath -Path (Join-Path $sdkCppRoot "c\Include\10.0.26100.0\shared") -Label "SDK shared include" -PathType Container
  $sdkIncUcrt = Resolve-RequiredPath -Path (Join-Path $sdkCppRoot "c\Include\10.0.26100.0\ucrt") -Label "SDK ucrt include" -PathType Container
  $sdkIncWinrt = Resolve-RequiredPath -Path (Join-Path $sdkCppRoot "c\Include\10.0.26100.0\winrt") -Label "SDK winrt include" -PathType Container
  $vcInc = Resolve-RequiredPath -Path (Join-Path $vcToolsDir "include") -Label "MSVC include" -PathType Container

  $vcLibOneCore = Resolve-RequiredPath -Path (Join-Path $vcToolsDir "lib\onecore\x64") -Label "MSVC OneCore x64 lib" -PathType Container
  $wdkLibUmdf = Resolve-RequiredPath -Path (Join-Path $wdkRoot "c\Lib\wdf\umdf\x64\2.25") -Label "WDK UMDF 2.25 x64 lib" -PathType Container
  $wdkLibIddcx = Resolve-RequiredPath -Path (Join-Path $wdkRoot "c\Lib\10.0.26100.0\um\x64\iddcx\1.10") -Label "WDK IddCx 1.10 x64 lib" -PathType Container
  $wdkLibUm = Resolve-RequiredPath -Path (Join-Path $wdkRoot "c\Lib\10.0.26100.0\um\x64") -Label "WDK um x64 lib" -PathType Container
  $sdkLibUm = Resolve-RequiredPath -Path (Join-Path $sdkX64Root "c\um\x64") -Label "SDK um x64 lib" -PathType Container
  $sdkLibUcrt = Resolve-RequiredPath -Path (Join-Path $sdkX64Root "c\ucrt\x64") -Label "SDK ucrt x64 lib" -PathType Container

  $stampinf = Resolve-RequiredPath -Path (Join-Path $wdkRoot "c\bin\10.0.26100.0\x64\stampinf.exe") -Label "stampinf.exe" -PathType Leaf
  $inf2cat = Resolve-RequiredPath -Path (Join-Path $wdkRoot "c\bin\10.0.26100.0\x86\Inf2Cat.exe") -Label "Inf2Cat.exe" -PathType Leaf
  $rcExe = Resolve-RequiredPath -Path (Join-Path $sdkCppRoot "c\bin\10.0.26100.0\x64\rc.exe") -Label "rc.exe" -PathType Leaf
  $signtool = Resolve-RequiredPath -Path (Join-Path $sdkCppRoot "c\bin\10.0.26100.0\x64\signtool.exe") -Label "signtool.exe" -PathType Leaf

  $clExe = (Get-Command cl.exe -ErrorAction Stop).Source
  $linkExe = (Get-Command link.exe -ErrorAction Stop).Source
  $dumpbinExe = (Get-Command dumpbin.exe -ErrorAction Stop).Source

  # Isolate INCLUDE/LIB so preinstalled runner SDK versions never mix with 10.0.26100.6584.
  $env:INCLUDE = ""
  $env:LIB = ""

  # Clean staging directory so Inf2Cat only ever inspects CrossDeckVda.dll and CrossDeckVda.inf.
  if (Test-Path -LiteralPath $resolvedOutputDir) {
    Remove-Item -LiteralPath $resolvedOutputDir -Recurse -Force
  }
  New-Item -ItemType Directory -Force -Path $resolvedOutputDir | Out-Null
  $stageDir = (Resolve-Path -LiteralPath $resolvedOutputDir).Path.TrimEnd('\')

  $objFile = Join-Path $workDir "Driver.obj"
  $resFile = Join-Path $workDir "CrossDeckVda.res"
  $impLibFile = Join-Path $workDir "CrossDeckVda.lib"
  $dllPath = Join-Path $stageDir "CrossDeckVda.dll"
  $infPath = Join-Path $stageDir "CrossDeckVda.inf"
  $catPath = Join-Path $stageDir "CrossDeckVda.cat"
  $cerPath = Join-Path $stageDir "CrossDeckVda.cer"

  Write-Host "Compiling Driver.cpp (/MT /W4 /WX /guard:cf)..."
  $clArgs = @(
    "/nologo", "/c", "/O2", "/MT", "/EHsc", "/std:c++17",
    "/W4", "/WX", "/external:anglebrackets", "/external:W0",
    "/guard:cf", "/GS",
    "/D_WIN64", "/D_AMD64_", "/DAMD64",
    "/DUNICODE", "/D_UNICODE",
    "/DUMDF_DRIVER", "/DUMDF_VERSION_MAJOR=2", "/DUMDF_VERSION_MINOR=25", "/DUMDF_USING_NTSTATUS",
    "/DIDDCX_VERSION_MAJOR=1", "/DIDDCX_VERSION_MINOR=10", "/DIDDCX_MINIMUM_VERSION_REQUIRED=4",
    "/D_ATL_NO_WIN_SUPPORT", "/DNOMINMAX",
    "/I", $driverSrcDir,
    "/external:I", $wdkIncUmdf,
    "/external:I", $wdkIncIddcx,
    "/external:I", $wdkIncUm,
    "/external:I", $wdkIncShared,
    "/external:I", $sdkIncUm,
    "/external:I", $sdkIncShared,
    "/external:I", $sdkIncUcrt,
    "/external:I", $sdkIncWinrt,
    "/external:I", $vcInc,
    "/Fo$objFile",
    (Join-Path $driverSrcDir "Driver.cpp")
  )
  & $clExe @clArgs
  if ($LASTEXITCODE -ne 0) {
    throw "cl.exe failed compiling Driver.cpp (exit code $LASTEXITCODE)"
  }

  # Generate a wrapper .rc in workDir to avoid shell quote escaping ambiguities with rc.exe /d.
  $rcWrapperPath = Join-Path $workDir "CrossDeckVda_versioned.rc"
  $rcWrapperContent = @"
#define CROSSDECK_VDA_VERSION_STRING "$driverVersion"
#define CROSSDECK_VDA_VERSION_NUMERIC $driverVersionComma
#include "CrossDeckVda.rc"
"@
  [System.IO.File]::WriteAllText($rcWrapperPath, $rcWrapperContent, [System.Text.UTF8Encoding]::new($false))

  Write-Host "Compiling CrossDeckVda.rc..."
  $rcArgs = @(
    "/nologo",
    "/i", $driverSrcDir,
    "/i", $sdkIncUm,
    "/i", $sdkIncShared,
    "/i", $sdkIncUcrt,
    "/i", $vcInc,
    "/fo", $resFile,
    $rcWrapperPath
  )
  & $rcExe @rcArgs
  if ($LASTEXITCODE -ne 0) {
    throw "rc.exe failed compiling CrossDeckVda.rc (exit code $LASTEXITCODE)"
  }

  Write-Host "Linking CrossDeckVda.dll (OneCore static CRT, zero vcruntime dependency)..."
  $linkArgs = @(
    "/nologo", "/DLL", "/SUBSYSTEM:WINDOWS,10.00",
    "/DYNAMICBASE", "/NXCOMPAT", "/HIGHENTROPYVA", "/GUARD:CF",
    "/OPT:REF", "/OPT:ICF",
    "/INCLUDE:FxDriverEntryUm",
    "/NODEFAULTLIB:kernel32.lib", "/NODEFAULTLIB:user32.lib",
    "/LIBPATH:$vcLibOneCore",
    "/LIBPATH:$wdkLibUmdf",
    "/LIBPATH:$wdkLibIddcx",
    "/LIBPATH:$wdkLibUm",
    "/LIBPATH:$sdkLibUm",
    "/LIBPATH:$sdkLibUcrt",
    "/IMPLIB:$impLibFile",
    "/OUT:$dllPath",
    $objFile,
    $resFile,
    "WdfDriverStubUm.lib",
    "iddcxstub.lib",
    "OneCoreUAP.lib",
    "dxgi.lib",
    "d3d11.lib",
    "avrt.lib",
    "ntdll.lib"
  )
  & $linkExe @linkArgs
  if ($LASTEXITCODE -ne 0) {
    throw "link.exe failed linking CrossDeckVda.dll (exit code $LASTEXITCODE)"
  }

  # Gate 1: Verify PE Machine == 0x8664 (x64)
  $reader = [System.IO.BinaryReader]::new([System.IO.File]::OpenRead($dllPath))
  try {
    $reader.BaseStream.Position = 0x3c
    $peOffset = $reader.ReadInt32()
    $reader.BaseStream.Position = $peOffset
    $peSig = $reader.ReadUInt32()
    $machine = $reader.ReadUInt16()
    if ($peSig -ne 0x4550 -or $machine -ne 0x8664) {
      throw ("Invalid PE header in CrossDeckVda.dll: sig=0x{0:X}, machine=0x{1:X} (expected 0x8664)" -f $peSig, $machine)
    }
  } finally {
    $reader.Dispose()
  }

  # Gate 2: Verify FxDriverEntryUm export
  $exportsOut = (& $dumpbinExe /nologo /exports $dllPath) -join "`n"
  if ($LASTEXITCODE -ne 0) {
    throw "dumpbin /exports failed (exit code $LASTEXITCODE)"
  }
  if ($exportsOut -notmatch '\bFxDriverEntryUm\b') {
    throw "CrossDeckVda.dll is missing required UMDF2 export FxDriverEntryUm!"
  }

  # Gate 3: Verify zero vcruntime / msvcp dynamic runtime dependencies
  $depsOut = (& $dumpbinExe /nologo /dependents $dllPath) -join "`n"
  if ($LASTEXITCODE -ne 0) {
    throw "dumpbin /dependents failed (exit code $LASTEXITCODE)"
  }
  if ($depsOut -match '(?i)(vcruntime|msvcp)[^\s]*\.dll') {
    throw "CrossDeckVda.dll unexpectedly depends on dynamic VC++ runtime ($($Matches[0]))!"
  }
  Write-Host "Binary verification passed: PE x64 (0x8664), FxDriverEntryUm exported, zero vcruntime/msvcp imports."

  # Stamp INF
  Copy-Item -LiteralPath (Join-Path $driverSrcDir "CrossDeckVda.inf") -Destination $infPath -Force
  Write-Host "Stamping CrossDeckVda.inf (-a amd64 -u 2.25.0 -v $driverVersion -d $driverDateUtc)..."
  & $stampinf -f $infPath -a amd64 -u 2.25.0 -v $driverVersion -d $driverDateUtc
  if ($LASTEXITCODE -ne 0) {
    throw "stampinf.exe failed (exit code $LASTEXITCODE)"
  }

  $stampedInfText = Get-Content -LiteralPath $infPath -Raw
  if ($stampedInfText -notmatch 'UmdfLibraryVersion\s*=\s*2\.25\.0') {
    throw "Stamped CrossDeckVda.inf is missing UmdfLibraryVersion=2.25.0"
  }
  if ($stampedInfText -notmatch '\[Standard\.NTamd64\]') {
    throw "Stamped CrossDeckVda.inf is missing [Standard.NTamd64]"
  }
  if ($stampedInfText -notmatch 'DriverVer\s*=') {
    throw "Stamped CrossDeckVda.inf is missing DriverVer="
  }
  if ($stampedInfText -match '\$ARCH\$|\$UMDFVERSION\$') {
    throw "Stamped CrossDeckVda.inf still contains unexpanded template tokens"
  }
  Write-Host "INF verification passed: UmdfLibraryVersion=2.25.0, [Standard.NTamd64], DriverVer stamped."

  # Resolve signing certificate
  $effectivePfx = ""
  if (-not [string]::IsNullOrWhiteSpace($CertPfxPath)) {
    $effectivePfx = Resolve-RequiredPath -Path $CertPfxPath -Label "signing PFX" -PathType Leaf
  } elseif (-not [string]::IsNullOrWhiteSpace($CertPfxBase64)) {
    $effectivePfx = Join-Path $workDir "crossdeck_vda_signing.pfx"
    $pfxBytes = [System.Convert]::FromBase64String(($CertPfxBase64 -replace '\s+', ''))
    [System.IO.File]::WriteAllBytes($effectivePfx, $pfxBytes)
  }

  if ([string]::IsNullOrWhiteSpace($effectivePfx)) {
    if (-not $AllowUnsigned) {
      throw "Signing certificate not provided. Configure WINDOWS_VDA_CERT_PFX_BASE64 / WINDOWS_VDA_CERT_PASSWORD (or pass -AllowUnsigned for local unsigned smoke builds)."
    }
    Write-Host "::warning::Building unsigned CrossDeckVda bundle (-AllowUnsigned)."
    & $inf2cat "/driver:$stageDir" /os:10_X64 /uselocaltime
    if ($LASTEXITCODE -ne 0) {
      throw "Inf2Cat.exe failed (exit code $LASTEXITCODE)"
    }
  } else {
    $pfxPassword = if ($null -ne $CertPassword) { $CertPassword } else { "" }
    $pfxCertObj = [System.Security.Cryptography.X509Certificates.X509Certificate2]::new(
      $effectivePfx,
      $pfxPassword,
      [System.Security.Cryptography.X509Certificates.X509KeyStorageFlags]::Exportable
    )

    $tempCerPath = Join-Path $workDir "CrossDeckVda.cer"
    $cerBytes = $pfxCertObj.Export([System.Security.Cryptography.X509Certificates.X509ContentType]::Cert)
    [System.IO.File]::WriteAllBytes($tempCerPath, $cerBytes)

    $publicCertObj = [System.Security.Cryptography.X509Certificates.X509Certificate2]::new($tempCerPath)
    $certThumbprint = $publicCertObj.Thumbprint.ToUpperInvariant()
    $fileSha1 = (Get-FileHash -LiteralPath $tempCerPath -Algorithm SHA1).Hash.ToUpperInvariant()

    if ($certThumbprint -ne $fileSha1) {
      throw "Exported .cer thumbprint mismatch: X509=$certThumbprint vs FileHash=$fileSha1"
    }
    if (-not [string]::IsNullOrWhiteSpace($ExpectedThumbprint)) {
      $expectedUpper = $ExpectedThumbprint.Trim().ToUpperInvariant()
      if ($certThumbprint -ne $expectedUpper) {
        throw "Certificate SHA-1 thumbprint mismatch! Expected $expectedUpper, got $certThumbprint (Subject: $($publicCertObj.Subject))"
      }
    }
    $verifiedThumbprint = $certThumbprint
    Write-Host "Verified signing certificate: Subject=$($publicCertObj.Subject), SHA-1=$verifiedThumbprint, ValidUntil=$($publicCertObj.NotAfter.ToUniversalTime().ToString('yyyy-MM-dd'))Z"

    # Strict required order:
    #   1. Sign CrossDeckVda.dll
    #   2. Inf2Cat (hashes the signed .dll + stamped .inf into CrossDeckVda.cat)
    #   3. Sign CrossDeckVda.cat
    #   4. Place verified CrossDeckVda.cer into staging output
    Invoke-SignToolFile -SignToolExe $signtool -PfxPath $effectivePfx -Password $pfxPassword -TargetFile $dllPath

    Write-Host "Generating CrossDeckVda.cat via Inf2Cat (/os:10_X64 /uselocaltime)..."
    & $inf2cat "/driver:$stageDir" /os:10_X64 /uselocaltime
    if ($LASTEXITCODE -ne 0) {
      throw "Inf2Cat.exe failed (exit code $LASTEXITCODE)"
    }
    if (-not (Test-Path -LiteralPath $catPath -PathType Leaf)) {
      throw "Inf2Cat.exe did not produce expected catalog: $catPath"
    }

    Invoke-SignToolFile -SignToolExe $signtool -PfxPath $effectivePfx -Password $pfxPassword -TargetFile $catPath
    Copy-Item -LiteralPath $tempCerPath -Destination $cerPath -Force

    if (-not $SkipVerifyTrust) {
      Write-Host "Temporarily trusting CrossDeckVda.cer in LocalMachine stores for signtool /pa verification..."
      $addedRootCert = Add-CertToMachineStoreIfMissing -StoreName "Root" -Certificate $publicCertObj
      $addedPublisherCert = Add-CertToMachineStoreIfMissing -StoreName "TrustedPublisher" -Certificate $publicCertObj

      foreach ($verifySpec in @(
        @{ Desc = "CrossDeckVda.dll"; Args = @("verify", "/pa", "/v", $dllPath) },
        @{ Desc = "CrossDeckVda.cat"; Args = @("verify", "/pa", "/v", $catPath) },
        @{ Desc = "CrossDeckVda.dll in catalog"; Args = @("verify", "/pa", "/v", "/c", $catPath, $dllPath) },
        @{ Desc = "CrossDeckVda.inf in catalog"; Args = @("verify", "/pa", "/v", "/c", $catPath, $infPath) }
      )) {
        Write-Host "Verifying signature: $($verifySpec.Desc)..."
        & $signtool @($verifySpec.Args)
        if ($LASTEXITCODE -ne 0) {
          throw "signtool verify /pa failed for $($verifySpec.Desc) (exit code $LASTEXITCODE)"
        }
      }
      Write-Host "All signtool verify /pa checks passed!"
    }
  }

  $expectedFiles = if ($AllowUnsigned -and [string]::IsNullOrWhiteSpace($effectivePfx)) {
    @("CrossDeckVda.dll", "CrossDeckVda.inf", "CrossDeckVda.cat")
  } else {
    @("CrossDeckVda.dll", "CrossDeckVda.inf", "CrossDeckVda.cat", "CrossDeckVda.cer")
  }

  $actualFiles = @(Get-ChildItem -LiteralPath $stageDir -File | Select-Object -ExpandProperty Name)
  foreach ($name in $expectedFiles) {
    $full = Join-Path $stageDir $name
    if (-not (Test-Path -LiteralPath $full -PathType Leaf) -or (Get-Item -LiteralPath $full).Length -le 0) {
      throw "Missing or empty deliverable in ${stageDir}: $name"
    }
  }
  if ($actualFiles.Count -ne $expectedFiles.Count) {
    throw "Unexpected extra files in ${stageDir}: $($actualFiles -join ', ')"
  }

  Write-Host "CrossDeckVda x64 bundle ready at ${stageDir}:"
  foreach ($name in $expectedFiles) {
    $full = Join-Path $stageDir $name
    $item = Get-Item -LiteralPath $full
    $sha256 = (Get-FileHash -LiteralPath $full -Algorithm SHA256).Hash.ToLowerInvariant()
    Write-Host ("  {0,-18} {1,9} bytes  sha256={2}" -f $name, $item.Length, $sha256)
  }
} finally {
  if ($addedPublisherCert -and -not [string]::IsNullOrWhiteSpace($verifiedThumbprint)) {
    try {
      Remove-CertFromMachineStoreByThumbprint -StoreName "TrustedPublisher" -Thumbprint $verifiedThumbprint
    } catch {
      Write-Host "Warning: failed to remove temporary TrustedPublisher cert: $_"
    }
  }
  if ($addedRootCert -and -not [string]::IsNullOrWhiteSpace($verifiedThumbprint)) {
    try {
      Remove-CertFromMachineStoreByThumbprint -StoreName "Root" -Thumbprint $verifiedThumbprint
    } catch {
      Write-Host "Warning: failed to remove temporary Root cert: $_"
    }
  }
  if ($null -ne $publicCertObj) {
    $publicCertObj.Dispose()
  }
  if ($null -ne $pfxCertObj) {
    $pfxCertObj.Dispose()
  }
  if (Test-Path -LiteralPath $workDir) {
    Remove-Item -LiteralPath $workDir -Recurse -Force -ErrorAction SilentlyContinue
  }
}
