<#
  一键重编驱动（+可选插件/配套工具/安装器）+ 生成/签名 .cat + 刷新所有成品目录
  ==================================================================
  用法：
    powershell -NoProfile -ExecutionPolicy Bypass -File build_driver.ps1
    powershell -NoProfile -ExecutionPolicy Bypass -File build_driver.ps1 -WithPlugins -WithInstaller
        -WithPlugins    同步重编 VST3 插件、BaiZeControl、BaiZeEndpointRenamer 与 diag_endpoints
        -WithInstaller  同步重编 Inno Setup 安装器（需要已安装 Inno Setup 6/7）
        -SkipBuild      跳过驱动 msbuild（只重签 .cat 并刷新成品；若缺驱动缓存则跳过驱动段）
        -Jobs 2         并行度上限（默认 2）
        -HighPriority   使用正常进程优先级（默认 BelowNormal）
#>
[CmdletBinding()]
param(
    [switch]$SkipBuild,
    [switch]$WithPlugins,
    [switch]$WithInstaller,
    [int]$Jobs = 2,
    [switch]$HighPriority
)

$ErrorActionPreference = 'Continue'
$ROOT    = $PSScriptRoot
$DRV     = Join-Path $ROOT 'Virtual-Audio-Driver-main'
$PKG     = Join-Path $DRV 'x64\Release\package'
$PLUGINS = Join-Path $ROOT 'wdm-vst3-juce'
$CTRL    = Join-Path $ROOT 'baize-control'
$RENAMER = Join-Path $ROOT 'endpoint-renamer'
if ($Jobs -lt 1) { $Jobs = 1 }

function Step([string]$t) { Write-Host ''; Write-Host ("=" * 70) -ForegroundColor DarkCyan; Write-Host "  $t" -ForegroundColor Cyan; Write-Host ("=" * 70) -ForegroundColor DarkCyan }
function OK([string]$t)   { Write-Host "  [OK]   $t" -ForegroundColor Green }
function Warn([string]$t) { Write-Host "  [注意] $t" -ForegroundColor Yellow }
function Bad([string]$t)  { Write-Host "  [失败] $t" -ForegroundColor Red }
function Info([string]$t) { Write-Host "         $t" -ForegroundColor Gray }

function Invoke-Tool {
    param(
        [Parameter(Mandatory)][string]   $Exe,
        [Parameter(Mandatory)][string[]] $Arguments,
        [string] $WorkDir
    )
    $argLine = ($Arguments | ForEach-Object { if ($_ -match '\s') { '"' + $_ + '"' } else { $_ } }) -join ' '
    Write-Host ("         > {0} {1}" -f (Split-Path $Exe -Leaf), $argLine) -ForegroundColor DarkGray
    if ($WorkDir) { Push-Location $WorkDir }
    try {
        & $Exe @Arguments 2>&1 | ForEach-Object { Info ([string]$_) }
        return $LASTEXITCODE
    } finally {
        if ($WorkDir) { Pop-Location }
    }
}

function Find-VisualStudio {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    $installPath = $null
    $installVer  = $null
    if (Test-Path $vswhere) {
        $installPath = (& $vswhere -latest -products * -requires Microsoft.Component.MSBuild -property installationPath 2>$null | Select-Object -First 1)
        $installVer  = (& $vswhere -latest -products * -requires Microsoft.Component.MSBuild -property installationVersion 2>$null | Select-Object -First 1)
        if ($installPath) { $installPath = $installPath.Trim() }
        if ($installVer)  { $installVer  = $installVer.Trim() }
    }
    if (-not $installPath -or -not (Test-Path $installPath)) {
        foreach ($ver in @('18', '2022', '2019')) {
            foreach ($ed in @('Community', 'Professional', 'Enterprise', 'BuildTools', 'Preview')) {
                $cand = "C:\Program Files\Microsoft Visual Studio\$ver\$ed"
                if (Test-Path $cand) { $installPath = $cand; break }
            }
            if ($installPath) { break }
        }
    }
    $msbuild = $null
    if ($installPath) {
        $candMsb = Join-Path $installPath 'MSBuild\Current\Bin\MSBuild.exe'
        if (Test-Path $candMsb) { $msbuild = $candMsb }
    }
    $cmakeGen = $null
    if ($installVer -match '^18\.' -or ($installPath -match '\\18\\')) {
        $cmakeGen = 'Visual Studio 18 2026'
    } elseif ($installVer -match '^17\.' -or ($installPath -match '\\2022\\')) {
        $cmakeGen = 'Visual Studio 17 2022'
    } elseif ($installVer -match '^16\.' -or ($installPath -match '\\2019\\')) {
        $cmakeGen = 'Visual Studio 16 2019'
    }
    return @{ Path = $installPath; MSBuild = $msbuild; CMakeGenerator = $cmakeGen }
}

