<#
.SYNOPSIS
  一条命令产出两套本地动画资源：flash 热点集 + TF 卡全量集。

.DESCRIPTION
  本脚本是 docs/assets-pack.md §5 的"薄封装"：烘焙/打包逻辑全在
  bake/bake.mjs 与 bake/tools/pack-assets.mjs 里，这里只负责按正确参数串起来、
  检查每一步的退出码、打印产物与下一步，**不重复实现任何烘焙逻辑**。

  为什么是两套（脚本存在的理由）：
    ┌────────────┬───────────────────────────────┬──────────────────────────────┐
    │            │ flash 热点集                  │ TF 卡全量集                  │
    ├────────────┼───────────────────────────────┼──────────────────────────────┤
    │ 内容       │ 15 个热点动画                 │ 115 个全量动画               │
    │ 缩放系数   │ --k 0.40（角色约 99 px 宽）   │ --k 0.42（角色约 104 px 宽） │
    │ 打包质量   │ 彩色 q70 + 遮罩 q70 半分辨率  │ 彩色 q88 + 遮罩 q88 半分辨率 │
    │ 产物体积   │ ~10.8 MiB（装进 12 MB 分区）  │ ~200 MiB 量级                │
    │ 放到哪     │ 烧进 flash 的 assets 分区     │ 拷到 TF 卡根目录 assets.pack │
    │ 用途       │ 没插卡也"活着"，保底兜底      │ 插卡时优先用：更高清、更全   │
    └────────────┴───────────────────────────────┴──────────────────────────────┘
  固件启动时是"卡优先、flash 兜底"（见 assets/local_assets.c），所以两套要一起
  更新；只更新一套会出现"拔卡后动画变旧"这种很难向用户解释的现象。

  流程（4 步）：
    1) 烘焙热点集：bake.mjs --preset hot --k 0.40  → esp32/assets-out-flash/
    2) 烘焙全量集：bake.mjs --preset all --k 0.42  → esp32/assets-out-sd/
    3) 打包热点集：pack-assets.mjs                 → esp32/firmware/assets.pack（烧 flash）
    4) 打包全量集：pack-assets.mjs                 → esp32/assets-sd.pack（拷 TF 卡）

  为什么用 --k（统一缩放系数）而不是 --width：固定宽会让"特效画面有多宽"决定角色
  多大 —— 播不同动画时角色忽大忽小、位置乱跳；--k 让所有动画共用源坐标系里的同一
  比例（详见 docs/assets-pack.md §3.5）。

  已存在的 manifest 会跳过（断点续跑）；改过参数/换了源素材后用 -Force 重烤。
  烘焙依赖：Node ≥ 18 + ffmpeg/ffprobe（bake.mjs 会自己检查并报错；换路径用环境
  变量 FFMPEG_PATH / FFPROBE_PATH，或改 bake.mjs 顶部的默认路径）。

  产物与下一步（本脚本**不**烧写、不碰你的卡，避免误烧设备）：
    esp32/firmware/assets.pack  →  跑 .\esp32\scripts\flash-assets.ps1 -Port COM3
    esp32/assets-sd.pack        →  拷到 TF 卡根目录并改名 assets.pack，安全弹出后插回板子

.PARAMETER Jobs
  烘焙并发数（默认 6）：热点集约 10 s，全量集约 1~2 分钟（视 CPU）。

.PARAMETER Force
  忽略已有 manifest，强制重烤两套（改了 --k 或换了源 webm 后才需要）。

.PARAMETER SkipBake
  跳过第 1、2 步，直接用已有的 assets-out-* 重新打包（只调打包质量参数时省时间）。

.PARAMETER DryRun
  只打印将要执行的命令，不真正运行（第一次用或想确认 ffmpeg 路径时有用）。

.EXAMPLE
  .\esp32\scripts\bake-all.ps1
  .\esp32\scripts\bake-all.ps1 -Jobs 8
  .\esp32\scripts\bake-all.ps1 -Force
  .\esp32\scripts\bake-all.ps1 -SkipBake
  .\esp32\scripts\bake-all.ps1 -DryRun
