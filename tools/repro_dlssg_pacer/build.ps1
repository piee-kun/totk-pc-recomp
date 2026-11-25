param(
    [Parameter(Mandatory=$true)][string]$Toolchain,
    [Parameter(Mandatory=$true)][string]$Dependencies,
    [Parameter(Mandatory=$true)][string]$StreamlineSdk,
    [Parameter(Mandatory=$true)][string]$StreamlineRuntime,
    [Parameter(Mandatory=$true)][string]$ValidationDirectory,
    [string]$OutputDirectory = (Join-Path $PSScriptRoot '../../build/repro-dlssg-pacer'),
    [switch]$BuildPacerFences,
    [ValidateSet('native','loaded','unloaded','loaded-mailbox','stress-mailbox','stress-native','stress-unloaded','stress-fifo','stress-immediate','fenced-fifo','fenced-mailbox','fenced-immediate')][string[]]$Modes = @('stress-native','stress-mailbox','stress-unloaded'),
    [switch]$Run
)
$ErrorActionPreference = 'Stop'
$source = Join-Path $PSScriptRoot 'main.cpp'
$output = (New-Item -ItemType Directory -Force $OutputDirectory).FullName
$plugins = (New-Item -ItemType Directory -Force (Join-Path $output 'streamline')).FullName
$compiler = Join-Path $Toolchain 'bin/clang++.exe'
$arguments = @(
    '-std=c++17', '-O2', '-g', '-Wall', '-D_WIN32_WINNT=0x0A00',
    '-DNTDDI_VERSION=0x0A000000', '-fuse-ld=lld',
    '-I', (Join-Path $Dependencies 'include'), '-I', (Join-Path $StreamlineSdk 'include'),
    $source, '-o', (Join-Path $output 'pacer-repro.exe'),
    '-L', (Join-Path $Dependencies 'lib'), '-lvulkan-1', '-luser32',
    '-l:libc++.a', '-l:libc++abi.a', '-l:libunwind.a', '-l:libwinpthread.a'
)
& $compiler @arguments
if ($LASTEXITCODE) { throw "Compiler exited with $LASTEXITCODE" }
if ($BuildPacerFences) {
    $layerSource = Join-Path $PSScriptRoot 'pacer_fences.cpp'
    & $compiler -std=c++20 -O2 -Wall -shared -fuse-ld=lld -I (Join-Path $Dependencies 'include') $layerSource `
        -o (Join-Path $output 'pacer_fences.dll') '-l:libc++.a' '-l:libc++abi.a' '-l:libunwind.a' '-l:libwinpthread.a'
    if ($LASTEXITCODE) { throw "Layer compiler exited with $LASTEXITCODE" }
    Copy-Item (Join-Path $PSScriptRoot 'pacer_fences.json') -Destination $output -Force
}
Get-ChildItem -LiteralPath $StreamlineRuntime -Filter '*.dll' | Copy-Item -Destination $plugins -Force
$manifest = Get-ChildItem -LiteralPath $plugins -Filter '*.dll' | ForEach-Object {
    [ordered]@{name=$_.Name; version=$_.VersionInfo.FileVersion; sha256=(Get-FileHash -LiteralPath $_.FullName).Hash}
}
ConvertTo-Json -Depth 4 -InputObject @($manifest) | Set-Content -LiteralPath (Join-Path $output 'runtime-manifest.json')
if ($Run) {
    if (!$BuildPacerFences -and ($Modes -like 'fenced-*')) { throw "Fenced cases require -BuildPacerFences" }
    # Run the selected cases with the same binary and synchronization-validation settings.
    $previousLayer = $env:VK_ADD_LAYER_PATH
    $previousSync = $env:VK_LAYER_VALIDATE_SYNC
    $previousEnables = $env:VK_LAYER_ENABLES
    try {
        $env:VK_ADD_LAYER_PATH = "$output;" + (Resolve-Path -LiteralPath $ValidationDirectory).Path
        $env:VK_LAYER_VALIDATE_SYNC = 'true'
        $env:VK_LAYER_ENABLES = $null
        $results = foreach ($mode in $Modes) {
            $start = @{
                FilePath = (Join-Path $output 'pacer-repro.exe')
                WorkingDirectory = $output
                WindowStyle = 'Hidden'
                PassThru = $true
                RedirectStandardOutput = (Join-Path $output "$mode-stdout.log")
                RedirectStandardError = (Join-Path $output "$mode-stderr.log")
            }
            switch ($mode) {
                'stress-native' { $start.ArgumentList = @('--native','--mailbox','--stress') }
                'stress-unloaded' { $start.ArgumentList = @('--unloaded','--mailbox','--stress') }
                'stress-mailbox' { $start.ArgumentList = @('--mailbox','--stress') }
                'stress-fifo' { $start.ArgumentList = @('--stress') }
                'stress-immediate' { $start.ArgumentList = @('--immediate','--stress') }
                'fenced-fifo' { $start.ArgumentList = @('--pacer-fences','--stress') }
                'fenced-mailbox' { $start.ArgumentList = @('--pacer-fences','--mailbox','--stress') }
                'fenced-immediate' { $start.ArgumentList = @('--pacer-fences','--immediate','--stress') }
                'loaded-mailbox' { $start.ArgumentList = @('--mailbox') }
                'loaded' { }
                default { $start.ArgumentList = @("--$mode") }
            }
            $process = Start-Process @start
            $timedOut = !$process.WaitForExit(90000)
            if ($timedOut) { Stop-Process -InputObject $process; $process.WaitForExit() }
            [pscustomobject]@{mode=$mode; exitCode=$process.ExitCode; timedOut=$timedOut}
        }
        ConvertTo-Json -InputObject @($results) | Set-Content -LiteralPath (Join-Path $output 'results.json')
        $results | Format-Table
    } finally {
        $env:VK_ADD_LAYER_PATH = $previousLayer
        $env:VK_LAYER_VALIDATE_SYNC = $previousSync
        $env:VK_LAYER_ENABLES = $previousEnables
    }
}