function Find-VcpkgToolchain {
    $roots = @(
        $env:VCPKG_ROOT,
        $env:VCPKG_INSTALLATION_ROOT,
        (Join-Path $env:USERPROFILE 'vcpkg'),
        'C:\vcpkg',
        'D:\vcpkg'
    ) | Where-Object { $_ -and $_.Trim() -ne '' }
    $vcpkgCmd = (Get-Command vcpkg -ErrorAction SilentlyContinue).Source
    if ($vcpkgCmd) { $roots += (Split-Path $vcpkgCmd -Parent) }

    foreach ($r in ($roots | Select-Object -Unique)) {
        $tc = Join-Path $r 'scripts\buildsystems\vcpkg.cmake'
        if (Test-Path $tc) { return ($tc -replace '\\', '/') }
    }
    return $null
}

function Find-WdkTool([string]$name, [string]$preferredVer) {
    $kitsRoot = 'C:\Program Files (x86)\Windows Kits\10'
    $cands = @(
        (Join-Path $kitsRoot "bin\$preferredVer\x64\$name"),
        (Join-Path $kitsRoot "bin\$preferredVer\x86\$name"),
        (Join-Path $kitsRoot "Tools\$preferredVer\x64\$name")
    )
    foreach ($c in $cands) { if (Test-Path $c) { return $c } }
    foreach ($sub in @('bin', 'Tools')) {
        $any = Get-ChildItem (Join-Path $kitsRoot $sub) -Recurse -Filter $name -ErrorAction SilentlyContinue |
               Where-Object { $_.FullName -match '\\x64\\' } |
               Sort-Object FullName -Descending | Select-Object -First 1
        if ($any) { return $any.FullName }
    }
    $anyFallback = Get-ChildItem (Join-Path $kitsRoot 'bin') -Recurse -Filter $name -ErrorAction SilentlyContinue |
                   Sort-Object FullName -Descending | Select-Object -First 1
    if ($anyFallback) { return $anyFallback.FullName }
    return $null
}

function Find-InnoSetup {
    if ($env:INNO_ISCC -and (Test-Path $env:INNO_ISCC)) { return $env:INNO_ISCC }
    $cmd = (Get-Command ISCC.exe -ErrorAction SilentlyContinue).Source
    if ($cmd) { return $cmd }
    foreach ($regPath in @(
        'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\Inno Setup*',
        'HKLM:\SOFTWARE\WOW6432Node\Microsoft\Windows\CurrentVersion\Uninstall\Inno Setup*'
    )) {
        $items = Get-ItemProperty $regPath -ErrorAction SilentlyContinue
        foreach ($it in $items) {
            if ($it.InstallLocation) {
                $p = Join-Path $it.InstallLocation 'ISCC.exe'
                if (Test-Path $p) { return $p }
            }
        }
    }
    foreach ($base in @("${env:ProgramFiles(x86)}", $env:ProgramFiles, 'D:')) {
        if (-not $base) { continue }
        foreach ($ver in @('Inno Setup 7', 'Inno Setup 6')) {
            $p = Join-Path $base "$ver\ISCC.exe"
            if (Test-Path $p) { return $p }
        }
    }
    return $null
}

$vs      = Find-VisualStudio
$MSB     = $vs.MSBuild
$CMAKE   = (Get-Command cmake -ErrorAction SilentlyContinue).Source
if (-not $CMAKE) { $CMAKE = 'C:\Program Files\CMake\bin\cmake.exe' }

Write-Host ''
Write-Host '  BaiZe WDM Driver - Build + Sign + Stage Packages' -ForegroundColor Magenta
if (-not $HighPriority) {
    try {
        (Get-Process -Id $PID).PriorityClass = [System.Diagnostics.ProcessPriorityClass]::BelowNormal
        Write-Host ("  (BelowNormal priority, parallel jobs: {0}; pass -Jobs 4 -HighPriority for max speed)" -f $Jobs) -ForegroundColor DarkGray
    } catch {
        Write-Host ("  (Failed to lower priority: {0})" -f $_.Exception.Message) -ForegroundColor Yellow
    }
}

