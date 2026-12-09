<#
.SYNOPSIS
  USB 串口配网：把 WiFi / bridge 配置下发给 DSH PET（ESP32）。
.DESCRIPTION
  板子默认走"插电脑 + 串口"配网（不占 flash、不用手机热点网页）。
  本脚本自动从这两处取默认值，也可以命令行覆盖：
    - esp32/firmware/main/net/wifi_credentials.h（WiFi SSID/密码，本地私有、gitignore）
    - esp32/bridge/config.local.json（bridge token/端口；host 默认取本机默认网卡 IP）
  设备常驻监听 UART0，收到一行 JSON 后写 NVS 并自动重启。
.EXAMPLE
  .\provision.ps1                      # 用本地默认值配网（最常用）
  .\provision.ps1 -DryRun              # 只打印将要发送的内容（密码/token 脱敏）
  .\provision.ps1 -Status              # 查询设备当前生效的网络配置
  .\provision.ps1 -Sd                  # 查询 TF 卡挂载/资源来源（热插拔排查）
  .\provision.ps1 -Ssid "MyWiFi" -Password "12345678" -BridgeHost 192.168.1.10
.EXAMPLE
  .\provision.ps1 -ListPorts           # 列出串口
#>
#Requires -Version 5.1
[CmdletBinding()]
param(
    [string]$PortName = 'COM3',
    [int]$BaudRate = 115200,
    [string]$Ssid,
    [string]$Password,
    [string]$BridgeHost,
    [int]$BridgePort = 0,
    [string]$Token,
    [switch]$Status,
    [switch]$Ping,
    [switch]$Sd,
    [switch]$DryRun,
    [switch]$ListPorts,
    [int]$TimeoutSec = 8
)

$ErrorActionPreference = 'Stop'
$utf8 = [Text.UTF8Encoding]::new($false)

if ($ListPorts) {
    [System.IO.Ports.SerialPort]::GetPortNames()
    return
}

$firmwareDir = Join-Path $PSScriptRoot '..\firmware\main'
$wifiHeader  = Join-Path $firmwareDir 'net\wifi_credentials.h'
$bridgeCfg   = Join-Path $PSScriptRoot '..\bridge\config.local.json'

function Get-HeaderDefine([string]$name) {
    if (-not (Test-Path $wifiHeader)) { return $null }
    $raw = Get-Content -Raw -Encoding UTF8 $wifiHeader
    $m = [regex]::Match($raw, '#define\s+' + [regex]::Escape($name) + '\s+"([^"]*)"')
    if ($m.Success) { return $m.Groups[1].Value }
    return $null
}

# ── 默认值解析 ────────────────────────────────────────────────────────────────
if (-not $Ssid -and -not $Status -and -not $Ping -and -not $Sd) {
    $Ssid = Get-HeaderDefine 'DSH_WIFI_SSID'
}
if (-not $Password -and -not $Status -and -not $Ping -and -not $Sd) {
    $Password = Get-HeaderDefine 'DSH_WIFI_PASS'
}

$bridgeJson = $null
if (Test-Path $bridgeCfg) {
    try { $bridgeJson = Get-Content -Raw -Encoding UTF8 $bridgeCfg | ConvertFrom-Json } catch { }
}
if (-not $Token -and $bridgeJson) { $Token = [string]$bridgeJson.token }
if (($BridgePort -le 0) -and $bridgeJson) { $BridgePort = [int]$bridgeJson.port }
if ($BridgePort -le 0) { $BridgePort = 8790 }

if (-not $BridgeHost -and -not $Status -and -not $Ping -and -not $Sd) {
    $bindIp = ''
    if ($bridgeJson -and $bridgeJson.bindIp) { $bindIp = [string]$bridgeJson.bindIp }
    if ($bindIp -and $bindIp -ne 'auto') {
        $BridgeHost = $bindIp
    } else {
        # 取默认路由所在网卡的 IPv4（设备要能访问到的就是它）
        $route = Get-NetRoute -DestinationPrefix '0.0.0.0/0' -ErrorAction SilentlyContinue |
                 Where-Object { $_.NextHop -ne '0.0.0.0' } |
                 Sort-Object RouteMetric, InterfaceMetric | Select-Object -First 1
        if ($route) {
            $addr = Get-NetIPAddress -InterfaceIndex $route.InterfaceIndex -AddressFamily IPv4 -ErrorAction SilentlyContinue |
                    Where-Object { $_.IPAddress -notmatch '^(127\.|169\.254\.)' } | Select-Object -First 1
            if ($addr) { $BridgeHost = $addr.IPAddress }
        }
        if (-not $BridgeHost) {
            $addr = Get-NetIPAddress -AddressFamily IPv4 -ErrorAction SilentlyContinue |
                    Where-Object { $_.IPAddress -notmatch '^(127\.|169\.254\.)' } | Select-Object -First 1
            if ($addr) { $BridgeHost = $addr.IPAddress }
        }
    }
}

