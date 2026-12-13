# 修补 esp-sr 对 cjson 的组件名依赖（Managed Component 每次重拉都会覆盖，构建前跑一遍）
#
# 背景：esp-sr 2.6.x 的 CMakeLists.txt 用 `idf_component_get_property(... espressif__cjson ...)`
# 去取 cjson 的库名，但本项目通过 `main/idf_component.yml` 的 override_path 用的是
# `third_party/cjson`（组件名 `cjson`），属性名对不上，链接期找不到 cjson 库。
# 这里把属性名改成 `cjson`；幂等，重复跑没关系。
#
# 用法：pwsh -NoProfile -File esp32/firmware/tools/patch-esp-sr-cjson.ps1
$ErrorActionPreference = 'Stop'
$cmake = Join-Path $PSScriptRoot '..\managed_components\espressif__esp-sr\CMakeLists.txt' | Resolve-Path
$text = Get-Content -Raw -LiteralPath $cmake
if ($text -match 'idf_component_get_property\(\s*cjson_lib\s+cjson\s+COMPONENT_LIB\s*\)') {
    Write-Host "已经修过：$cmake"
    exit 0
}
$patched = $text -replace 'idf_component_get_property\(\s*cjson_lib\s+espressif__cjson\s+COMPONENT_LIB\s*\)',
                         'idf_component_get_property(cjson_lib cjson COMPONENT_LIB)'
if ($patched -eq $text) {
    Write-Warning "没找到 esp-sr 里的 cjson 属性行，组件版本可能变了；打开 $cmake 手工确认"
    exit 1
}
Set-Content -LiteralPath $cmake -Value $patched -NoNewline
Write-Host "已修补 cjson 依赖：$cmake"