if (-not $MSB -or -not (Test-Path $MSB)) { Bad "找不到 MSBuild.exe（请安装 Visual Studio 2022/2026 及 C++/WDK 工作负载）"; exit 1 }
if (-not (Test-Path $DRV)) { Bad "找不到驱动源码目录：$DRV"; exit 1 }

# ---------------------------------------------------------------- 1. 编译驱动
if (-not $SkipBuild) {
    Step '1/5 · 编译驱动 (msbuild)'
    $buildStart = Get-Date
    $rc = Invoke-Tool -Exe $MSB -WorkDir $DRV -Arguments @(
        'VirtualAudioDriver.sln',
        '/p:Configuration=Release', '/p:Platform=x64',
        '/p:VisualStudioVersion=17.0', '/p:SkipPackageVerification=true',
        '/p:ApiValidator_Enable=false', '/p:UseInfVerifierEx=false',
        '/p:Inf2CatWindowsVersionList=10_NI_X64', '/p:Inf2CatUseLocalTime=true',
        "/m:$Jobs", "/p:CL_MPCount=$Jobs",
        '/v:minimal', '/nologo'
    )
    if ($rc -ne 0) {
        $newSys = Join-Path $PKG 'BaiZeWdmDriver.sys'
        $fresh = (Test-Path $newSys) -and ((Get-Item $newSys).LastWriteTime -ge $buildStart)
        if (-not $fresh) {
            Bad ("msbuild 失败且未产出新的 .sys（exit {0}）" -f $rc)
            exit 1
        }
        Warn ("msbuild 退出码 = {0}（package/inf2cat 步骤可能失败），但新 .sys 已产出，继续手动补 .cat" -f $rc)
    } else {
        OK 'msbuild 成功'
    }
} else {
    Info '跳过驱动编译 (-SkipBuild)'
}

