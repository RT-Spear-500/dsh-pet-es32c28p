# 启动 bridge（带 DEEPSEEK_API_KEY）
#
# 【为什么需要这个脚本】
#   bridge 的"派活"是这么走的：设备点「派活」→ bridge → `dsh --profile headless`
#   子进程 → 真干活。这个子进程**拿不到桌面应用存在凭据服务里的 API Key**，
#   只能读环境变量 DEEPSEEK_API_KEY。而 bridge 通常是从某个终端/IDE 里启动的，
#   那个进程的 env 是启动**那一刻**的快照 —— 如果 Key 是后来在"系统设置 → 环境变量"
#   里加的，已经开着的终端（以及从它启动的 bridge）就看不到它，表现为：
#       派活 → task{phase:"error", text:"桥接缺少 DEEPSEEK_API_KEY"}
#
# 【这个脚本做什么】
#   从**用户级环境变量**读一次 Key 注入当前进程，再启动 bridge。
#   不写任何文件、不打印 Key 本身，只在缺失时明确告诉你该去配。
#
# 用法：
#   cd esp32\bridge
#   .\start-bridge.ps1            # 正常启动
#   .\start-bridge.ps1 -Kill      # 先杀掉占用 8790 的旧进程再启动
param(
    [switch]$Kill
)

$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot

if ($Kill) {
    $conns = Get-NetTCPConnection -LocalPort 8790 -State Listen -ErrorAction SilentlyContinue
    foreach ($c in $conns) {
        Write-Host "[bridge] 结束占用 8790 的进程 PID=$($c.OwningProcess)" -ForegroundColor DarkGray
        Stop-Process -Id $c.OwningProcess -Force -ErrorAction SilentlyContinue
    }
    Start-Sleep -Milliseconds 500
}

if ([string]::IsNullOrEmpty($env:DEEPSEEK_API_KEY)) {
    $env:DEEPSEEK_API_KEY = [Environment]::GetEnvironmentVariable('DEEPSEEK_API_KEY', 'User')
}
if ([string]::IsNullOrEmpty($env:DEEPSEEK_API_KEY)) {
    Write-Host '[bridge] 警告：没找到 DEEPSEEK_API_KEY。' -ForegroundColor Yellow
    Write-Host '         bridge 能连设备、能推动画，但点「派活」会报 no_credential。' -ForegroundColor Yellow
    Write-Host '         配法（用户级，配完重开终端）：' -ForegroundColor Yellow
    Write-Host '           [Environment]::SetEnvironmentVariable("DEEPSEEK_API_KEY", "<你的 Key>", "User")' -ForegroundColor Yellow
} else {
    Write-Host "[bridge] 已注入 DEEPSEEK_API_KEY（长度 $($env:DEEPSEEK_API_KEY.Length)）" -ForegroundColor DarkGray
}

# DSH 新版本机 webserver 也加鉴权：bridge 用 `x-dsh-bridge` 共享密钥放行
# （配套本机插件 dsh-bridge-auth；不关浏览器鉴权）。密钥来源优先级：
#   已存在的环境变量 > 同目录 bridge-auth.secret（本机文件，已 gitignore）> 用户级环境变量。
$secretFile = Join-Path $PSScriptRoot 'bridge-auth.secret'
if ([string]::IsNullOrEmpty($env:DSH_BRIDGE_AUTH) -and (Test-Path -LiteralPath $secretFile)) {
    $env:DSH_BRIDGE_AUTH = (Get-Content -Raw -LiteralPath $secretFile).Trim()
}
if ([string]::IsNullOrEmpty($env:DSH_BRIDGE_AUTH)) {
    $env:DSH_BRIDGE_AUTH = [Environment]::GetEnvironmentVariable('DSH_BRIDGE_AUTH', 'User')
}
if ([string]::IsNullOrEmpty($env:DSH_BRIDGE_AUTH)) {
    Write-Host '[bridge] 警告：没有 DSH_BRIDGE_AUTH。DSH 新版会 401 挡住 bridge（自动发现失败）。' -ForegroundColor Yellow
    Write-Host '         配法：把 dsh-bridge-auth 插件里的 secret 写进 esp32/bridge/bridge-auth.secret，' -ForegroundColor Yellow
    Write-Host '         或设用户级环境变量 DSH_BRIDGE_AUTH。见 docs/bring-up.md §29.4。' -ForegroundColor Yellow
} else {
    Write-Host '[bridge] 已注入 DSH_BRIDGE_AUTH（x-dsh-bridge 共享密钥）' -ForegroundColor DarkGray
}

node index.mjs
