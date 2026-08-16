# SPDX-License-Identifier: MIT
[CmdletBinding()]
param(
    [string]$NdkPath,
    [string]$CMakePath,
    [string]$NinjaPath,
    [ValidateSet("Release", "RelWithDebInfo")]
    [string]$BuildType = "Release",
    [switch]$Clean
)

$ErrorActionPreference = "Stop"
Set-StrictMode -Version Latest

$ExpectedNdkRevision = "28.2.13676358"
$AndroidApi = 30
$AndroidAbi = "arm64-v8a"
$RunningOnWindows = [System.Runtime.InteropServices.RuntimeInformation]::IsOSPlatform(
    [System.Runtime.InteropServices.OSPlatform]::Windows)
$RunningOnMacOS = [System.Runtime.InteropServices.RuntimeInformation]::IsOSPlatform(
    [System.Runtime.InteropServices.OSPlatform]::OSX)

$RepoRoot = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot ".."))
$AndroidRoot = [System.IO.Path]::GetFullPath((Join-Path $RepoRoot "android"))
$DependencyRoot = [System.IO.Path]::GetFullPath((Join-Path $AndroidRoot ".deps"))
$BuildRoot = [System.IO.Path]::GetFullPath((Join-Path $AndroidRoot ".build"))
$BuildDir = Join-Path $BuildRoot "$AndroidAbi-api$AndroidApi"
$DistDir = Join-Path $BuildDir "dist"
$LockPath = Join-Path $AndroidRoot "dependencies.lock.json"

function Invoke-Native {
    param(
        [Parameter(Mandatory = $true)][string]$Program,
        [Parameter(ValueFromRemainingArguments = $true)][string[]]$Arguments
    )
    & $Program @Arguments
    if ($LASTEXITCODE -ne 0) {
        throw "Command failed with exit code ${LASTEXITCODE}: $Program $($Arguments -join ' ')"
    }
}

function Resolve-Tool {
    param(
        [string]$ExplicitPath,
        [string]$BundledPath,
        [string]$CommandName
    )
    if ($ExplicitPath) {
        $candidate = $ExplicitPath
    } elseif (Test-Path -LiteralPath $BundledPath) {
        $candidate = $BundledPath
    } else {
        $command = Get-Command $CommandName -ErrorAction SilentlyContinue
        if (-not $command) {
            throw "Cannot find $CommandName; pass its path explicitly."
        }
        $candidate = $command.Source
    }
    return [System.IO.Path]::GetFullPath($candidate)
}

function Remove-AndroidScratchDirectory {
    param([Parameter(Mandatory = $true)][string]$Path)

    $resolved = [System.IO.Path]::GetFullPath($Path)
    $allowedRoots = @(
        $BuildRoot.TrimEnd([System.IO.Path]::DirectorySeparatorChar),
        $DependencyRoot.TrimEnd([System.IO.Path]::DirectorySeparatorChar)
    )
    $allowed = $false
    foreach ($root in $allowedRoots) {
        if ($resolved -eq $root -or
            $resolved.StartsWith($root + [System.IO.Path]::DirectorySeparatorChar,
                [System.StringComparison]::OrdinalIgnoreCase)) {
            $allowed = $true
            break
        }
    }
    if (-not $allowed) {
        throw "Refusing to remove a path outside android/.build or android/.deps: $resolved"
    }
    if (Test-Path -LiteralPath $resolved) {
        Remove-Item -LiteralPath $resolved -Recurse -Force
    }
}

if (-not $NdkPath) {
    if ($env:ANDROID_NDK_HOME) {
        $NdkPath = $env:ANDROID_NDK_HOME
    } elseif ($env:ANDROID_NDK_ROOT) {
        $NdkPath = $env:ANDROID_NDK_ROOT
    } elseif ($env:LOCALAPPDATA) {
        $NdkPath = Join-Path $env:LOCALAPPDATA "Android\Sdk\ndk\$ExpectedNdkRevision"
    }
}
if (-not $NdkPath -or -not (Test-Path -LiteralPath $NdkPath)) {
    throw "Android NDK $ExpectedNdkRevision was not found; pass -NdkPath."
}
$NdkPath = [System.IO.Path]::GetFullPath($NdkPath)

$SourceProperties = Join-Path $NdkPath "source.properties"
$NdkRevisionLine = Select-String -LiteralPath $SourceProperties -Pattern '^Pkg.Revision\s*=\s*(.+)$'
if (-not $NdkRevisionLine -or $NdkRevisionLine.Matches[0].Groups[1].Value.Trim() -ne $ExpectedNdkRevision) {
    throw "Expected NDK $ExpectedNdkRevision at $NdkPath."
}