#>
[CmdletBinding()]
param(
    [int]$Jobs = 6,
    [switch]$Force,
    [switch]$SkipBake,
    [switch]$DryRun
)

$ErrorActionPreference = 'Stop'

# ── 路径：全部从脚本位置推，和"从哪个目录执行"无关 ──
$esp32Dir = Split-Path -Parent $PSScriptRoot
$bakeScript = Join-Path $esp32Dir 'bake\bake.mjs'
$packScript = Join-Path $esp32Dir 'bake\tools\pack-assets.mjs'
$flashOutDir = Join-Path $esp32Dir 'assets-out-flash'
$sdOutDir = Join-Path $esp32Dir 'assets-out-sd'
$flashPack = Join-Path $esp32Dir 'firmware\assets.pack'
$sdPack = Join-Path $esp32Dir 'assets-sd.pack'

foreach ($tool in @($bakeScript, $packScript)) {
    if (-not (Test-Path -LiteralPath $tool)) {
        throw "找不到烘焙工具：$tool`n  仓库不完整？请确认 esp32/bake/ 目录存在。"
    }
}
if (-not (Get-Command node -ErrorAction SilentlyContinue)) {
    throw '找不到 node（bake 管线需要 Node.js ≥ 18）：装好后重开一个终端再试。'
}
if ($Jobs -lt 1 -or $Jobs -gt 32) {
    throw "-Jobs 需要 1~32，收到：$Jobs"
}

<#
  执行一步 node 命令：打印命令 → 执行 → 非 0 退出码立即抛错。
  为什么不用 Start-Process：管道/控制台直连时子进程输出能实时看到，
  Ctrl+C 也能直接中断 bake.mjs（它自己会清理 ffmpeg 子进程）。
#>
function Invoke-NodeStep {
    param(
        [string]$Title,
        [string]$Target,
        [string[]]$NodeArgs
    )
    Write-Host ''
    Write-Host "── $Title ──" -ForegroundColor Cyan
    Write-Host "   输出：$Target"
    $shown = ($NodeArgs | ForEach-Object { if ($_ -match '\s') { '"' + $_ + '"' } else { $_ } }) -join ' '
    Write-Host "   node $shown" -ForegroundColor DarkGray
    if ($DryRun) {
        return
    }
    & node @NodeArgs
    if ($LASTEXITCODE -ne 0) {
        throw "$Title 失败（node 退出码 $LASTEXITCODE，看上面的输出）"
    }
}

Write-Host 'DSH PET 资源烘焙：一套命令产出 flash 热点集 + TF 卡全量集' -ForegroundColor Green
Write-Host "  esp32：$esp32Dir"
$bakeHint = if ($Force) { '，--force 强制重烤' } else { '，已有 manifest 跳过（断点续跑）' }
Write-Host "  并发：$Jobs$bakeHint"
if ($SkipBake) {
    Write-Host '  -SkipBake：跳过烘焙，直接用已有 assets-out-* 打包'
}
if ($DryRun) {
    Write-Host '  -DryRun：只打印命令，不执行' -ForegroundColor Yellow
}

# ── 0) -SkipBake 的前置检查：别等打包工具报"没有可打包的动画" ──
if ($SkipBake) {
    foreach ($dir in @($flashOutDir, $sdOutDir)) {
        if (-not (Test-Path -LiteralPath $dir)) {
            throw "-SkipBake 需要已有的烘焙产物，但找不到：$dir`n  去掉 -SkipBake 先跑一次完整烘焙。"
        }
    }
}

# ── 1) / 2) 烘焙 ──
if (-not $SkipBake) {
    $bakeExtra = @()
    if ($Force) { $bakeExtra += '--force' }

    # --out 传绝对路径：bake.mjs 内部把相对路径按"仓库根"解析，和当前目录无关，
    # 传绝对路径可以避免"产物跑到仓库根而不是 esp32/ 下"这种坑。
    Invoke-NodeStep -Title '1/4 烘焙 flash 热点集（15 个动画，--k 0.40）' -Target $flashOutDir -NodeArgs (
        @($bakeScript, '--preset', 'hot', '--k', '0.40', '--jobs', "$Jobs", '--out', $flashOutDir) + $bakeExtra
    )
    Invoke-NodeStep -Title '2/4 烘焙 TF 卡全量集（115 个动画，--k 0.42）' -Target $sdOutDir -NodeArgs (
        @($bakeScript, '--preset', 'all', '--k', '0.42', '--jobs', "$Jobs", '--out', $sdOutDir) + $bakeExtra
    )
}