# ---------------------------------------------------------------- 1b. 插件与配套桌面工具（可选）
if ($WithPlugins) {
    Step '1b/5 · 编译 VST3 插件与配套工具 (cmake + vcpkg)'
    if (-not $CMAKE -or -not (Test-Path $CMAKE)) { Bad "找不到 cmake.exe"; exit 1 }
    $vcpkgTc = Find-VcpkgToolchain
    if (-not $vcpkgTc) { Bad "找不到 vcpkg.cmake（请设置环境变量 VCPKG_ROOT 指向 vcpkg 根目录）"; exit 1 }
    Info ("vcpkg toolchain: {0}" -f $vcpkgTc)

    $genArgs = if ($vs.CMakeGenerator) { @('-G', $vs.CMakeGenerator, '-A', 'x64') } else { @('-A', 'x64') }

    # VST3 插件 + diag_endpoints
    $rc = Invoke-Tool -Exe $CMAKE -WorkDir $PLUGINS -Arguments (
        @('-S', '.', '-B', 'build') + $genArgs + @(
            "-DCMAKE_TOOLCHAIN_FILE=$vcpkgTc",
            '-DVCPKG_TARGET_TRIPLET=x64-windows',
            '-DWDM_BUILD_TOOLS=ON'
        ))
    if ($rc -ne 0) { Bad "wdm-vst3-juce cmake 配置失败 (exit $rc)"; exit 1 }
    $rc = Invoke-Tool -Exe $CMAKE -WorkDir $PLUGINS -Arguments @('--build', 'build', '--config', 'Release', '--parallel', "$Jobs", '--', "/p:CL_MPCount=$Jobs")
    if ($rc -ne 0) { Bad "wdm-vst3-juce 构建失败 (exit $rc)"; exit 1 }

    $plugTargets = @(
        (Join-Path $ROOT 'vst3-plugins'),
        (Join-Path $ROOT '手动安装\02_插件')
    )
    foreach ($n in 'WDM-TO-VST', 'VST-TO-WDM') {
        $src = Join-Path $PLUGINS "build\${n}_artefacts\Release\VST3\$n.vst3"
        if (-not (Test-Path $src)) { Bad "找不到插件产物：$src"; exit 1 }
        foreach ($t in $plugTargets) {
            if (-not (Test-Path $t)) { New-Item -ItemType Directory -Path $t -Force | Out-Null }
            $dst = Join-Path $t "$n.vst3"
            if (Test-Path $dst) { Remove-Item $dst -Recurse -Force }
            Copy-Item $src $t -Recurse -Force
        }
        OK ("{0}.vst3 -> vst3-plugins + 手动安装\02_插件" -f $n)
    }

    $diagExe = Join-Path $PLUGINS 'build\Release\diag_endpoints.exe'
    if (Test-Path $diagExe) {
        $toolsDir = Join-Path $ROOT 'driver-wdm\tools'
        if (-not (Test-Path $toolsDir)) { New-Item -ItemType Directory -Path $toolsDir -Force | Out-Null }
        Copy-Item $diagExe $toolsDir -Force
        OK 'diag_endpoints.exe -> driver-wdm\tools'
    }

    # BaiZeControl
    if (Test-Path $CTRL) {
        $rc = Invoke-Tool -Exe $CMAKE -WorkDir $CTRL -Arguments (
            @('-S', '.', '-B', 'build') + $genArgs + @(
                "-DCMAKE_TOOLCHAIN_FILE=$vcpkgTc",
                '-DVCPKG_TARGET_TRIPLET=x64-windows'
            ))
        if ($rc -ne 0) { Bad "baize-control cmake 配置失败 (exit $rc)"; exit 1 }
        $rc = Invoke-Tool -Exe $CMAKE -WorkDir $CTRL -Arguments @('--build', 'build', '--config', 'Release', '--parallel', "$Jobs", '--', "/p:CL_MPCount=$Jobs")
        if ($rc -ne 0) { Bad "baize-control 构建失败 (exit $rc)"; exit 1 }
        $ctrlExe = Join-Path $CTRL 'build\BaiZeControl_artefacts\Release\BaiZeControl.exe'
        if (-not (Test-Path $ctrlExe)) { Bad "找不到 BaiZeControl.exe：$ctrlExe"; exit 1 }
        $manDir = Join-Path $ROOT '手动安装'
        if (-not (Test-Path $manDir)) { New-Item -ItemType Directory -Path $manDir -Force | Out-Null }
        Copy-Item $ctrlExe $manDir -Force
        OK 'BaiZeControl.exe -> 手动安装\'
    }

    # BaiZeEndpointRenamer
    if (Test-Path $RENAMER) {
        $rc = Invoke-Tool -Exe $CMAKE -WorkDir $RENAMER -Arguments (@('-S', '.', '-B', 'build') + $genArgs)
        if ($rc -ne 0) { Bad "endpoint-renamer cmake 配置失败 (exit $rc)"; exit 1 }
        $rc = Invoke-Tool -Exe $CMAKE -WorkDir $RENAMER -Arguments @('--build', 'build', '--config', 'Release', '--parallel', "$Jobs")
        if ($rc -ne 0) { Bad "endpoint-renamer 构建失败 (exit $rc)"; exit 1 }
        $renExe = Join-Path $RENAMER 'build\Release\BaiZeEndpointRenamer.exe'
        if (-not (Test-Path $renExe)) { Bad "找不到 BaiZeEndpointRenamer.exe：$renExe"; exit 1 }
        foreach ($rt in @(
            (Join-Path $ROOT 'driver-package'),
            (Join-Path $ROOT 'driver-wdm\renamer'),
            (Join-Path $ROOT '手动安装\03_端点改名')
        )) {
            if (-not (Test-Path $rt)) { New-Item -ItemType Directory -Path $rt -Force | Out-Null }
            Copy-Item $renExe $rt -Force
        }
        OK 'BaiZeEndpointRenamer.exe -> driver-package + driver-wdm\renamer + 手动安装\03_端点改名'
    }
}

$sys = Join-Path $PKG 'BaiZeWdmDriver.sys'
$inf = Join-Path $PKG 'BaiZeWdmDriver.inf'
$cat = Join-Path $PKG 'BaiZeWdmDriver.cat'
$missing = @($sys, $inf) | Where-Object { -not (Test-Path $_) }
if ($missing.Count -gt 0) {
    if (-not $SkipBuild) {
        Bad ("缺少编译产物：{0}" -f ($missing -join ', '))
        exit 1
    }
    Warn ("驱动构建缓存缺失（{0}），且指定了 -SkipBuild ⇒ 跳过驱动段。" -f $PKG)
    exit 0
}
OK ("编译产物：sys {0} 字节 / inf {1} 字节（{2}）" -f (Get-Item $sys).Length, (Get-Item $inf).Length, (Get-Item $inf).LastWriteTime)

