<#
.SYNOPSIS
    把一个驱动包打成"提交微软 attestation 签名"用的 cab，并先跑 InfVerif 通用驱动校验。

.DESCRIPTION
    attestation（硬件开发中心）提交要求：一个 cab，里面正好包含 .inf + .sys + .cat 三个文件，
    文件名纯 ASCII、不带路径。本脚本从成品目录取这三个文件打 cab，顺手跑 InfVerif /u /w。

    注意：attestation 签回来的是"微软签名的 .sys/.cat"，签名后 .sys 一个字节都不能改，
    否则签名失效。所以每次提交前先把版本号、DriverVer 冻死。

.PARAMETER DriverDir
    驱动成品目录，默认 ..\driver-package

.PARAMETER OutDir
    cab 输出目录，默认 .\attestation

.PARAMETER Name
    驱动基名，默认 BaiZeWdmDriver

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File .\make_attestation_cab.ps1
#>
[CmdletBinding()]
param(
    [string]$DriverDir = '',
    [string]$OutDir    = '',
    [string]$Name      = 'BaiZeWdmDriver',
    [switch]$SkipInfVerif
)

$ErrorActionPreference = 'Stop'

function Info($m) { Write-Host "  $m" }
function OK($m)   { Write-Host "  [OK]   $m" -ForegroundColor Green }
function Bad($m)  { Write-Host "  [失败] $m" -ForegroundColor Red }

if (-not $DriverDir) { $DriverDir = Join-Path $PSScriptRoot '..\driver-package' }
if (-not $OutDir)    { $OutDir    = Join-Path $PSScriptRoot 'attestation' }

$DriverDir = (Resolve-Path $DriverDir).Path
if (-not (Test-Path $OutDir)) { New-Item -ItemType Directory -Path $OutDir -Force | Out-Null }
$OutDir = (Resolve-Path $OutDir).Path

# ---- 1. 找齐三个文件 -------------------------------------------------------
$inf = Join-Path $DriverDir "$Name.inf"
$sys = Join-Path $DriverDir "$Name.sys"
$cat = Get-ChildItem $DriverDir -Filter '*.cat' -File | Select-Object -First 1

foreach ($p in @($inf, $sys)) {
    if (-not (Test-Path $p)) { Bad "缺少 $p"; exit 1 }
}
if (-not $cat) { Bad "目录里没有 .cat（先用 inf2cat + signtool 生成并自签）"; exit 1 }

# cab 内统一用 INF 里 CatalogFile 声明的名字，避免大小写不一致
$catName = "$Name.cat"
$infCat  = (Select-String -Path $inf -Pattern '^\s*CatalogFile\s*=\s*(\S+)' -AllMatches).Matches
if ($infCat.Count -gt 0) { $catName = $infCat[0].Groups[1].Value.Trim() }

OK "inf = $inf"
OK ("sys = {0}  ({1:N0} B)" -f $sys, (Get-Item $sys).Length)
OK ("cat = {0}  ({1:N0} B)" -f $cat.FullName, $cat.Length)

# ---- 2. InfVerif 通用驱动校验 ---------------------------------------------
if (-not $SkipInfVerif) {
    $iv = Get-ChildItem 'C:\Program Files (x86)\Windows Kits\10\Tools' -Recurse -Filter 'infverif.exe' -ErrorAction SilentlyContinue |
          Where-Object { $_.FullName -match '\\x64\\' } | Sort-Object FullName -Descending | Select-Object -First 1
    if ($iv) {
        Info "InfVerif: $($iv.FullName)"
        & $iv.FullName /u $inf
        if ($LASTEXITCODE -ne 0) {
            Bad "InfVerif 返回 $LASTEXITCODE —— 通用驱动校验没过，attestation 会被拒。先按上面的报告改 INF。"
            exit 1
        }
        OK 'InfVerif /u 通过（通用驱动校验）'
    } else {
        Info '没找到 InfVerif.exe（跳过校验，不阻塞打包）'
    }
}

# ---- 3. 打 cab ------------------------------------------------------------
$staged = Join-Path $env:TEMP ('bz_attest_' + [guid]::NewGuid().ToString('N').Substring(0,8))
New-Item -ItemType Directory -Path $staged -Force | Out-Null
Copy-Item $inf (Join-Path $staged "$Name.inf") -Force
Copy-Item $sys (Join-Path $staged "$Name.sys") -Force
Copy-Item $cat.FullName (Join-Path $staged $catName) -Force

$ddf = Join-Path $staged 'pkg.ddf'
# P1-3.4: quote paths in the DDF, keep it ASCII, and check makecab's exit code.
$outDirDdf = $OutDir
$stagedAscii = $staged
if ($outDirDdf -match '[^\x00-\x7F]') {
    # makecab's DDF parser uses the ANSI/OEM code page; fall back to a short path.
    $short = (& cmd.exe /c "for %I in (`"$outDirDdf`") do @echo %~sI" 2>$null | Select-Object -First 1)
    if ($short) { $outDirDdf = $short.Trim() }
}
@"
.Set CabinetNameTemplate="$Name.cab"
.Set DiskDirectoryTemplate="$outDirDdf"
.Set CompressionType=MSZIP
.Set Cabinet=on
.Set Compress=on
"$Name.inf"
"$Name.sys"
"$catName"
"@ | Set-Content -Path $ddf -Encoding ASCII

Push-Location $staged
$cabRc = 1
try {
    & makecab.exe /f pkg.ddf | Out-Null
    $cabRc = $LASTEXITCODE
} finally {
    Pop-Location
}
if ($cabRc -ne 0) { Bad "makecab 失败 (exit $cabRc)"; Remove-Item $staged -Recurse -Force -ErrorAction SilentlyContinue; exit 1 }

$cab = Join-Path $OutDir "$Name.cab"
if (-not (Test-Path $cab)) { Bad "makecab 没产出 $cab"; exit 1 }
OK ("cab = {0}  ({1:N0} B)" -f $cab, (Get-Item $cab).Length)

# ---- 4. 列内容核对 --------------------------------------------------------
Info 'cab 内容：'
& "$env:SystemRoot\System32\expand.exe" -D $cab | ForEach-Object { if ($_ -match '\S') { Info "    $_" } }

Remove-Item $staged -Recurse -Force -ErrorAction SilentlyContinue

Write-Host ''
OK '打包完成。把上面这个 cab 上传到 Partner Center → Hardware → Submit new → Attestation signing。'
Info '提交时选 Windows 10/11 x64，输入驱动的产品名与版本（与 INF 里的 DriverVer 一致）。'
