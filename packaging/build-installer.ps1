param(
    [string]$Root = 'D:\media\pdfword',
    [string]$Version = $null,
    # 待打包的运行目录，默认 <Root>\publish。
    # CI 上签完名后传的是 artifacts/app-signed，这样安装包里装的就是已签名的 exe。
    [string]$PublishDir = $null,
    [switch]$SkipPortable
)

# 一条命令出两个东西：
#   1) dist\JianxPdf-<ver>-win64-portable.7z    便携版（解压即用，7-Zip LZMA2 压缩）
#   2) dist\JianxPdf-<ver>-win64-setup.exe      安装包（Inno Setup 编译 packaging\JianxPdf.iss）
#
# 依赖：publish\ 已由 windeployqt 部署过；本机装有 Inno Setup 6（ISCC.exe）；
#       便携包优先用 7z.exe（7-Zip），找不到时回退成 zip。

$ErrorActionPreference = 'Stop'
$src = if ($PublishDir) { $PublishDir } else { Join-Path $Root 'publish' }
$exe = Join-Path $src 'JianxPdf.exe'
if (-not (Test-Path -LiteralPath $exe)) {
    throw "找不到 $exe —— 先构建 jianxpdf_ui，再 windeployqt 部署到 publish\（或给 -PublishDir 指定目录）"
}

# 版本号默认取 CMakeLists 的 project(VERSION)，保证安装包与「关于」窗口一致
if (-not $Version) {
    $cmake = Get-Content -LiteralPath (Join-Path $Root 'CMakeLists.txt') -Raw
    if ($cmake -match 'project\s*\(\s*JianxPdf\s+VERSION\s+([0-9.]+)') { $Version = $Matches[1] }
    else { $Version = '0.0.1' }
}
Write-Host "版本: $Version" -ForegroundColor Cyan

$dist = Join-Path $Root 'dist'
New-Item -ItemType Directory -Force -Path $dist | Out-Null

# ---------- 0) 干净的运行目录：主程序 + 运行库，不含 CLI / DLL / 测试残留 ----------
$appStage = Join-Path $Root 'packaging\_app'

# OpenSSL 运行库：数字签名靠它，windeployqt 不认识这个依赖。
# 缺了 libcrypto-*.dll，JianxPdf.exe 一启动就会报"找不到 DLL"，所以打包前在这里兜住。
$crypto = Get-ChildItem -LiteralPath $src -Recurse -File -Filter 'libcrypto-*.dll' -ErrorAction SilentlyContinue |
    Select-Object -First 1
if (-not $crypto) {
    $bins = @(
        (Join-Path $env:VCPKG_ROOT 'installed\x64-windows\bin'),
        'D:\vcpkg\installed\x64-windows\bin'
    ) | Where-Object { $_ -and (Test-Path -LiteralPath $_) }
    foreach ($bin in $bins) {
        $found = Get-ChildItem -LiteralPath $bin -File -Filter 'libcrypto-*.dll' -ErrorAction SilentlyContinue |
            Select-Object -First 1
        if ($found) {
            Copy-Item -LiteralPath $found.FullName -Destination $src -Force
            $crypto = $found
            break
        }
    }
}
if ($crypto) {
    Write-Host "OpenSSL 运行库: $($crypto.Name)" -ForegroundColor Cyan
} else {
    Write-Warning "publish\ 里没有 libcrypto-*.dll —— 打出来的包会起不来（数字签名依赖它），先补一份再打包"
}

