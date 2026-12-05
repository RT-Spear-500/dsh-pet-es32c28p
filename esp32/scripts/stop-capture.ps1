# 停掉 serial-capture.ps1 起的抓取进程。
# 依据 capture 自己写的 <log>.pid，不靠命令行匹配（那样会误杀正在执行的 shell）。
param(
    [Parameter(Mandatory = $true)][string]$LogFile
)

$pidFile = "$LogFile.pid"
if (-not (Test-Path $pidFile)) {
    "no pid file: $pidFile（可能本来就没在跑）"
    return
}
$targetPid = (Get-Content $pidFile -Raw).Trim()
if (-not $targetPid) {
    "pid file 为空"
    Remove-Item $pidFile -ErrorAction SilentlyContinue
    return
}
$proc = Get-Process -Id $targetPid -ErrorAction SilentlyContinue
if ($proc) {
    Stop-Process -Id $targetPid -Force -ErrorAction SilentlyContinue
    "killed capture pid=$targetPid"
} else {
    "pid=$targetPid 已不存在"
}
Remove-Item $pidFile -ErrorAction SilentlyContinue
