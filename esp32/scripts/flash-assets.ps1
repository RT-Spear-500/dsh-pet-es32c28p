<#
.SYNOPSIS
  把 assets.pack 烧写进设备的 `assets` 分区。

.DESCRIPTION
  资源包是裸二进制分区（不是文件系统），所以用 esptool 直接按偏移写。
  偏移/大小从 partitions.csv 解析（**不要手写偏移**：分区表一改就会写错位置，
  症状是固件报 "assets 分区没有资源包（magic=...）" 但烧写过程一切正常）。

  分区表本身如果比设备上的新，必须先 `idf.py erase-flash`（偏移变了，旧数据会错位）。

.EXAMPLE
  .\esp32\scripts\flash-assets.ps1                  # COM3 + 默认包路径
  .\esp32\scripts\flash-assets.ps1 -Port COM5
  .\esp32\scripts\flash-assets.ps1 -Pack .\esp32\firmware\assets.pack -DryRun
#>
[CmdletBinding()]
param(
    [string]$Port = 'COM3',
    [string]$Pack = '',
    [string]$Partitions = '',
    [switch]$DryRun
)

$ErrorActionPreference = 'Stop'
$repoRoot = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
if (-not $Pack) { $Pack = Join-Path $repoRoot 'esp32\firmware\assets.pack' }
if (-not $Partitions) { $Partitions = Join-Path $repoRoot 'esp32\firmware\partitions.csv' }

if (-not (Test-Path $Pack)) {
    throw "找不到资源包：$Pack`n  先运行：cd esp32\bake; node tools\pack-assets.mjs"
}
if (-not (Test-Path $Partitions)) { throw "找不到分区表：$Partitions" }

# ── 从 partitions.csv 解析 assets 行 ──
$row = Get-Content $Partitions -Encoding UTF8 |
    Where-Object { $_ -match '^\s*assets\s*,' } |
    Select-Object -First 1
if (-not $row) { throw "partitions.csv 里没有 assets 分区" }

$cols = $row.Split(',') | ForEach-Object { $_.Trim() }
$offset = [Convert]::ToUInt32($cols[3].Replace('0x', ''), 16)
$size = [Convert]::ToUInt32($cols[4].Replace('0x', ''), 16)
$packBytes = (Get-Item $Pack).Length

Write-Host ("资源包 {0:N2} MiB → assets 分区 @0x{1:X}（容量 {2:N2} MiB）" -f `
        ($packBytes / 1MB), $offset, ($size / 1MB))
if ($packBytes -gt $size) {
    throw ("资源包 {0:N2} MiB 超过分区容量 {1:N2} MiB：先改 partitions.csv 或调小打包质量" -f `
            ($packBytes / 1MB), ($size / 1MB))
}

if ($DryRun) {
    Write-Host "（DryRun）将执行：esptool --port $Port write_flash 0x$($offset.ToString('X')) $Pack"
    return
}

# ── 通过 IDF 环境拿 esptool（不写死 python 路径）──────────────────────────
. (Join-Path $repoRoot 'esp32\scripts\idf-env.ps1') *> $null
if (-not $env:IDF_PATH) { throw 'IDF 环境未就绪（esp32/scripts/idf-env.ps1 没设置 IDF_PATH）' }

$idfPython = if ($env:IDF_PYTHON_ENV_PATH) { Join-Path $env:IDF_PYTHON_ENV_PATH 'Scripts\python.exe' } else { 'python' }
if (-not (Test-Path $idfPython)) { $idfPython = 'python' }

& $idfPython -m esptool --chip esp32s3 --port $Port --baud 921600 write_flash $offset $Pack
if ($LASTEXITCODE -ne 0) { throw "esptool 烧写失败（退出码 $LASTEXITCODE）" }
Write-Host '✓ 资源包已烧写'
