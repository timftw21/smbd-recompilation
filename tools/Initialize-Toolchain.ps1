param([switch]$NativeOnly)
$ErrorActionPreference = 'Stop'
$clang = (Get-Command clang-cl.exe -CommandType Application -ErrorAction SilentlyContinue).Source
if (!$clang -and (Test-Path -LiteralPath "$env:ProgramFiles\LLVM\bin\clang-cl.exe")) {
    $clang = "$env:ProgramFiles\LLVM\bin\clang-cl.exe"
}
if (!$clang) { throw 'Install LLVM 22.1 or newer, including clang-cl and LLD.' }
$version = @(& $clang --version)[0]
if ($version -notmatch 'clang version (\d+\.\d+\.\d+)' -or [version]$Matches[1] -lt [version]'22.1.0') {
    throw 'LLVM 22.1 or newer is required.'
}
$llvmDirectory = Split-Path -Parent $clang
foreach ($name in @('lld-link.exe', 'llvm-lib.exe')) {
    if (!(Test-Path -LiteralPath (Join-Path $llvmDirectory $name))) { throw "LLVM tool is missing: $name" }
}
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (!(Test-Path -LiteralPath $vswhere)) { throw 'Install Visual Studio 2026 C++ tools and the Windows SDK.' }
$visualStudio = & $vswhere -latest -products '*' -version '[18.0,19.0)' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (!$visualStudio) { throw 'Visual Studio 2026 C++ tools and the Windows SDK are required.' }
function Get-NativeBuildPaths {
    # An ordinary Ninja build only needs the C++ toolset and Windows SDK.
    # Leave custom SDK selections and developer shells to Visual Studio.
    if ($env:VSINSTALLDIR -or $env:INCLUDE -or $env:LIB -or $env:VCToolsVersion -or
        $env:VCVARS_USER_VERSION -or $env:WindowsSdkDir -or $env:WindowsSDKVersion) { return }
    # Some installations provide CMake or Git only in the developer shell.
    foreach ($name in @('cmake.exe', 'git.exe')) {
        if (!(Get-Command $name -CommandType Application -ErrorAction SilentlyContinue)) { return }
    }
    $versionFile = Join-Path $visualStudio 'VC\Auxiliary\Build\Microsoft.VCToolsVersion.default.txt'
    $kits = Get-ItemPropertyValue 'HKLM:\SOFTWARE\Microsoft\Windows Kits\Installed Roots' KitsRoot10 -ErrorAction SilentlyContinue
    if (!$kits -or !(Test-Path -LiteralPath $versionFile)) { return }
    $vc = Join-Path $visualStudio ('VC\Tools\MSVC\' + [IO.File]::ReadAllText($versionFile).Trim())
    $sdk = Get-ChildItem -LiteralPath "$kits\Include" -Directory -ErrorAction SilentlyContinue |
        Where-Object Name -Match '^10\.\d+\.\d+\.\d+$' | Sort-Object { [version]$_.Name } -Descending | Select-Object -First 1
    if (!$sdk) { return }
    $inc = $sdk.FullName
    $lib = Join-Path $kits "Lib\$($sdk.Name)"
    $bin = Join-Path $kits "bin\$($sdk.Name)\x64"
    foreach ($file in @("$vc\bin\Hostx64\x64\ml64.exe", "$vc\include\vector", "$vc\lib\x64\msvcprt.lib",
            "$bin\rc.exe", "$inc\um\Windows.h", "$inc\ucrt\stdio.h", "$lib\um\x64\kernel32.lib", "$lib\ucrt\x64\ucrt.lib")) {
        if (![IO.File]::Exists($file)) { return }
    }
    $env:INCLUDE = "$vc\include;$vc\ATLMFC\include;$visualStudio\VC\Auxiliary\VS\include;$inc\ucrt;$inc\um;$inc\shared;$inc\winrt;$inc\cppwinrt"
    $env:LIB = "$vc\ATLMFC\lib\x64;$vc\lib\x64;$lib\ucrt\x64;$lib\um\x64"
    return "$vc\bin\Hostx64\x64", $bin
}
$nativePaths = if ($NativeOnly) { Get-NativeBuildPaths }
if (!$nativePaths -and (([string]$env:VSINSTALLDIR).TrimEnd('\') -ne $visualStudio.TrimEnd('\') -or
   $env:VSCMD_ARG_TGT_ARCH -ne 'x64' -or $env:VSCMD_ARG_HOST_ARCH -ne 'x64' -or !$env:INCLUDE -or !$env:LIB)) {
    # Reuse a matching environment: repeated batched builds otherwise grow the
    # dev-shell command line until Windows rejects it as too long.
    & (Join-Path $visualStudio 'Common7\Tools\Launch-VsDevShell.ps1') -Arch amd64 -HostArch amd64 -SkipAutomaticLocation -NoLogo
}
$ninjaDirectory = Join-Path $visualStudio 'Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja'
$toolDirectories = @($llvmDirectory,$ninjaDirectory)
if ($nativePaths) { $toolDirectories += $nativePaths }
$pathRemainder = @($env:Path -split ';' | Where-Object { $_.TrimEnd('\') -notin $toolDirectories })
$env:Path = ($toolDirectories + $pathRemainder) -join ';'
foreach ($name in @('cmake.exe', 'git.exe', 'ninja.exe', 'ml64.exe', 'rc.exe')) {
    if (!(Get-Command $name -CommandType Application -ErrorAction SilentlyContinue)) { throw "Build tool is missing: $name" }
}