if (Test-Path -LiteralPath $appStage) { Remove-Item -LiteralPath $appStage -Recurse -Force }
Write-Host "收集运行文件 ..."
$exclude = @('JianxPdf-cli.exe', 'JianxPdf.dll', 'pw_ctx_check.txt')
Get-ChildItem -LiteralPath $src -Recurse -File | Where-Object { $exclude -notcontains $_.Name } | ForEach-Object {
    $rel = $_.FullName.Substring($src.Length).TrimStart('\')
    $dst = Join-Path $appStage $rel
    $dir = Split-Path -Parent $dst
    if (-not (Test-Path -LiteralPath $dir)) { New-Item -ItemType Directory -Force -Path $dir | Out-Null }
    Copy-Item -LiteralPath $_.FullName -Destination $dst -Force
}
$appMb = [math]::Round(((Get-ChildItem -LiteralPath $appStage -Recurse -File | Measure-Object Length -Sum).Sum) / 1MB, 1)
Write-Host "  $appStage  ($appMb MB)"

# ---------- 1) 便携包：优先 7z（LZMA2 最大压缩），找不到 7z.exe 就回退 zip ----------
$sevenZip = @(
    'C:\Program Files\7-Zip\7z.exe',
    'C:\Program Files (x86)\7-Zip\7z.exe',
    (Join-Path $env:LOCALAPPDATA 'Programs\7-Zip\7z.exe')
) | Where-Object { Test-Path -LiteralPath $_ } | Select-Object -First 1

$portable = $null
if (-not $SkipPortable) {
    if ($sevenZip) {
        $portable = Join-Path $dist "JianxPdf-$Version-win64-portable.7z"
        if (Test-Path -LiteralPath $portable) { Remove-Item -LiteralPath $portable -Force }
        Write-Host "打包便携版（7z: $sevenZip）..."
        # "$appStage\*" 让归档根就是运行目录内容（不含 _app 这一层）
        & $sevenZip a -t7z -mx=9 -mmt=on "$portable" "$appStage\*" | Out-Null
        if ($LASTEXITCODE -ne 0 -or -not (Test-Path -LiteralPath $portable)) {
            throw "7z 打包失败（退出码 $LASTEXITCODE）"
        }
    } else {
        Write-Warning "没找到 7z.exe（7-Zip），回退成 zip"
        $portable = Join-Path $dist "JianxPdf-$Version-win64-portable.zip"
        if (Test-Path -LiteralPath $portable) { Remove-Item -LiteralPath $portable -Force }
        Write-Host "打包便携版（zip）..."
        Add-Type -AssemblyName System.IO.Compression.FileSystem
        [System.IO.Compression.ZipFile]::CreateFromDirectory(
            $appStage, $portable, [System.IO.Compression.CompressionLevel]::Optimal, $false)
    }
    Write-Host ("  {0}  ({1} MB)" -f $portable, [math]::Round((Get-Item -LiteralPath $portable).Length / 1MB, 1))
}

# ---------- 2) Inno Setup 编译安装包 ----------
$isccCandidates = @(
    (Join-Path $env:LOCALAPPDATA 'Programs\Inno Setup 6\ISCC.exe'),
    'C:\Program Files\Inno Setup 6\ISCC.exe',
    'C:\Program Files (x86)\Inno Setup 6\ISCC.exe'
)
$iscc = $isccCandidates | Where-Object { Test-Path -LiteralPath $_ } | Select-Object -First 1
if (-not $iscc) { throw "没找到 ISCC.exe —— 先安装 Inno Setup 6" }

$iss = Join-Path $Root 'packaging\JianxPdf.iss'
$setup = Join-Path $dist "JianxPdf-$Version-win64-setup.exe"
if (Test-Path -LiteralPath $setup) { Remove-Item -LiteralPath $setup -Force }

Write-Host "用 Inno Setup 编译安装包（ISCC: $iscc）..."
& $iscc "/DMyAppVersion=$Version" "$iss"
if ($LASTEXITCODE -ne 0) { throw "ISCC 返回 $LASTEXITCODE，见上面的编译日志" }

if (-not (Test-Path -LiteralPath $setup)) { throw "安装包没生成：$setup" }
Write-Host ""
Write-Host "完成：" -ForegroundColor Green
if (-not $SkipPortable) {
    Write-Host ("  便携版  {0}  ({1} MB)" -f $portable, [math]::Round((Get-Item -LiteralPath $portable).Length / 1MB, 1))
}
Write-Host ("  安装包  {0}  ({1} MB)" -f $setup, [math]::Round((Get-Item -LiteralPath $setup).Length / 1MB, 1))