# ── 3) / 4) 打包 ──
# flash：分区只有 12 MB，所以彩色 q70 + 遮罩 q70；打包工具默认把遮罩缩到一半
# （固件用 2× 双线性放大，软边几乎无感），这是塞进分区的关键（见 docs/assets-pack.md §4）。
Invoke-NodeStep -Title '3/4 打包 flash 热点集 → firmware/assets.pack（上限 12 MB）' -Target $flashPack -NodeArgs @(
    $packScript,
    '--src', $flashOutDir,
    '--quality', '70',
    '--mask-quality', '70',
    '--max-bytes', '12000000',
    '--out', $flashPack
)

# SD：卡大得多，用 q88 换画质；上限 400 MB（FAT32 单文件上限 4 GB，包内偏移是 u32，
# 都还有余量；真超了说明打包参数或素材有问题，宁可报错也别写坏卡上的包）。
Invoke-NodeStep -Title '4/4 打包 TF 卡全量集 → assets-sd.pack（上限 400 MB）' -Target $sdPack -NodeArgs @(
    $packScript,
    '--src', $sdOutDir,
    '--quality', '88',
    '--mask-quality', '88',
    '--mask-scale', '2',
    '--max-bytes', '400000000',
    '--out', $sdPack
)

# ── 汇总 ──
Write-Host ''
Write-Host '============================================================' -ForegroundColor Green
if ($DryRun) {
    Write-Host '（-DryRun：以上命令均未执行，没有生成/修改任何文件）' -ForegroundColor Yellow
    return
}

$missing = @()
foreach ($item in @(
    @{ Name = 'flash 热点集'; Path = $flashPack; Desc = '烧到 assets 分区（没插卡的兜底）' },
    @{ Name = 'TF 卡全量集'; Path = $sdPack;    Desc = '拷到卡根目录改名 assets.pack（插卡时优先）' }
)) {
    if (Test-Path -LiteralPath $item.Path) {
        $mib = (Get-Item -LiteralPath $item.Path).Length / 1MB
        Write-Host ('  {0}：{1:N2} MiB  {2}' -f $item.Name, $mib, $item.Path)
        Write-Host ('      {0}' -f $item.Desc) -ForegroundColor DarkGray
    } else {
        $missing += $item.Path
        Write-Host ('  {0}：**未生成**（{1}）' -f $item.Name, $item.Path) -ForegroundColor Red
    }
}
if ($missing.Count -gt 0) {
    throw ('这些产物没有生成，上面的打包步骤可能失败了：' + ($missing -join '；'))
}

Write-Host ''
Write-Host '下一步（脚本故意不代劳，避免误烧设备/误动你的卡）：'
Write-Host '  1) 烧 flash 热点集（分区表没改过时不需要 erase-flash）：'
Write-Host ("       & '{0}' -Port COM3" -f (Join-Path $esp32Dir 'scripts\flash-assets.ps1'))
Write-Host '  2) 全量集拷到 TF 卡（卡插电脑，拷完"安全弹出"再插回板子）：'
Write-Host ("       copy '{0}'  E:\assets.pack" -f $sdPack)
Write-Host '     （可选，音效）把 esp32\assets-sound\*.wav 拷到卡上 E:\sound\，见 docs/bring-up.md §6.3'
Write-Host '  3) 重启板子，串口应出现：'
Write-Host '       sd: TF 卡已挂载：...    assets: 本地资源包就绪：115 个动画 / ...（TF 卡 /sdcard/assets.pack）'
Write-Host '     （没插卡时应看到 15 个动画、来源是 flash —— 说明两套都生效了）'
