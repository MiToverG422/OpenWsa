[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $BuildDirectory,
    [Parameter(Mandatory)] [string] $ReferencePackage,
    [Parameter(Mandatory)] [string] $OutputDirectory,
    [string] $GuestDirectory,
    [switch] $SkipBuild
)
$ErrorActionPreference = 'Stop'
$build = [IO.Path]::GetFullPath($BuildDirectory)
$base = (Resolve-Path -LiteralPath $ReferencePackage).Path
$out = [IO.Path]::GetFullPath($OutputDirectory)
$id = 'OpenWsa.AndroidSubsystem.A17'
function Assert-Identity([string] $directory, [string] $expected) {
    [xml]$xml = Get-Content -LiteralPath (Join-Path $directory 'AppxManifest.xml') -Raw
    if ($xml.Package.Identity.Name -ne $expected) { throw "Unexpected package identity in $directory" }
}
Assert-Identity $base 'OpenWsa.AndroidSubsystem'
foreach ($source in @($base, $build, $GuestDirectory)) {
    if (!$source) { continue }
    $src = [IO.Path]::GetFullPath($source).TrimEnd('\') + '\'
    $dst = $out.TrimEnd('\') + '\'
    if ($dst.StartsWith($src, 'OrdinalIgnoreCase') -or $src.StartsWith($dst, 'OrdinalIgnoreCase')) {
        throw 'Use a dedicated output directory, separate from all inputs.'
    }
}
if ((Test-Path -LiteralPath $out) -and (Get-ChildItem -LiteralPath $out -Force)) { Assert-Identity $out $id }
if (!$SkipBuild) {
    & python (Join-Path $PSScriptRoot 'prepare_windows_package.py') $build
    if ($LASTEXITCODE) { throw 'A17 profile generation failed' }
    $assetDir = Join-Path $build 'src/App/Assets'
    New-Item -ItemType Directory -Path (Join-Path $assetDir 'Fonts') -Force | Out-Null
    Copy-Item -LiteralPath (Join-Path $base 'Assets/app.ico') -Destination (Join-Path $assetDir 'AppIcon.ico')
    Copy-Item -LiteralPath (Join-Path $base 'Assets/Fonts/WSAIcons.ttf') -Destination (Join-Path $assetDir 'Fonts/WSAIcons.ttf')
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio/Installer/vswhere.exe'
    $msbuild = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -find 'MSBuild/Current/Bin/amd64/MSBuild.exe' | Select-Object -First 1
    if (!$msbuild) { throw 'Visual Studio C++ x64 build tools are required' }
    foreach ($project in 'App','Service','Client','DeviceHost','Recovery','MediaProxy') {
        $proj = Get-ChildItem -LiteralPath (Join-Path $build "src/$project") -Filter *.vcxproj
        & $msbuild $proj.FullName /restore /p:Configuration=Release /p:Platform=x64 /p:CL_MPCount=3 /m:1 /v:m
        if ($LASTEXITCODE) { throw "$project build failed" }
    }
    & (Join-Path $build 'src/Proxy/build_proxy.ps1')
}
Assert-Identity $build $id
New-Item -ItemType Directory -Path $out -Force | Out-Null
function Copy-ToPackage([string] $from, [string] $relative) {
    $dest = Join-Path $out $relative
    New-Item -ItemType Directory -Path ([IO.Path]::GetDirectoryName($dest)) -Force | Out-Null
    Copy-Item -LiteralPath $from -Destination $dest -Force
}
Copy-ToPackage (Join-Path $build 'AppxManifest.xml') 'AppxManifest.xml'
foreach ($pair in @(
    @('Client/OpenWsaClient.exe','WsaClient/WsaClientA17.exe'),
    @('DeviceHost/OpenWsaDeviceHost.exe','WsaClient/OpenWsaDeviceHostA17.exe'),
    @('Service/OpenWsaService.exe','WsaService/WsaServiceA17.exe'),
    @('Recovery/OpenWsaRecovery.exe','OpenWsaRecoveryA17.exe'),
    @('MediaProxy/OpenWsaMediaProxy.exe','WsaClient/OpenWsaMediaProxy.exe'),
    @('Proxy/OpenWsaProxy.dll','WsaProxy/WsaProxy.dll')
)) {
    $project,$file = $pair[0].Split('/')
    Copy-ToPackage (Join-Path $build "src/$project/bin/x64/Release/$file") $pair[1]
}
function Copy-Tree([string]$from, [string]$to, [string[]]$omit=@()) {
    $dir = (Resolve-Path -LiteralPath $from).Path
    foreach ($f in Get-ChildItem -LiteralPath $dir -File -Recurse) {
        if ($f.Extension -in $omit) { continue }
        $name = $f.FullName.Substring($dir.Length + 1)
        Copy-ToPackage $f.FullName (Join-Path $to $name)
    }
}
Copy-Tree (Join-Path $build 'src/App/bin/x64/Release') 'OpenWsaSettings' @('.pdb','.exp','.lib','.iobj','.ipdb','.ilk')
foreach ($dir in 'Assets','Images','Licenses','Tools/platform-tools') { Copy-Tree (Join-Path $base $dir) $dir }
foreach ($file in 'dxil.dll','libEGL.dll','libGLESv2.dll','vulkan-1.dll','gfxstream_backend.dll') {
    Copy-ToPackage (Join-Path $base $file) $file
}
# The unpackaged release stores its logos in scale-qualified files. The A17 manifest can
# load these base-scale images directly without reusing the A15 package resource index.
foreach ($logo in 'AppList','LargeTile','MedTile','SmallTile','SplashScreen','StoreLogo','WideTile') {
    Copy-ToPackage (Join-Path $base "Images/$logo.scale-100.png") "Images/$logo.png"
}
if ($GuestDirectory) {
    $guest = (Resolve-Path -LiteralPath $GuestDirectory).Path
    foreach ($name in 'boot.vhdx','vendor.vhdx','system.vhdx','userdata.vhdx','metadata.vhdx','misc.vhdx','Tools/kernel','Tools/openwsa-initrd.img','Tools/openwsa-embedded-gsi') {
        if (!(Test-Path -LiteralPath (Join-Path $guest $name) -PathType Leaf)) { throw "Missing native runtime file $name" }
    }
    foreach ($file in Get-ChildItem -LiteralPath $guest -Filter '*.vhdx' -File) { Copy-ToPackage $file.FullName $file.Name }
    Copy-Tree (Join-Path $guest 'Tools') 'Tools'
}
Write-Host "A17 package staging directory: $out"
