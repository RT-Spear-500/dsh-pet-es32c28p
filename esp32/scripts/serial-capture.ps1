# 串口抓取：把 COM 口上的所有行追加到文件，直到进程被杀。
# 用 .NET SerialPort 而不是 idf_monitor：
#   1. idf_monitor 会派生子进程，父进程被杀后子进程仍占着端口（实测踩到）；
#   2. 这里显式把 DTR/RTS 置为 false，避免打开端口时把芯片按在下载模式。
param(
    [string]$Port,
    [string]$OutFile,
    [int]$MaxSeconds = 600
)

$ErrorActionPreference = 'Stop'
# 把自己的 PID 写到旁边，方便 stop-capture.ps1 精确杀掉。
# 不用"按命令行匹配"的办法杀进程 —— 那样写命令的那条 shell 自己也会被匹配到（踩过）。
$pidFile = "$OutFile.pid"
$PID | Out-File -FilePath $pidFile -Encoding ascii -NoNewline

$sp = New-Object System.IO.Ports.SerialPort $Port, 115200, 'None', 8, 1
$sp.DtrEnable = $false
$sp.RtsEnable = $false
# 必须显式给 UTF-8：SerialPort 默认按 ASCII 解码，固件日志里的中文会全变成 '?'
$sp.Encoding = [System.Text.Encoding]::UTF8
$sp.ReadTimeout = 400
$sp.NewLine = "`n"
$sw = [Diagnostics.Stopwatch]::StartNew()

try {
    $sp.Open()
    "[capture] opened $Port -> $OutFile" | Out-File -FilePath $OutFile -Encoding utf8
    $buf = ''
    while ($sw.Elapsed.TotalSeconds -lt $MaxSeconds) {
        try {
            $chunk = $sp.ReadExisting()
            if ($chunk) {
                $buf += $chunk
                while ($buf.Contains("`n")) {
                    $i = $buf.IndexOf("`n")
                    $line = $buf.Substring(0, $i).TrimEnd("`r")
                    $buf = $buf.Substring($i + 1)
                    if ($line.Trim() -ne '') {
                        ("[{0,7:N2}s] {1}" -f $sw.Elapsed.TotalSeconds, $line) |
                            Out-File -FilePath $OutFile -Append -Encoding utf8
                    }
                }
            } else {
                Start-Sleep -Milliseconds 40
            }
        } catch [System.TimeoutException] {
            # 正常：没数据
        }
    }
} finally {
    if ($sp.IsOpen) { $sp.Close() }
    $sp.Dispose()
    "[capture] closed" | Out-File -FilePath $OutFile -Append -Encoding utf8
}
