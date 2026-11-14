# Build script: locates MSVC + Windows SDK via vswhere and builds vedit.exe (CLI) and VEditStudio.exe (GUI).
# Usage:  powershell -ExecutionPolicy Bypass -File build.ps1 [-Debug]
param([switch]$Debug)
$ErrorActionPreference = "Stop"
$root = $PSScriptRoot
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { $vs = & $vswhere -latest -products * -property installationPath }
$msvcVer = (Get-ChildItem "$vs\VC\Tools\MSVC" | Sort-Object Name -Descending | Select-Object -First 1).Name
$msvc = "$vs\VC\Tools\MSVC\$msvcVer"
$kits = "${env:ProgramFiles(x86)}\Windows Kits\10"
$sdk = (Get-ChildItem "$kits\Include" | Where-Object { Test-Path "$($_.FullName)\um\windows.h" } | Sort-Object Name -Descending | Select-Object -First 1).Name
$clDir = @("$msvc\bin\Hostx64\x64", "$msvc\bin\Hostx86\x64") | Where-Object { Test-Path "$_\cl.exe" } | Select-Object -First 1
if (-not $clDir) { throw "x64 cl.exe not found under $msvc" }
$env:PATH = "$clDir;$msvc\bin\Hostx86\x86;$kits\bin\$sdk\x64;$env:PATH"
$env:INCLUDE = "$msvc\include;$kits\Include\$sdk\ucrt;$kits\Include\$sdk\um;$kits\Include\$sdk\shared;$kits\Include\$sdk\winrt"
$env:LIB = "$msvc\lib\x64;$kits\Lib\$sdk\ucrt\x64;$kits\Lib\$sdk\um\x64"

$out = "$root\bin"; $obj = "$root\build"
New-Item -ItemType Directory -Force $out, $obj | Out-Null
$common = @("/nologo","/std:c++20","/EHsc","/utf-8","/W3","/DUNICODE","/D_UNICODE","/DNOMINMAX","/DWIN32_LEAN_AND_MEAN","/D_CRT_SECURE_NO_WARNINGS","/I$root\src","/I$root\third_party\onnxruntime","/Fo$obj\\","/MP")
if ($Debug) { $common += @("/Od","/Zi","/MTd") } else { $common += @("/O2","/Oi","/GL","/MT","/DNDEBUG") }
$core = @("src\json.cpp","src\project.cpp","src\media.cpp","src\compositor.cpp","src\audio.cpp","src\export.cpp","src\util.cpp","src\schema.cpp","src\subtitles.cpp","src\tracker.cpp","src\stabilize.cpp","src\transcode.cpp","src\beats.cpp","src\audiofx.cpp","src\matting.cpp","src\planar.cpp","src\i18n.cpp")
$libs = @("mfplat.lib","mfreadwrite.lib","mfuuid.lib","ole32.lib","windowscodecs.lib","gdi32.lib","user32.lib","shell32.lib","winmm.lib","comdlg32.lib","shlwapi.lib","propsys.lib","uxtheme.lib","dwmapi.lib","comctl32.lib","oleaut32.lib","psapi.lib","urlmon.lib","wininet.lib")
$lflags = @("/link","/INCREMENTAL:NO") ; if (-not $Debug) { $lflags += @("/LTCG","/OPT:REF","/OPT:ICF") }

Push-Location $root
try {
  Write-Host "== vedit.exe (CLI)"
  & cl @common @core "src\cli.cpp" "/Fe$out\vedit.exe" @lflags @libs "/SUBSYSTEM:CONSOLE"
  if ($LASTEXITCODE -ne 0) { throw "CLI build failed" }
  Write-Host "== VEditStudio.exe (GUI)"
  & rc /nologo /fo "$obj\app.res" "src\app.rc"
  if ($LASTEXITCODE -ne 0) { throw "rc failed" }
  & cl @common @core "src\gui.cpp" "/Fe$out\VEditStudio.exe" @lflags @libs "$obj\app.res" "/SUBSYSTEM:WINDOWS"
  if ($LASTEXITCODE -ne 0) { throw "GUI build failed" }
  Write-Host "OK -> $out"
} finally { Pop-Location }
