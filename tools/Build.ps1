param(
    [string]$Disc = (Join-Path $PSScriptRoot '..\Super Monkey Ball Deluxe\Super Monkey Ball Deluxe (USA).xiso.iso'),
    [switch]$AllowPartial,
    [ValidateRange(1,3)][int]$Workers = 3,
    [string]$CpuProfile,
    [switch]$LiveTiming,
    [ValidateSet('All','Analysis','Game','Timing')][string]$Stage = 'All'
)
$ErrorActionPreference = 'Stop'
if($LiveTiming -and $Stage -ne 'Timing') { throw '-LiveTiming requires -Stage Timing.' }
$root = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
$workflowTimer = [Diagnostics.Stopwatch]::StartNew()
$succeeded = $false
if($CpuProfile -eq 'Off') { $CpuProfile='' }
elseif($CpuProfile -eq 'Generate') { $CpuProfile='GENERATE' }
elseif($CpuProfile) { $CpuProfile=(Resolve-Path -LiteralPath ([IO.Path]::GetFullPath($CpuProfile,$root))).Path }
function Invoke-Checked([string]$Program, [string[]]$Arguments) {
    & $Program @Arguments
    if ($LASTEXITCODE -ne 0) { throw "$Program failed with exit code $LASTEXITCODE" }
}
function Get-BuildFingerprint([string[]]$Paths, [string[]]$Arguments = @()) {
    # Include relative names as well as bytes, so additions, removals and
    # renames invalidate the cache even if a file's timestamp is preserved.
    $parts = [Collections.Generic.List[string]]::new($Arguments)
    foreach ($path in $Paths) {
        $fullPath = [IO.Path]::GetFullPath($path, $root)
        if (![IO.File]::Exists($fullPath)) { return $null }
        $stream = [IO.File]::OpenRead($fullPath)
        try { $digest = [Security.Cryptography.SHA256]::HashData($stream) } finally { $stream.Dispose() }
        $parts.Add([IO.Path]::GetRelativePath($root, $fullPath) + ':' + [Convert]::ToHexString($digest))
    }
    $recipe = $parts -join "`n"
    return [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData([Text.Encoding]::UTF8.GetBytes($recipe)))
}
function Read-BuildCache([string]$Path) {
    if ([IO.File]::Exists($Path) -and (Get-Item -LiteralPath $Path).Length -le 4KB) {
        try { return Get-Content -LiteralPath $Path -Raw | ConvertFrom-Json }
        catch { Write-Warning "Ignoring unreadable cache: $Path" }
    }
}
function Test-BuildOutput([string]$Cache, [string]$Inputs, [string]$Output) {
    $saved = Read-BuildCache $Cache
    return $Inputs -and $saved.inputs -eq $Inputs -and [IO.File]::Exists($Output) -and
        $saved.output -eq (Get-FileHash -LiteralPath $Output -Algorithm SHA256).Hash
}
function Save-BuildOutput([string]$Cache, [string]$Inputs, [string]$Output) {
    @{inputs=$Inputs;output=(Get-FileHash -LiteralPath $Output -Algorithm SHA256).Hash} |
        ConvertTo-Json | Set-Content -LiteralPath $Cache -Encoding utf8
}
function Read-RecoveryIndex([string]$Path, [switch]$FromBatch) {
    # Keep the large instruction index in JsonDocument. Only the summary and
    # unique site addresses are needed in PowerShell.
    $stream = [IO.File]::OpenRead($Path)
    try {
        if ($stream.Length -gt 128MB) { throw "Build report exceeds its input bound: $Path" }
        $document = [Text.Json.JsonDocument]::Parse($stream)
    } finally { $stream.Dispose() }
    try {
        $compiled = $null
        $index = $document.RootElement
        if ($FromBatch) {
            $compiled = $index.GetProperty('functions_compiled').GetInt32()
            $index = $index.GetProperty('call_recovery')
            $options = [Text.Json.JsonSerializerOptions]@{
                WriteIndented = $true
                Encoder = [Text.Encodings.Web.JavaScriptEncoder]::UnsafeRelaxedJsonEscaping
            }
            [Text.Json.JsonSerializer]::Serialize($index, $options) | Set-Content -LiteralPath $recoveryPath -Encoding utf8
        }
        $sites = [Collections.Generic.HashSet[string]]::new()
        foreach ($site in $index.GetProperty('sites').EnumerateArray()) {
            [void]$sites.Add($site.GetProperty('instruction').GetProperty('address').GetString())
        }
        return [pscustomobject]@{
            sites = $sites
            groups = $index.GetProperty('groups').GetRawText() | ConvertFrom-Json
            compiled = $compiled
        }
    } finally { $document.Dispose() }
}
function Configure-Native([string]$Preset, [string]$Directory, [string[]]$Extra = @()) {
    $directoryPath = [IO.Path]::GetFullPath((Join-Path $root $Directory))
    if (!$directoryPath.StartsWith((Join-Path $root 'build') + '\', [StringComparison]::OrdinalIgnoreCase)) {
        throw 'Build configuration must stay inside this project build folder.'
    }
    $arguments = @('--preset', $Preset) + $Extra
    $cache = Join-Path $directoryPath 'CMakeCache.txt'
    $needsConfigure = !(Test-Path -LiteralPath $cache)
    if (Test-Path -LiteralPath $cache) {
        $entries = @{}
        foreach ($line in [IO.File]::ReadLines($cache)) {
            if ($line -match '^(CMAKE_GENERATOR|CMAKE_C_COMPILER|CMAKE_CXX_COMPILER|CMAKE_LINKER_TYPE|SMBD_BATCH|SMBD_SHADER_BANK|SMBD_BUILD_WORKERS|SMBD_CPU_PROFILE):[^=]+=(.*)$') {
                $entries[$Matches[1]] = $Matches[2]
            }
        }
        if ($entries.CMAKE_GENERATOR -ne 'Ninja Multi-Config' -or $entries.CMAKE_LINKER_TYPE -ne 'LLD' -or
            [IO.Path]::GetFileNameWithoutExtension($entries.CMAKE_C_COMPILER) -ne 'clang-cl' -or
            [IO.Path]::GetFileNameWithoutExtension($entries.CMAKE_CXX_COMPILER) -ne 'clang-cl') {
            $arguments = @('--fresh') + $arguments
            $needsConfigure = $true
        }
        if ((Get-Item -LiteralPath 'CMakePresets.json').LastWriteTimeUtc -gt (Get-Item -LiteralPath $cache).LastWriteTimeUtc) { $needsConfigure = $true }
        if ($Preset -eq 'tools' -and ($entries.SMBD_BATCH -or $entries.SMBD_SHADER_BANK)) { $needsConfigure = $true }
        foreach ($argument in $Extra) {
            if ($argument -notmatch '^-D(SMBD_BATCH|SMBD_SHADER_BANK|SMBD_BUILD_WORKERS|SMBD_CPU_PROFILE)=(.*)$' -or
                ([string]$entries[$Matches[1]]).Replace('\','/') -ne $Matches[2].Replace('\','/')) { $needsConfigure = $true }
        }
    }
    # Ninja tracks CMake sources and knowledge inputs and regenerates as needed.
    if ($needsConfigure) { Invoke-Checked cmake $arguments }
}
Push-Location $root
$originalPath = $env:Path
try {
    . (Join-Path $PSScriptRoot 'Initialize-Toolchain.ps1') -NativeOnly
    # Build the small tool first; reuse it for the whole disc and all functions.
    Configure-Native 'tools' 'build/tools' @("-DSMBD_BUILD_WORKERS=$Workers")
    Invoke-Checked cmake @('--build', '--preset', 'tools-release', '--parallel', "$Workers")
    $tool = Join-Path $root 'build\tools\Release\smbd-tool.exe'
    New-Item -ItemType Directory -Path 'build\logs', 'build\generated' -Force | Out-Null
    if ($Stage -eq 'All') {
        $Disc = (Resolve-Path -LiteralPath $Disc).Path
        Invoke-Checked $tool @('prepare', $Disc, 'data/local', '--extract-all', '--workers', "$Workers")
        & (Join-Path $PSScriptRoot 'Analyze.ps1') -SetupTools
        # Only a successful comparison can be reused, even in partial mode.
        $check = Join-Path $root 'build/logs/analysis-check.json'
        $checkCache = Join-Path $root 'build/generated/analysis-cache.json'
        $checkInputs = Get-BuildFingerprint @($tool, 'data/local/default.xbe', 'data/local/analysis/instructions.tsv')
        if (!(Test-BuildOutput $checkCache $checkInputs $check)) {
            & $tool verify-analysis 'data/local/default.xbe' 'data/local/analysis/instructions.tsv' > $check
            if ($LASTEXITCODE -eq 0) {
                Save-BuildOutput $checkCache $checkInputs $check
            } elseif ($LASTEXITCODE -eq 3 -and $AllowPartial) {
                Write-Warning 'Ghidra contains rejected instruction rows. Native generation independently decodes original bytes; see the analysis report.'
            } else { throw 'Ghidra/native instruction comparison failed; see build/logs/analysis-check.json.' }
        } else { Write-Host 'Reusing verified instruction comparison.' }
    } else {
        foreach ($path in @('data/local/default.xbe','data/local/analysis/seeds.txt','data/local/analysis/summary.json')) {
            if (!(Test-Path -LiteralPath $path)) { throw "Prepared input missing: $path. Run the All stage first." }
        }
        $target = (Get-Content -LiteralPath 'knowledge/supported_target.json' -Raw | ConvertFrom-Json).targets[0]
        $analysis = Get-Content -LiteralPath 'data/local/analysis/summary.json' -Raw | ConvertFrom-Json
        if ($analysis.analysis_timed_out -or $analysis.sha256 -ne $target.file_sha256 -or
            (Get-FileHash -LiteralPath 'data/local/default.xbe' -Algorithm SHA256).Hash -ne $target.file_sha256 -or
            $analysis.export_script_sha256 -ne (Get-FileHash -LiteralPath 'tools/ghidra/ExportProgram.java' -Algorithm SHA256).Hash -or
            $analysis.code_evidence_sha256 -ne (Get-FileHash -LiteralPath 'knowledge/non_code_entries.json' -Algorithm SHA256).Hash) {
            throw 'Prepared analysis inputs changed. Run the All stage to refresh them.'
        }
    }
    $shards = 512
    $batchCache = Join-Path $root 'build/generated/batch-cache.json'
    $recoveryPath = Join-Path $root 'build/logs/call-recovery.json'
    $batchArguments = @('batch', 'data/local/default.xbe', 'data/local/analysis/seeds.txt', '65536', '8192',
        'build/generated/game.cpp', '--replace', '--shards', "$shards", '--report', 'build/generated/batch.json')
    if ($AllowPartial) { $batchArguments += '--allow-partial' }
    # The generator contains the knowledge tables. A runtime-only edit need
    # not retranslate the image. Verify every output before skipping the batch.
    $inputs = Get-BuildFingerprint @($tool, 'data/local/default.xbe', 'data/local/analysis/seeds.txt') $batchArguments
    $outputs = @('build/generated/game.cpp', 'build/generated/game.cpp.asm', 'build/generated/game.cpp.h',
        'build/generated/batch.json', $recoveryPath)
    $outputs += @(for ($i=0; $i -lt $shards; ++$i) { 'build/generated/game.cpp.{0:D2}.cpp' -f $i })
    $cached = Read-BuildCache $batchCache
    $previous = $null
    if (Test-Path -LiteralPath $recoveryPath) {
        try { $previous = Read-RecoveryIndex $recoveryPath }
        catch [Text.Json.JsonException], [Collections.Generic.KeyNotFoundException], [InvalidOperationException] {
            Write-Warning 'Rebuilding the unreadable call-recovery index.'
        }
    }
    if ($previous -and $inputs -and $cached.inputs -eq $inputs -and $cached.output -and
        $cached.output -eq (Get-BuildFingerprint $outputs)) {
        Write-Host 'Reusing verified native batch.'
        $current = $previous
        $current.compiled = $cached.compiled
    } else {
        Invoke-Checked $tool $batchArguments
        $current = Read-RecoveryIndex (Join-Path $root 'build/generated/batch.json') -FromBatch
        @{inputs=$inputs;output=(Get-BuildFingerprint $outputs);compiled=$current.compiled} |
            ConvertTo-Json | Set-Content -LiteralPath $batchCache -Encoding utf8
    }
    $after = $current.sites
    if ($previous) {
        $before = $previous.sites
        $closed = @($before | Where-Object { !$after.Contains($_) } | Sort-Object)
        $introduced = @($after | Where-Object { !$before.Contains($_) } | Sort-Object)
        [pscustomobject]@{before=$before.Count;after=$after.Count;closed=$closed;introduced=$introduced} |
            ConvertTo-Json -Depth 3 | Set-Content -LiteralPath 'build/logs/call-recovery-progress.json' -Encoding utf8
        Write-Host "Recovered $($closed.Count) sites; introduced $($introduced.Count)."
    }
    Write-Host "Compiled $($current.compiled) functions; $($after.Count) unique unresolved sites."
    $current.groups | Select-Object -First 12 pattern,count | Format-Table -AutoSize | Out-Host
    if ($Stage -eq 'Analysis') { $succeeded = $true; return }
    # Shader compilation is also one offline batch. Reuse it only when every
    # shader input, generator source and generated bank still matches.
    $shaderBank = Join-Path $root 'build\generated\shader_bank.cpp'
    $shaderCache = Join-Path $root 'build\generated\shader-cache.json'
    $shaderInputs = @('src\shaders\shaders.cpp', 'src\shaders\shaders.h',
        'src\shaders\vertex_program.cpp', 'src\shaders\vertex_program.h',
        'src\shaders\shader_compiler.cpp', 'src\shaders\upscaler_model.cpp', 'src\shaders\upscaler_model.h',
        'resources\upscaler\realesr-animevideov3.pth', 'data\local\default.xbe')
    $shaderInputs += @(Get-ChildItem -LiteralPath 'data/local/media' -Filter '*.xvu' -Recurse -File | ForEach-Object FullName)
    $fingerprint = Get-BuildFingerprint ($shaderInputs | Sort-Object)
    if (!$fingerprint) { throw 'Missing offline shader input.' }
    if (!(Test-BuildOutput $shaderCache $fingerprint $shaderBank)) {
        & $tool compile-shaders 'data/local/default.xbe' $shaderBank --workers $Workers > 'build/logs/shaders.json'
        if ($LASTEXITCODE -ne 0) { throw 'Offline shader compilation failed; see build/logs/shaders.json.' }
        Save-BuildOutput $shaderCache $fingerprint $shaderBank
    } else { Write-Host 'Reusing verified offline shader bank.' }
    $gameConfiguration = @(
        "-DSMBD_BATCH=$root/build/generated/game.cpp", "-DSMBD_SHADER_BANK=$shaderBank", "-DSMBD_BUILD_WORKERS=$Workers")
    if($PSBoundParameters.ContainsKey('CpuProfile')) { $gameConfiguration += "-DSMBD_CPU_PROFILE=$CpuProfile" }
    Configure-Native 'windows' 'build/windows' $gameConfiguration
    if ($Stage -eq 'Game') {
        Invoke-Checked cmake @('--build', '--preset', 'release', '--target', 'smbd', '--parallel', "$Workers")
    } else {
        Invoke-Checked cmake @('--build', '--preset', 'release', '--parallel', "$Workers")
        Invoke-Checked (Join-Path $root 'build\windows\Release\smbd-tool.exe') @('check-cpu', 'data/local/default.xbe')
        Invoke-Checked (Join-Path $root 'build\windows\Release\smbd-tool.exe') @('check-input')
        Invoke-Checked (Join-Path $root 'build\windows\Release\smbd-tool.exe') @('check-audio')
    }
    if ($Stage -eq 'Timing') {
        Invoke-Checked (Join-Path $root 'build\windows\Release\smbd-tool.exe') @('check-timing')
        & (Join-Path $PSScriptRoot 'Audit-Timing.ps1')
        if($LiveTiming) { & (Join-Path $PSScriptRoot 'Check-TimingLive.ps1') }
    }
    $succeeded = $true
} finally {
    if ($nativePaths) {
        $env:Path = $originalPath
        $env:INCLUDE = $null
        $env:LIB = $null
    }
    $workflowTimer.Stop()
    if (Test-Path -LiteralPath 'build/logs') {
        [pscustomobject]@{stage=$Stage;workers=$Workers;seconds=$workflowTimer.Elapsed.TotalSeconds;passed=$succeeded} |
            ConvertTo-Json | Set-Content -LiteralPath "build/logs/workflow-$($Stage.ToLowerInvariant())-timing.json" -Encoding utf8
    }
    Pop-Location
}
