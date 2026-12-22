# build.ps1 - Build LE LIVE (lelive.exe) with LLVM-MinGW (zero external runtime deps)
param(
    [string]$ToolchainRoot = ""
)

$ErrorActionPreference = "Stop"

$cxx = $null
if ($ToolchainRoot) {
    $candidate = Join-Path $ToolchainRoot "bin\x86_64-w64-mingw32-clang++.exe"
    if (Test-Path $candidate) { $cxx = $candidate }
}
if (-not $cxx) {
    $onPath = Get-Command "x86_64-w64-mingw32-clang++.exe" -ErrorAction SilentlyContinue
    if ($onPath) { $cxx = $onPath.Source }
}
if (-not $cxx) {
    $search = @(
        "C:\llvm-mingw*\bin\x86_64-w64-mingw32-clang++.exe",
        "D:\tools\llvm-mingw*\bin\x86_64-w64-mingw32-clang++.exe",
        "$env:LOCALAPPDATA\Microsoft\WinGet\Packages\MartinStorsjo.LLVM-MinGW*\*\bin\x86_64-w64-mingw32-clang++.exe"
    )
    foreach ($pattern in $search) {
        $hit = Get-ChildItem -Path $pattern -ErrorAction SilentlyContinue | Sort-Object FullName -Descending | Select-Object -First 1
        if ($hit) { $cxx = $hit.FullName; break }
    }
}
if (-not $cxx) {
    throw "LLVM-MinGW not found. Install with: winget install MartinStorsjo.LLVM-MinGW.UCRT (or pass -ToolchainRoot <path>)."
}

$outDir = Join-Path $PSScriptRoot "build"
New-Item -ItemType Directory -Force -Path $outDir | Out-Null
$outExe = Join-Path $outDir "lelive.exe"

$sources = @(
    "src\main.cpp",
    "src\config.cpp",
    "src\log.cpp",
    "src\ipc.cpp",
    "src\desktop.cpp",
    "src\watcher.cpp",
    "src\renderer.cpp",
    "src\optimizer.cpp"
) | ForEach-Object { Join-Path $PSScriptRoot $_ }

$flags = @(
    "-std=c++17",
    "-Os",
    "-Wall", "-Wextra", "-Wno-missing-field-initializers",
    "-ffunction-sections", "-fdata-sections",
    "-fno-exceptions", "-fno-rtti",
    "-municode",
    "-mconsole",
    "-static",
    "-DUNICODE", "-D_UNICODE",
    "-DWIN32_LEAN_AND_MEAN",
    "-DNOMINMAX",
    "-D_WIN32_WINNT=0x0A00",
    "-Wl,--gc-sections",
    "-s"
)

$libs = @(
    "-ld3d11",
    "-ldxgi",
    "-lmfplat",
    "-lmf",
    "-lmfreadwrite",
    "-lmfuuid",
    "-lstrmiids",
    "-lwindowscodecs",
    "-lshlwapi",
    "-ldwmapi",
    "-lwtsapi32",
    "-lpsapi",
    "-lole32",
    "-loleaut32",
    "-lshell32",
    "-ladvapi32",
    "-luser32",
    "-lgdi32",
    "-luuid"
)

Write-Host "Using compiler: $cxx"
Write-Host "Building $outExe ..."
& $cxx @flags @sources -o $outExe @libs
if ($LASTEXITCODE -ne 0) {
    exit $LASTEXITCODE
}

$sizeKb = [math]::Round((Get-Item $outExe).Length / 1024, 1)
Write-Host "OK: $outExe ($sizeKb KB)"
