# =============================================================================
# 激活 ESP-IDF v6.1（EIM 安装版）
#
# 用法（在当前 PowerShell 里 dot-source，不要直接执行）：
#     . .\esp32\scripts\idf-env.ps1
#
# 【为什么不用 esp-idf\export.ps1】
#   本机 IDF 是用 EIM 装的：IDF_PATH=D:\SDK\esp\.espressif\v6.1\esp-idf，
#   工具链在 C:\Espressif\tools，Python venv 在 C:\Espressif\tools\python\v6.1\venv。
#   esp-idf\export.ps1 会按 $env:IDF_TOOLS_PATH 自己拼 python_env 路径
#   （D:\Espressif\python_env\...），而那个目录不存在 —— 所以它必然失败。
#   EIM 生成的 profile 才是权威的环境描述。
#
# 【必须设 PYTHONUTF8=1】
#   否则 idf.py 在中文 Windows 上会报 "Your environment is not configured to
#   handle Unicode characters"，并且 component manager 解析带中文的路径会炸。
# =============================================================================

if ($env:ESP_IDF_VERSION -eq '6.1' -and $env:IDF_PATH) {
    Write-Host "[idf-env] ESP-IDF $env:ESP_IDF_VERSION 已激活，跳过。" -ForegroundColor DarkGray
    return
}

$eimProfile = 'C:\Espressif\tools\Microsoft.v6.1.PowerShell_profile.ps1'
if (-not (Test-Path -LiteralPath $eimProfile)) {
    throw "找不到 EIM 生成的激活脚本：$eimProfile`n请确认 ESP-IDF 是通过 Espressif Installation Manager 安装的。"
}

# component manager 走本地组件仓（离线可用）
$env:PYTHONUTF8 = '1'
$env:IDF_COMPONENT_LOCAL_STORAGE_URL = 'file://C:\Espressif\tools'

. $eimProfile

# 控制台切 UTF-8，消掉 idf.py 的 Unicode 告警（失败无所谓，只是提示）
try { & chcp.com 65001 > $null } catch { }

Write-Host "[idf-env] 就绪：IDF_PATH=$env:IDF_PATH  ESP_IDF_VERSION=$env:ESP_IDF_VERSION" -ForegroundColor Green