# ---------------------------------------------------------------- 2. 证书
Step '2/5 · 找测试签名证书 (WDKTestCert)'
$cert = $null
foreach ($store in 'Cert:\CurrentUser\My', 'Cert:\LocalMachine\My') {
    $cert = Get-ChildItem $store -ErrorAction SilentlyContinue |
            Where-Object { $_.Subject -match 'WDKTestCert' -and $_.HasPrivateKey } |
            Sort-Object NotAfter -Descending | Select-Object -First 1
    if ($cert) { break }
}
if (-not $cert) { Bad '找不到带私钥的 WDKTestCert（请先在 VS/WDK 环境生成测试签名证书）'; exit 1 }
OK ("{0}  指纹 {1}  有效期至 {2}" -f $cert.Subject, $cert.Thumbprint, $cert.NotAfter)

$signtool = Find-WdkTool 'signtool.exe' '10.0.22621.0'
$inf2cat  = Find-WdkTool 'inf2cat.exe'  '10.0.26100.0'
if (-not $signtool) { Bad '找不到 signtool.exe'; exit 1 }
if (-not $inf2cat)  { Bad '找不到 inf2cat.exe'; exit 1 }

# ---------------------------------------------------------------- 3. 签 .sys
Step '3/5 · 确保 .sys 已签名'
$sig = Get-AuthenticodeSignature $sys
if ($sig.SignerCertificate) {
    OK ("新 .sys 已带签名：{0}" -f $sig.SignerCertificate.Subject)
} else {
    & $signtool sign /fd sha256 /sha1 $cert.Thumbprint $sys 2>&1 | ForEach-Object { Info ([string]$_) }
    if ($LASTEXITCODE -ne 0) { Bad ("signtool sign .sys 失败 (exit {0})" -f $LASTEXITCODE); exit 1 }
    OK '已补签 .sys'
}

# ---------------------------------------------------------------- 4. cat
Step '4/5 · 重新生成并签名 .cat'
$catStart = Get-Date
& $inf2cat /os:10_NI_X64 /uselocaltime /driver:"$PKG" 2>&1 | ForEach-Object { Info ([string]$_) }
if ($LASTEXITCODE -ne 0) { Bad ("inf2cat 失败 (exit {0})" -f $LASTEXITCODE); exit 1 }
if (-not (Test-Path $cat) -or ((Get-Item $cat).LastWriteTime -lt $catStart.AddSeconds(-2))) { Bad '.cat 未更新'; exit 1 }
$signCatOut = & $signtool sign /fd sha256 /sha1 $cert.Thumbprint $cat 2>&1
$signCatRc = $LASTEXITCODE
$signCatOut | Select-String -Pattern 'Successfully signed|errors|Error' | ForEach-Object { Info ([string]$_) }
if ($signCatRc -ne 0) { Bad ("signtool sign .cat 失败 (exit {0})" -f $signCatRc); exit 1 }
OK '已完成 inf2cat + 签名'

Step '4.5/5 · 校验 .cat 是否覆盖新的 .inf/.sys'
$vOut = & $signtool verify /pa /c $cat $inf $sys 2>&1 | Out-String
$vRc = $LASTEXITCODE
if ($vOut -match 'not found in the specified catalog') { Bad '目录文件未覆盖新文件（哈希不匹配）'; exit 1 }
if ($vRc -eq 0 -or ($vOut -match '0x800B0109' -and $vOut -notmatch '0x800B0101|0x800B010C|CERT_E_EXPIRED|CERT_E_REVOKED')) {
    OK '覆盖校验通过'
} else {
    Bad ("signtool verify 失败 (exit {0})" -f $vRc); exit 1
}

