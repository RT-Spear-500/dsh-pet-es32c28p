# =============================================================================
# 生成 LVGL 中文字库（GB2312 一级汉字 3755 + ASCII + 全角标点）
#
# 【为什么不用 LVGL 自带的 CJK 字体】
#   lv_font_simsun_16_cjk / lv_font_source_han_sans_sc_16_cjk 名字里带 CJK，
#   但里面**只有 1000 个部首和偏旁**，不是常用汉字。实测 "中"、"文"、"连"、
#   "已" 全都找不到，中文界面全是方框 + 每秒几十行 "glyph dsc. not found"。
#   所以必须自己从系统 TTF 生成。
#
# 【为什么用黑体 simhei.ttf】
#   单文件 TTF（不是 .ttc 集合，lv_font_conv 直接可读）；黑体无衬线，
#   小字号下比宋体清晰得多 —— 这块 2.8 寸屏不做抗锯齿放大，字形要够粗。
#
# 【为什么要 GB2312 一级汉字】
#   一级汉字 3755 个覆盖日常用字 99.7% 以上，足够桌宠气泡/菜单/提示用；
#   再往上加二级汉字（+3008 字）flash 要多花 ~400 KB，收益很低。
#   缺字时会显示方框（LVGL 的 font placeholder），不会崩。
#
# 用法：
#   cd esp32/tools/fontgen
#   npm install          # 装 lv_font_conv
#   .\gen-fonts.ps1
#
# 产物：esp32/shared/ui/fonts/dsh_pet_font_{16,14}.c
#       （放进 shared/ 是为了固件和 PC 模拟器用**同一份**字库，中文效果不会分叉）
# =============================================================================
param(
    [string]$FontFile  = 'C:\Windows\Fonts\simhei.ttf',
    [string]$Charset   = (Join-Path $PSScriptRoot 'charset.txt'),
    [string]$OutDir    = (Join-Path $PSScriptRoot '..\..\shared\ui\fonts')
)

$ErrorActionPreference = 'Stop'

if (-not (Test-Path $FontFile)) { throw "找不到字体文件：$FontFile" }
if (-not (Test-Path $Charset))  { throw "找不到字符集：$Charset（先运行 gen-charset 生成）" }

$conv = Join-Path $PSScriptRoot 'node_modules\lv_font_conv\lv_font_conv.js'
if (-not (Test-Path $conv)) {
    throw "没装 lv_font_conv。先执行：npm install"
}

New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

# 16px = 气泡正文（body）；14px = 菜单项/小字（small）
# bpp 4：16px 汉字抗锯齿够用；bpp 8 体积翻倍、肉眼几乎无差别。
# 不压缩：解压要 CPU，而 CJK 字形很小，压缩收益有限，直接位图查找更快。
$targets = @(
    @{ size = 16; file = 'dsh_pet_font_16.c' },
    @{ size = 14; file = 'dsh_pet_font_14.c' }
)

# ⚠️ lv_font_conv 1.5.2 没有 --symbols-file / --lv-font-name：
#    字符列表只能走 --symbols；C 里的变量名**由输出文件名**决定
#    （dsh_pet_font_16.c → const lv_font_t dsh_pet_font_16），所以文件名不能随便改。
$charsetText = (Get-Content -LiteralPath $Charset -Raw -Encoding UTF8).TrimEnd("`r", "`n")
Write-Host ("字符集：{0} 个字符" -f $charsetText.Length) -ForegroundColor DarkGray

foreach ($t in $targets) {
    $out = Join-Path $OutDir $t.file
    Write-Host ("[{0}px] 生成 {1} …" -f $t.size, $t.file) -ForegroundColor Cyan
    & node $conv --font $FontFile --size $t.size --bpp 4 --format lvgl `
            --lv-include lvgl.h --symbols $charsetText `
            --no-kerning --no-compress `
            -o $out
    if ($LASTEXITCODE -ne 0) { throw "lv_font_conv 失败（$($t.size)px）" }
    $kb = [math]::Round((Get-Item $out).Length / 1KB)
    Write-Host ("       -> {0} KB" -f $kb) -ForegroundColor DarkGray
}

Write-Host ''
Write-Host '完成。产物：' -ForegroundColor Green
Get-ChildItem $OutDir -Filter '*.c' | ForEach-Object { "  {0,-24} {1,6:N0} KB" -f $_.Name, ($_.Length/1KB) }