if (-not $Status -and -not $Ping -and -not $Sd) {
    if (-not $Ssid) { throw "缺 WiFi 名称：用 -Ssid 指定，或在 $wifiHeader 里填 DSH_WIFI_SSID" }
    if (-not $BridgeHost) { throw "缺 bridge 地址：用 -BridgeHost 指定（运行 bridge 的 PC 局域网 IP）" }
    if (-not $Password) {
        $secure = Read-Host "WiFi 密码（$Ssid）" -AsSecureString
        $Password = [Runtime.InteropServices.Marshal]::PtrToStringAuto(
            [Runtime.InteropServices.Marshal]::SecureStringToBSTR($secure))
    }
}

# ── 组 JSON ───────────────────────────────────────────────────────────────────
if ($Status) {
    $payload = '{"cmd":"status"}'
} elseif ($Ping) {
    $payload = '{"cmd":"ping"}'
} elseif ($Sd) {
    $payload = '{"cmd":"sd"}'
} else {
    $obj = [ordered]@{
        ssid  = $Ssid
        pass  = $Password
        host  = $BridgeHost
        port  = $BridgePort
        token = $Token
    }
    $payload = ($obj | ConvertTo-Json -Compress)
}

$masked = $payload
if (-not $Status -and -not $Ping -and -not $Sd) {
    $masked = $payload -replace '("pass"\s*:\s*")[^"]*', '$1***' -replace '("token"\s*:\s*")[^"]*', '$1***'
}

if ($DryRun) {
    Write-Host "[dry-run] 串口 $PortName @ $BaudRate，将发送："
    Write-Host $masked
    Write-Host ("[dry-run] SSID=$Ssid  bridge=$BridgeHost`:$BridgePort  token长度=" + $Token.Length)
    return
}

if (-not $Status -and -not $Ping -and -not $Sd) {
    Write-Host ("串口配网：SSID={0}  bridge={1}:{2}  token长度={3}" -f $Ssid, $BridgeHost, $BridgePort, $Token.Length)
}

# ── 串口收发 ──────────────────────────────────────────────────────────────────
$sp = [System.IO.Ports.SerialPort]::new($PortName, $BaudRate, [System.IO.Ports.Parity]::None, 8, [System.IO.Ports.StopBits]::One)
$sp.ReadTimeout = 500
$sp.WriteTimeout = 1000
$sp.DtrEnable = $false
$sp.RtsEnable = $false
try {
    $sp.Open()
} catch {
    throw "打开串口 $PortName 失败：$($_.Exception.Message)。设备是否插好？换 -PortName COMx 试试（-ListPorts 可列出）。"
}

$sb = New-Object System.Text.StringBuilder
$marker = if ($Status) { 'PROV:STATUS' } elseif ($Ping) { 'PROV:PONG' } elseif ($Sd) { 'PROV:SD' } else { 'PROV:(OK|ERR)' }
$reply = $null
$deadline = (Get-Date).AddSeconds($TimeoutSec)
try {
    Start-Sleep -Milliseconds 250
    $bytes = $utf8.GetBytes($payload + "`n")
    $sp.Write($bytes, 0, $bytes.Length)

    while ((Get-Date) -lt $deadline) {
        if ($sp.BytesToRead -gt 0) {
            $buf = New-Object byte[] $sp.BytesToRead
            $n = $sp.Read($buf, 0, $buf.Length)
            [void]$sb.Append([Text.Encoding]::UTF8.GetString($buf, 0, $n))
        }
        $m = [regex]::Match($sb.ToString(), $marker + '[^\r\n]*')
        if ($m.Success) {
            $reply = $m.Value.Trim()
            break
        }
        Start-Sleep -Milliseconds 50
    }
} finally {
    if ($sp.IsOpen) { $sp.Close() }
}

if (-not $reply) {
    $tail = $sb.ToString()
    if ($tail.Length -gt 300) { $tail = $tail.Substring($tail.Length - 300) }
    Write-Host "没有收到设备回复（$TimeoutSec s）。设备串口输出末尾：" -ForegroundColor Yellow
    Write-Host $tail
    Write-Host "提示：设备不在配网模式也能收（串口监听常驻）。检查 COM 口 / 波特率 / 设备是否上电。" -ForegroundColor Yellow
    exit 2
}

if ($reply.StartsWith('PROV:ERR')) {
    Write-Host "设备拒绝配置：$($reply.Substring(8).Trim())" -ForegroundColor Red
    Write-Host "常见原因：JSON 格式错误 / 字段不全（至少 ssid+host+port）/ NVS 写失败。看设备串口日志。" -ForegroundColor Yellow
    exit 3
}

if ($reply.StartsWith('PROV:STATUS')) {
    Write-Host "设备配置：$($reply.Substring(12).Trim())"
    exit 0
}
if ($reply.StartsWith('PROV:PONG')) {
    Write-Host "设备在线（PROV:PONG）"
    exit 0
}
if ($reply.StartsWith('PROV:SD')) {
    Write-Host "TF 卡：$($reply.Substring(7).Trim())"
    exit 0
}

Write-Host "已下发配置（$reply）。设备正在重启并连接 WiFi / bridge…" -ForegroundColor Green
Write-Host "重启后串口日志应出现：netcfg: 配网配置已保存（NVS pet_net）→ 配网配置已载入"
exit 0
