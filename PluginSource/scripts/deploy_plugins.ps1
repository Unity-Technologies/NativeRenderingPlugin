param([string]$Configuration = "Release", [string]$TargetDir = "", [string]$SdkDir = "", [string]$FfmpegDir = "")
$ErrorActionPreference = 'Stop'
$source = Split-Path $PSScriptRoot
if (!$TargetDir) { $TargetDir = Join-Path (Split-Path $source) 'UnityProject\Assets\Plugins\x86_64' }
if (!$SdkDir) { $SdkDir = $env:INSTA360_SDK_DIR }
if (!$SdkDir) { $SdkDir = Join-Path $source 'third_party\CameraSDK' }
if (!$FfmpegDir) { $FfmpegDir = $env:FFMPEG_DIR }
if (!$FfmpegDir) { $FfmpegDir = Join-Path $source 'third_party\ffmpeg' }
$files = @((Join-Path $source "build\x64\$Configuration\RenderingPlugin.dll"), (Join-Path $SdkDir 'bin\CameraSDK.dll'))
foreach ($file in $files) {
    if (!(Test-Path -LiteralPath $file -PathType Leaf)) { throw "Missing required DLL: $file" }
}
$jsons = Join-Path $SdkDir 'bin\jsons'
if (!(Test-Path -LiteralPath $jsons -PathType Container)) { throw "Missing SDK directory: $jsons" }
foreach ($component in 'avcodec','avutil','swscale','swresample','avformat') {
    $matchesFound = @(Get-ChildItem -LiteralPath (Join-Path $FfmpegDir 'bin') -Filter "$component-*.dll" -File)
    if (!$matchesFound) { throw "Missing $component-*.dll in $FfmpegDir\bin" }
    $files += $matchesFound.FullName
}
New-Item -ItemType Directory -Force -Path $TargetDir | Out-Null
Copy-Item -LiteralPath $files -Destination $TargetDir -Force
Copy-Item -LiteralPath $jsons -Destination $TargetDir -Recurse -Force