$SdkRoot = Split-Path -Parent (Split-Path -Parent $NdkPath)
$BundledCMakeBin = Join-Path $SdkRoot "cmake\3.31.6\bin"
$ExecutableSuffix = if ($RunningOnWindows) { ".exe" } else { "" }
$CMake = Resolve-Tool $CMakePath (Join-Path $BundledCMakeBin "cmake$ExecutableSuffix") "cmake"
$Ninja = Resolve-Tool $NinjaPath (Join-Path $BundledCMakeBin "ninja$ExecutableSuffix") "ninja"
$HostTag = if ($RunningOnWindows) {
    "windows-x86_64"
} elseif ($RunningOnMacOS) {
    "darwin-x86_64"
} else {
    "linux-x86_64"
}
$ReadElf = Join-Path $NdkPath "toolchains\llvm\prebuilt\$HostTag\bin\llvm-readelf$ExecutableSuffix"
if (-not (Test-Path -LiteralPath $ReadElf)) {
    throw "Cannot find NDK llvm-readelf at $ReadElf"
}

$Lock = Get-Content -LiteralPath $LockPath -Raw | ConvertFrom-Json
if ($Lock.schema -ne 1) {
    throw "Unsupported dependency lock schema: $($Lock.schema)"
}
$Lz4Dir = Join-Path $DependencyRoot "lz4"
if (-not (Test-Path -LiteralPath (Join-Path $Lz4Dir ".git"))) {
    New-Item -ItemType Directory -Path $DependencyRoot -Force | Out-Null
    Invoke-Native git clone --filter=blob:none --no-checkout $Lock.lz4.url $Lz4Dir
}

$RemoteUrl = (& git -C $Lz4Dir remote get-url origin).Trim()
if ($LASTEXITCODE -ne 0 -or $RemoteUrl -ne $Lock.lz4.url) {
    throw "Unexpected LZ4 origin in ${Lz4Dir}: $RemoteUrl"
}
& git -C $Lz4Dir cat-file -e "$($Lock.lz4.commit)^{commit}" 2>$null
if ($LASTEXITCODE -ne 0) {
    Invoke-Native git -C $Lz4Dir fetch --depth=1 origin "refs/tags/$($Lock.lz4.tag):refs/tags/$($Lock.lz4.tag)"
}
Invoke-Native git -C $Lz4Dir checkout --detach $Lock.lz4.commit
$ActualCommit = (& git -C $Lz4Dir rev-parse HEAD).Trim()
if ($LASTEXITCODE -ne 0 -or $ActualCommit -ne $Lock.lz4.commit) {
    throw "LZ4 commit mismatch: expected $($Lock.lz4.commit), got $ActualCommit"
}

foreach ($entry in $Lock.lz4.sha256.PSObject.Properties) {
    $SourcePath = Join-Path $Lz4Dir ($entry.Name -replace '/', [System.IO.Path]::DirectorySeparatorChar)
    $ActualHash = (Get-FileHash -LiteralPath $SourcePath -Algorithm SHA256).Hash.ToLowerInvariant()
    if ($ActualHash -ne $entry.Value) {
        throw "LZ4 checksum mismatch for $($entry.Name): expected $($entry.Value), got $ActualHash"
    }
}

if ($Clean) {
    Remove-AndroidScratchDirectory $BuildDir
}
New-Item -ItemType Directory -Path $BuildDir -Force | Out-Null

$Toolchain = Join-Path $NdkPath "build\cmake\android.toolchain.cmake"
Invoke-Native $CMake `
    -S $AndroidRoot `
    -B $BuildDir `
    -G Ninja `
    "-DCMAKE_MAKE_PROGRAM=$Ninja" `
    "-DCMAKE_TOOLCHAIN_FILE=$Toolchain" `
    "-DCMAKE_BUILD_TYPE=$BuildType" `
    "-DANDROID_ABI=$AndroidAbi" `
    "-DANDROID_PLATFORM=android-$AndroidApi" `
    "-DANDROID_STL=none" `
    "-DLZ4_SOURCE_DIR=$Lz4Dir"
Invoke-Native $CMake --build $BuildDir --target erofs2tar mkfs_erofs

$BinDir = Join-Path $BuildDir "bin"
$Erofs2Tar = Join-Path $BinDir "erofs2tar"
$MkfsErofs = Join-Path $BinDir "mkfs.erofs"