# ---------------------------------------------------------------- 5. 刷成品
Step '5/5 · 刷新成品目录'
$targets = @(
    (Join-Path $ROOT 'driver-package'),
    (Join-Path $ROOT '手动安装\01_驱动'),
    (Join-Path $ROOT 'driver-wdm\driver')
)
$hash = (Get-FileHash $sys -Algorithm SHA256).Hash
$devcon = Find-WdkTool 'devcon.exe' '10.0.26100.0'
foreach ($t in $targets) {
    if (-not (Test-Path $t)) { New-Item -ItemType Directory -Path $t -Force | Out-Null }
    Copy-Item $sys, $inf, $cat $t -Force
    Export-Certificate -Cert $cert -FilePath (Join-Path $t 'WDKTestCert.cer') -Force | Out-Null
    $h = (Get-FileHash (Join-Path $t 'BaiZeWdmDriver.sys') -Algorithm SHA256).Hash
    if ($h -eq $hash) { OK ("{0}  (sys {1})" -f $t.Replace("$ROOT\", ''), $h.Substring(0, 16)) }
    else { Bad ("{0} 拷贝后哈希不一致！" -f $t); exit 1 }
}

if ($devcon -and (Test-Path $devcon)) {
    foreach ($dt in @((Join-Path $ROOT 'driver-package'), (Join-Path $ROOT '手动安装\01_驱动'), (Join-Path $ROOT 'driver-wdm\tools'))) {
        if (-not (Test-Path $dt)) { New-Item -ItemType Directory -Path $dt -Force | Out-Null }
        Copy-Item $devcon $dt -Force
    }
    OK ("devcon.exe 已从 WDK 复制：{0}" -f $devcon)
} else {
    Warn '未在 WDK 目录找到 devcon.exe，如需离线手工安装请从 WDK Tools\x64 复制 devcon.exe'
}

# 同步测试证书与可选工具产物（仅在产物存在时复制，不因本轮未构建而失败）
$certSrc = Join-Path $ROOT 'driver-package\WDKTestCert.cer'
if (Test-Path $certSrc) {
    foreach ($dst in @('手动安装\01_驱动\WDKTestCert.cer', 'driver-wdm\driver\WDKTestCert.cer')) {
        $p = Join-Path $ROOT $dst
        if (Test-Path (Split-Path $p -Parent)) {
            Copy-Item $certSrc $p -Force
        }
    }
    OK '已同步 WDKTestCert.cer'
}
$renamerOut = Join-Path $ROOT 'endpoint-renamer\build\Release\BaiZeEndpointRenamer.exe'
if (Test-Path $renamerOut) {
    foreach ($dstDir in @('driver-package', 'driver-wdm\renamer', '手动安装\03_端点改名')) {
        $p = Join-Path $ROOT $dstDir
        if (Test-Path $p) { Copy-Item $renamerOut (Join-Path $p 'BaiZeEndpointRenamer.exe') -Force }
    }
    OK '已同步 BaiZeEndpointRenamer.exe'
}
$ctrlOut = Join-Path $ROOT 'baize-control\build\BaiZeControl_artefacts\Release\BaiZeControl.exe'
if (-not (Test-Path $ctrlOut)) {
    $ctrlAlt = Join-Path $ROOT 'baize-control\build\Release\BaiZeControl.exe'
    if (Test-Path $ctrlAlt) { $ctrlOut = $ctrlAlt }
}
if (Test-Path $ctrlOut) {
    $ctrlDst = Join-Path $ROOT '手动安装\BaiZeControl.exe'
    Copy-Item $ctrlOut $ctrlDst -Force
    OK '已同步 BaiZeControl.exe'
}
$cabScript = Join-Path $ROOT 'driver-wdm\make_attestation_cab.ps1'
if (Test-Path $cabScript) {
    try {
        & $cabScript -SkipInfVerif 2>&1 | Select-String -Pattern '\[OK\]|\[失败\]|cab =' | ForEach-Object { Info ([string]$_) }
        if ($LASTEXITCODE -eq 0) { OK '已重建 attestation CAB' } else { Warn ('attestation CAB 重建返回 ' + $LASTEXITCODE) }
    } catch { Warn ('attestation CAB 重建失败: ' + $_.Exception.Message) }
}

if ($WithInstaller) {
    Step '附加 · 重编客户安装器 (Inno Setup)'
    $iscc = Find-InnoSetup
    if ($iscc -and (Test-Path $iscc)) {
        Push-Location (Join-Path $ROOT 'driver-wdm')
        try {
            & $iscc setup.iss 2>&1 | Select-String -Pattern 'Successful|Error|错误' | ForEach-Object { Info ([string]$_) }
            $rc = $LASTEXITCODE
        } finally {
            Pop-Location
        }
        if ($rc -eq 0) { OK '安装器已重编' } else { Bad ("ISCC 退出码 {0}" -f $rc); exit 1 }
    } else {
        Warn '找不到 Inno Setup (ISCC.exe)；可设置环境变量 INNO_ISCC 指向 ISCC.exe'
    }
}

$ver = (Select-String -Path $inf -Pattern '^DriverVer' | Select-Object -First 1).Line
Write-Host ''
Write-Host ('=' * 70) -ForegroundColor Green
Write-Host '  完成' -ForegroundColor Green
Write-Host ('=' * 70) -ForegroundColor Green
Write-Host ("  新 .sys : {0} 字节   SHA256 {1}" -f (Get-Item $sys).Length, $hash) -ForegroundColor White
Write-Host ("  {0}" -f $ver) -ForegroundColor White
exit 0