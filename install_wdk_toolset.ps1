$ErrorActionPreference = 'Stop'

# P2-22: use vswhere.exe to locate Visual Studio and verify WDK 10.0.26100.0
# before creating any platform toolset directory.
$wdkVersion = '10.0.26100.0'
$wdkRoot = 'C:\Program Files (x86)\Windows Kits\10'
$wdkProps = Join-Path $wdkRoot "build\$wdkVersion\WindowsDriver.KernelMode.props"
if (-not (Test-Path $wdkProps)) {
    throw "WDK $wdkVersion not found at expected path: $wdkProps"
}

$vsInstall = $null
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
if (Test-Path $vswhere) {
    $vsInstall = (& $vswhere -latest -products * -property installationPath 2>$null | Select-Object -First 1)
    if ($vsInstall) { $vsInstall = $vsInstall.Trim() }
}
if (-not $vsInstall -or -not (Test-Path $vsInstall)) {
    foreach ($ed in @('Community', 'Professional', 'Enterprise', 'BuildTools', 'Preview')) {
        $cand = "C:\Program Files\Microsoft Visual Studio\18\$ed"
        if (Test-Path $cand) { $vsInstall = $cand; break }
    }
}
if (-not $vsInstall -or -not (Test-Path $vsInstall)) {
    throw "Visual Studio installation not found (checked vswhere.exe and VS 18 paths)."
}

$vcMsbuild = Join-Path $vsInstall 'MSBuild\Microsoft\VC'
$vToolsetVer = Get-ChildItem $vcMsbuild -Directory -Filter 'v*' -ErrorAction SilentlyContinue |
               Sort-Object Name -Descending | Select-Object -First 1
if (-not $vToolsetVer) {
    throw "VC MSBuild toolset root (v180/v170...) not found under $vcMsbuild"
}

$toolsetDir = Join-Path $vToolsetVer.FullName 'Platforms\x64\PlatformToolsets\WindowsKernelModeDriver10.0'

Write-Output "Verified Visual Studio: $vsInstall ($($vToolsetVer.Name))"
Write-Output "Verified WDK $wdkVersion`: $wdkProps"
Write-Output "Installing WDK kernel-mode driver toolset:"
Write-Output "  $toolsetDir"

New-Item -ItemType Directory -Force -Path $toolsetDir | Out-Null

$props = @'
<!--
*******************************************************************************
Toolset.props - WindowsKernelModeDriver10.0

Local registration of the WDK kernel-mode driver toolset for VS 18 / v180.
Points MSBuild at the installed WDK 10.0.26100 build tools.

