<#
.SYNOPSIS
    一键 configure + build dsh-pet PC 模拟器（LVGL 9.3 + SDL2 + MSYS2 UCRT64 gcc）。

.DESCRIPTION
    环境前提（已在本机验证）：
      - MSYS2 UCRT64 gcc：D:\SDK\msys64\ucrt64\bin\gcc.exe
      - SDL2：D:\SDK\msys64\ucrt64（头 include/SDL2，库 lib，DLL bin/SDL2.dll）
      - CMake：C:\Program Files\CMake\bin\cmake.exe（或在 PATH 里）
      - LVGL 9.3 已解出到 esp32/third_party/lvgl（不入库，见 esp32/scripts/fetch-third-party.ps1）

    脚本会：探测 MSYS2/CMake → 用 -G "MinGW Makefiles" configure → build →
    把 SDL2.dll 拷到 exe 旁边 → 打印产物路径。

.PARAMETER BuildDir
    构建目录，默认 esp32/pc-sim/build（已在 .gitignore 里）。

.PARAMETER Config
    Debug / Release / RelWithDebInfo，默认 Release。

.PARAMETER Clean
    先删除构建目录再 configure。

.EXAMPLE
    pwsh -File esp32/pc-sim/build.ps1
    pwsh -File esp32/pc-sim/build.ps1 -Clean
#>
[CmdletBinding()]
param(
    [string]$BuildDir = (Join-Path $PSScriptRoot 'build'),
    [ValidateSet('Debug', 'Release', 'RelWithDebInfo')]
    [string]$Config = 'Release',
    [switch]$Clean
)

$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot

function Find-Msys2Root {
    $candidates = @()
    if ($env:MSYS2_ROOT) { $candidates += $env:MSYS2_ROOT }
    $candidates += @('D:\SDK\msys64', 'C:\msys64', 'D:\msys64', 'C:\tools\msys64')
    foreach ($candidate in $candidates) {
        if (-not $candidate) { continue }
        if (Test-Path (Join-Path $candidate 'ucrt64\bin\gcc.exe')) { return $candidate }
    }
    return $null
}

function Find-CMake {
    $cmd = Get-Command cmake -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    foreach ($candidate in @('C:\Program Files\CMake\bin\cmake.exe', 'C:\Program Files (x86)\CMake\bin\cmake.exe')) {
        if (Test-Path $candidate) { return $candidate }
    }
    throw "cmake 没找到：装 CMake 或把它加进 PATH。"
}

# ── 1. 探测工具链 ────────────────────────────────────────────────────────────
$msys2 = Find-Msys2Root
if (-not $msys2) {
    throw "没找到 MSYS2 UCRT64（需要 <root>\ucrt64\bin\gcc.exe）。可用环境变量 MSYS2_ROOT 指定。"
}
$mingwBin = Join-Path $msys2 'ucrt64\bin'
$gcc = Join-Path $mingwBin 'gcc.exe'
$mingwMake = Join-Path $mingwBin 'mingw32-make.exe'
$sdl2Dir = Join-Path $msys2 'ucrt64\lib\cmake\SDL2'
$sdl2Dll = Join-Path $mingwBin 'SDL2.dll'
$cmake = Find-CMake

if (-not (Test-Path $sdl2Dir)) {
    throw "没找到 SDL2 的 CMake 配置：$sdl2Dir（需要 pacman -S mingw-w64-ucrt-x86_64-SDL2）"
}
if (-not (Test-Path $mingwMake)) {
    # CMake 的 MinGW Makefiles 生成器需要一个 make；没有就明确报错，别猜
    throw "没找到 mingw32-make：$mingwMake"
}

# MSYS2 runtime（SDL2.dll）与 gcc 都在这个目录：构建与运行时都需要它在 PATH
$env:PATH = "$mingwBin;$env:PATH"

Write-Host "== dsh-pet pc-sim ==" -ForegroundColor Cyan
Write-Host "  msys2    : $msys2"
Write-Host "  gcc      : $gcc"
Write-Host "  cmake    : $cmake"
Write-Host "  build dir: $BuildDir"

# ── 2. 可选清理 ──────────────────────────────────────────────────────────────
$resolvedBuild = [System.IO.Path]::GetFullPath($BuildDir)
$expectedPrefix = [System.IO.Path]::GetFullPath((Join-Path $root 'build'))
if ($Clean) {
    # 删除前确认目标确实是本工程的 build 目录（永不删别的东西）
    if (-not $resolvedBuild.StartsWith($expectedPrefix, [System.StringComparison]::OrdinalIgnoreCase)) {
        throw "拒绝清理：$resolvedBuild 不在 $expectedPrefix 下"
    }
    if (Test-Path $resolvedBuild) {
        Write-Host "== clean: $resolvedBuild" -ForegroundColor Yellow
        Remove-Item -Recurse -Force $resolvedBuild
    }
}

# ── 3. configure + build ────────────────────────────────────────────────────
& $cmake -S $root -B $resolvedBuild `
    -G "MinGW Makefiles" `
    "-DCMAKE_BUILD_TYPE=$Config" `
    "-DCMAKE_C_COMPILER=$gcc" `
    "-DCMAKE_MAKE_PROGRAM=$mingwMake" `
    "-DSDL2_DIR=$sdl2Dir"
if ($LASTEXITCODE -ne 0) { throw "cmake configure 失败（exit $LASTEXITCODE）" }

& $cmake --build $resolvedBuild --parallel
if ($LASTEXITCODE -ne 0) { throw "构建失败（exit $LASTEXITCODE）" }

# ── 4. 运行时 DLL（CMake 也会拷一份；这里兜底，PATH 之外的场景也能跑） ──────
$exe = Join-Path $resolvedBuild 'dsh_pet_pcsim.exe'
if (-not (Test-Path $exe)) { throw "构建完成但没找到 $exe" }
if (Test-Path $sdl2Dll) {
    Copy-Item -Path $sdl2Dll -Destination $resolvedBuild -Force
}

$sizeKb = [math]::Round((Get-Item $exe).Length / 1KB, 1)
Write-Host ""
Write-Host "== BUILD OK ==" -ForegroundColor Green
Write-Host "  exe : $exe  ($sizeKb KB)"
Write-Host "  run : & '$exe'                      # 窗口模式（2x）"
Write-Host "  shot: & '$exe' --shot docs\\idle.png"
Write-Host "        & '$exe' --dock --shot docs\\dock.png"
