# =============================================================================
# 从本机离线组件仓解出第三方组件到 esp32/third_party/
#
# 用法：
#     pwsh -File .\esp32\scripts\fetch-third-party.ps1            # 只补缺失的
#     pwsh -File .\esp32\scripts\fetch-third-party.ps1 -Force     # 全部重解
#
# 【为什么 vendor 到仓库里而不是用 idf_component.yml 在线拉】
#   1. 全程离线可重复构建，不受网络/镜像影响；
#   2. PC 模拟器（CMake + SDL2）和固件要**用同一份 LVGL 源码**——
#      两边若各拉一份版本，界面行为会分叉，这是这个项目最不能容忍的 bug 来源；
#   3. 组件版本一旦固定就不再漂移，方便回归。
#
# 组件仓默认 C:\Espressif\tools\components（EIM 的 IDF_TOOLS_PATH 下），
# 可用 -StorageRoot 覆盖。third_party/ 已在 .gitignore 里，不入库。
# =============================================================================

[CmdletBinding()]
param(
    [string]$StorageRoot = 'C:\Espressif\tools\components',
    [string]$OutDir      = (Join-Path $PSScriptRoot '..\third_party'),
    [switch]$Force
)

$ErrorActionPreference = 'Stop'

# 组件 -> 组件仓内相对目录 + 锁定版本
# 【为什么锁死版本】固件和 PC 模拟器必须用**同一份 LVGL**，否则界面行为会分叉；
# 版本在这里显式写死，不用"取最新"，避免换机器/换时间后悄悄升级。
$components = [ordered]@{
    'lvgl'          = @{ dir = 'lvgl\lvgl';                    ver = '9.3.0'     }
    'esp_jpeg'      = @{ dir = 'espressif\esp_jpeg';           ver = '1.3.2'     }
    'esp_codec_dev' = @{ dir = 'espressif\esp_codec_dev';      ver = '1.6.2'     }
    'led_strip'     = @{ dir = 'espressif\led_strip';          ver = '3.1.1'     }
    'littlefs'      = @{ dir = 'joltwallet\littlefs';          ver = '1.23.1'    }
    # cjson：IDF 6.1 里已经没有 components/json，JSON 解析必须自带。
    # 协议全是 JSON，自己手搓解析器不值得。注意版本目录名是 1.7.19~2，但 zip 里是 _2。
    'cjson'         = @{ dir = 'espressif\cjson';              ver = '1.7.19~2'  }
}

if (-not (Test-Path -LiteralPath $StorageRoot)) {
    throw "找不到离线组件仓：$StorageRoot（用 -StorageRoot 指定）"
}

$OutDir = [System.IO.Path]::GetFullPath($OutDir)
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

foreach ($name in $components.Keys) {
    $spec = $components[$name]
    $ver  = $spec.ver
    # 组件仓布局是 <group>/<component>/<version>/<group>__<component>-v<version>.zip，
    # 版本是**目录**而不是文件名后缀，所以按目录定位，文件名用通配吃掉命名差异。
    $pattern = Join-Path $StorageRoot (Join-Path $spec.dir (Join-Path $ver '*.zip'))
    $zip = Get-ChildItem -Path $pattern -File -ErrorAction SilentlyContinue | Select-Object -First 1
    if (-not $zip) {
        Write-Warning "[$name] 组件仓里没找到 $pattern —— 跳过（需要 $ver）"
        continue
    }

    $dest = Join-Path $OutDir $name
    if ((Test-Path -LiteralPath $dest) -and -not $Force) {
        Write-Host ("[{0}] 已存在，跳过（{1}）" -f $name, (Split-Path $zip.Name -Leaf)) -ForegroundColor DarkGray
        continue
    }
    if (Test-Path -LiteralPath $dest) { Remove-Item -Recurse -Force -LiteralPath $dest }

    Write-Host ("[{0}] 解压 {1}" -f $name, $zip.Name) -ForegroundColor Cyan
    $tmp = Join-Path $env:TEMP ("fetch3p-" + $name + "-" + [guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Force -Path $tmp | Out-Null
    Expand-Archive -LiteralPath $zip.FullName -DestinationPath $tmp -Force

    # 组件 zip 里通常是 <name>-<version>/ 一层根目录，剥掉
    $inner = Get-ChildItem -LiteralPath $tmp
    if ($inner.Count -eq 1 -and $inner[0].PSIsContainer) {
        Move-Item -LiteralPath $inner[0].FullName -Destination $dest
        Remove-Item -Recurse -Force -LiteralPath $tmp
    } else {
        Move-Item -LiteralPath $tmp -Destination $dest
    }
}

Write-Host ""
Write-Host "完成。third_party/ 内容：" -ForegroundColor Green
Get-ChildItem -LiteralPath $OutDir -Directory | ForEach-Object {
    $hasVer = Test-Path (Join-Path $_.FullName 'idf_component.yml')
    "  {0,-16} {1}" -f $_.Name, $(if ($hasVer) { 'idf 组件' } else { '普通源码/CMake' })
}