function Assert-AndroidAarch64Pie {
    param([Parameter(Mandatory = $true)][string]$Path)

    $Header = (& $ReadElf --file-header $Path 2>&1) -join "`n"
    if ($LASTEXITCODE -ne 0) {
        throw "llvm-readelf could not read $Path"
    }
    if ($Header -notmatch 'Machine:\s+AArch64') {
        throw "Not an AArch64 ELF: $Path"
    }
    if ($Header -notmatch 'Type:\s+DYN') {
        throw "Expected an Android PIE executable: $Path"
    }

    $Dynamic = (& $ReadElf --dynamic-table $Path 2>&1) -join "`n"
    $Needed = [regex]::Matches(
        $Dynamic, '\(NEEDED\)\s+Shared library: \[([^\]]+)\]') |
        ForEach-Object { $_.Groups[1].Value } |
        Sort-Object
    $ExpectedNeeded = @("libc.so", "libdl.so", "libm.so") | Sort-Object
    if (@(Compare-Object $ExpectedNeeded $Needed).Count -ne 0) {
        throw "Unexpected Android shared-library dependencies in ${Path}: $($Needed -join ', ')"
    }
    if ($Dynamic -notmatch '\(FLAGS_1\).*\bPIE\b') {
        throw "ELF is missing the PIE dynamic flag: $Path`n$Dynamic"
    }

    $ProgramHeaders = (& $ReadElf --program-headers $Path 2>&1) -join "`n"
    if ($ProgramHeaders -notmatch 'Requesting program interpreter:\s*/system/bin/linker64') {
        throw "ELF does not use the Android arm64 dynamic linker: $Path`n$ProgramHeaders"
    }

    $Notes = (& $ReadElf --notes $Path 2>&1) -join "`n"
    if ($Notes -notmatch 'description data:\s+1e 00 00 00') {
        throw "ELF Android ident does not record API 30: $Path`n$Notes"
    }
}

Assert-AndroidAarch64Pie $Erofs2Tar
Assert-AndroidAarch64Pie $MkfsErofs

$DistBin = Join-Path $DistDir "bin"
$JniDir = Join-Path $DistDir "jniLibs\$AndroidAbi"
$LicenseDir = Join-Path $DistDir "licenses"
New-Item -ItemType Directory -Path $DistBin -Force | Out-Null
New-Item -ItemType Directory -Path $JniDir -Force | Out-Null
New-Item -ItemType Directory -Path $LicenseDir -Force | Out-Null
Copy-Item -LiteralPath $Erofs2Tar -Destination (Join-Path $DistBin "erofs2tar") -Force
Copy-Item -LiteralPath $MkfsErofs -Destination (Join-Path $DistBin "mkfs.erofs") -Force
Copy-Item -LiteralPath $Erofs2Tar -Destination (Join-Path $JniDir "liberofs2tar.so") -Force
Copy-Item -LiteralPath $MkfsErofs -Destination (Join-Path $JniDir "libmkfs_erofs.so") -Force
Copy-Item -LiteralPath (Join-Path $Lz4Dir "lib\LICENSE") -Destination (Join-Path $LicenseDir "LZ4-LICENSE") -Force
Copy-Item -LiteralPath (Join-Path $Lz4Dir "LICENSE") -Destination (Join-Path $LicenseDir "LZ4-REPOSITORY-NOTICE") -Force
Copy-Item -LiteralPath (Join-Path $RepoRoot "COPYING") -Destination (Join-Path $LicenseDir "EROFS-UTILS-COPYING") -Force
Copy-Item -LiteralPath (Join-Path $RepoRoot "LICENSES\MIT") -Destination (Join-Path $LicenseDir "EROFS-UTILS-MIT") -Force
Copy-Item -LiteralPath (Join-Path $RepoRoot "LICENSES\GPL-2.0") -Destination (Join-Path $LicenseDir "EROFS-UTILS-GPL-2.0") -Force

$ManifestPaths = @(
    "bin/erofs2tar",
    "bin/mkfs.erofs",
    "jniLibs/$AndroidAbi/liberofs2tar.so",
    "jniLibs/$AndroidAbi/libmkfs_erofs.so",
    "licenses/LZ4-LICENSE",
    "licenses/LZ4-REPOSITORY-NOTICE",
    "licenses/EROFS-UTILS-COPYING",
    "licenses/EROFS-UTILS-MIT",
    "licenses/EROFS-UTILS-GPL-2.0"
)
$ManifestLines = foreach ($RelativePath in $ManifestPaths) {
    $NativeRelativePath = $RelativePath -replace '/', [System.IO.Path]::DirectorySeparatorChar
    $Hash = (Get-FileHash -LiteralPath (Join-Path $DistDir $NativeRelativePath) -Algorithm SHA256).Hash.ToLowerInvariant()
    "$Hash  $RelativePath"
}
$Utf8WithoutBom = New-Object System.Text.UTF8Encoding($false)
[System.IO.File]::WriteAllLines((Join-Path $DistDir "SHA256SUMS"), $ManifestLines, $Utf8WithoutBom)

Write-Host "Verified Android arm64/API 30 PIE executables:"
Write-Host "  $(Join-Path $DistBin 'erofs2tar')"
Write-Host "  $(Join-Path $DistBin 'mkfs.erofs')"
Write-Host "APK packaging copies:"
Write-Host "  $(Join-Path $JniDir 'liberofs2tar.so')"
Write-Host "  $(Join-Path $JniDir 'libmkfs_erofs.so')"
Write-Host "Checksums:"
Write-Host "  $(Join-Path $DistDir 'SHA256SUMS')"