Import order is important: the MSVC toolset props (which provide the compiler
path and the ClCompile/Link metadata defaults) are imported first, then the
correct SDK/WDK paths and versions are re-asserted, and only then are the WDK
props imported so that version-sensitive checks (MatchingWdkPresent,
_NT_TARGET_VERSION, etc.) see the real target platform version.
*******************************************************************************
-->
<Project xmlns="http://schemas.microsoft.com/developer/msbuild/2003">
  <PropertyGroup>
    <!--
      The SDK registry key Microsoft SDKs\Windows\v10.0@InstallationFolder is
      missing on this machine, so the MSVC SDK resolution would otherwise pick
      a bogus path.  Pin the SDK root and target version up front so
      Microsoft.Cpp.WindowsSDK.props computes the correct KM/UM/CRT include
      and library paths.
    -->
    <WindowsSdkDir_10>C:\Program Files (x86)\Windows Kits\10\</WindowsSdkDir_10>
    <WindowsSdkDir>C:\Program Files (x86)\Windows Kits\10\</WindowsSdkDir>
    <WindowsTargetPlatformVersion>10.0.26100.0</WindowsTargetPlatformVersion>
    <TargetPlatformVersion>10.0.26100.0</TargetPlatformVersion>

    <WDKContentRoot>$(WindowsSdkDir)</WDKContentRoot>
    <WDKVersion>10.0.26100.0</WDKVersion>
    <WDKBuildFolder>$(WDKVersion)</WDKBuildFolder>
    <IsKernelModeToolset>true</IsKernelModeToolset>

    <!--
      VS18 compatibility: the MSVC SDK probes are incompatible with WDK 26100
      under VS18 (MSB8036).  The SDK IS installed, so tell the probes it is.
    -->
    <WindowsSDKInstalled>true</WindowsSDKInstalled>
    <WindowsSDK_UAP_Support>true</WindowsSDK_UAP_Support>
    <WindowsSDK_Desktop_Support>true</WindowsSDK_Desktop_Support>
  </PropertyGroup>

  <!-- MSVC toolset: VCToolsInstallDir (compiler path) + Cl/Link metadata defaults. -->
  <Import Project="$(VCTargetsPath)\Microsoft.Cpp.MSVC.Toolset.x64.props" />

  <!-- Re-assert paths/version that the MSVC imports may have reset. -->
  <PropertyGroup>
    <WindowsSdkDir>C:\Program Files (x86)\Windows Kits\10\</WindowsSdkDir>
    <WDKContentRoot>$(WindowsSdkDir)</WDKContentRoot>
    <WindowsTargetPlatformVersion>10.0.26100.0</WindowsTargetPlatformVersion>
    <TargetPlatformVersion>10.0.26100.0</TargetPlatformVersion>
  </PropertyGroup>

  <!--
    The SDK's DesignTime props that normally define these KIT_*/KM_* paths are
    not loaded on this machine (the UAP.props probe fails), so define them
    directly from the verified SDK layout.
  -->
  <PropertyGroup>
    <CRT_IncludePath>$(WindowsSdkDir)Include\$(TargetPlatformVersion)\ucrt</CRT_IncludePath>
    <KIT_SHARED_IncludePath>$(WindowsSdkDir)Include\$(TargetPlatformVersion)\shared</KIT_SHARED_IncludePath>
    <KM_IncludePath>$(WindowsSdkDir)Include\$(TargetPlatformVersion)\km</KM_IncludePath>
    <UM_IncludePath>$(WindowsSdkDir)Include\$(TargetPlatformVersion)\um</UM_IncludePath>
    <KIT_SHARED_INC_PATH_WDK>$(WindowsSdkDir)Include\wdf\kmdf\1.31</KIT_SHARED_INC_PATH_WDK>
    <DDK_INC_PATH>$(WindowsSdkDir)Include\$(TargetPlatformVersion)\km\</DDK_INC_PATH>

    <CRT_LibraryPath>$(WindowsSdkDir)Lib\$(TargetPlatformVersion)\ucrt\x64</CRT_LibraryPath>
    <KIT_LibraryPath>$(WindowsSdkDir)Lib\$(TargetPlatformVersion)\um\x64</KIT_LibraryPath>
    <KM_LibraryPath>$(WindowsSdkDir)Lib\$(TargetPlatformVersion)\km\x64</KM_LibraryPath>
    <DDK_LIB_PATH>$(WindowsSdkDir)Lib\$(TargetPlatformVersion)\km\x64\</DDK_LIB_PATH>
    <SDK_LibraryPath_DDKPlatform>$(WindowsSdkDir)Lib\$(TargetPlatformVersion)\km\x64\</SDK_LibraryPath_DDKPlatform>

    <KMDF_LIB_PATH>$(WindowsSdkDir)Lib\wdf\kmdf\x64\</KMDF_LIB_PATH>
    <KMDF_VER_PATH>1.31</KMDF_VER_PATH>

    <!--
      KMDF version used for headers and WdfDriverEntry.lib.  KMDF is
      forward-compatible: a driver built with version N runs on any runtime
      >= N.  Windows 10 1903+ and Windows 11 ship KMDF 1.31, so building with
      1.31 maximizes compatibility (1.35 would only run on Win11 24H2+).
    -->
    <KMDF_VERSION_MAJOR>1</KMDF_VERSION_MAJOR>
    <KMDF_VERSION_MINOR>31</KMDF_VERSION_MINOR>

    <!-- Used by WindowsDriver.KernelMode.props for the driver LibraryPath. -->
    <DDK_LibraryPath_DDKPlatform>$(WindowsSdkDir)Lib\$(TargetPlatformVersion)\km\x64\</DDK_LibraryPath_DDKPlatform>
  </PropertyGroup>

  <!--
    VS18 / ucrt compatibility: without this, <stdio.h> (included by ntstrsafe.h)
    force-inlines _vsnwprintf into __stdio_common_vswprintf, which the kernel
    CRT libs do not provide.  Defining _NO_CRT_STDIO_INLINE keeps _vsnwprintf an
    external call resolved by libcntpr.lib.
  -->
  <ItemDefinitionGroup>
    <ClCompile>
      <PreprocessorDefinitions>_NO_CRT_STDIO_INLINE;%(PreprocessorDefinitions)</PreprocessorDefinitions>
    </ClCompile>
  </ItemDefinitionGroup>

  <Import Project="$(WDKContentRoot)build\$(WDKBuildFolder)\WindowsDriver.Default.props" />
  <Import Project="$(WDKContentRoot)build\$(WDKBuildFolder)\WindowsDriver.Common.props" />
  <Import Project="$(WDKContentRoot)build\$(WDKBuildFolder)\WindowsDriver.KernelMode.Default.props" />
  <Import Project="$(WDKContentRoot)build\$(WDKBuildFolder)\WindowsDriver.KernelMode.props" />

  <!--
    Inf item metadata defaults (StampInf CopyOutput etc.) are defined in the
    LateEvaluation props, which the WDK toolset normally imports.  They must be
    imported before the project body so they apply to the <Inf> items.
  -->
  <Import Project="$(WDKContentRoot)build\$(WDKBuildFolder)\WindowsDriver.LateEvaluation.props" />
  <Import Project="$(WDKContentRoot)build\$(WDKBuildFolder)\WindowsDriver.KernelMode.LateEvaluation.props" />

  <!-- Belt-and-suspenders: the SDK and WDK are present (verified). -->
  <PropertyGroup>
    <MatchingSdkPresent>true</MatchingSdkPresent>
    <MatchingWdkPresent>true</MatchingWdkPresent>
    <!-- Ensure the MSVC CRT headers (vcruntime.h etc.) are reachable. -->
    <IncludePath>$(IncludePath);$(VCToolsInstallDir)include</IncludePath>
  </PropertyGroup>
</Project>
'@

$targets = @'
<!--
*******************************************************************************
Toolset.targets - WindowsKernelModeDriver10.0

Mirrors the native v145 toolset (imports the standard C++ build targets that
define "Build"), then imports the WDK driver targets.
*******************************************************************************
-->
<Project xmlns="http://schemas.microsoft.com/developer/msbuild/2003">
  <Import Project="$(VCTargetsPath)\Microsoft.CppCommon.targets" />
  <Import Project="$(VCTargetsPath)\Microsoft.Cpp.WindowsSDK.targets" />
  <Import Project="$(WDKContentRoot)build\$(WDKBuildFolder)\WindowsDriver.Common.targets" />
</Project>
'@

[System.IO.File]::WriteAllText("$toolsetDir\Toolset.props", $props, (New-Object System.Text.UTF8Encoding($true)))
[System.IO.File]::WriteAllText("$toolsetDir\Toolset.targets", $targets, (New-Object System.Text.UTF8Encoding($true)))

Write-Output "Toolset installed successfully."
