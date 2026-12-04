#Requires -RunAsAdministrator
[CmdletBinding()]
param([Parameter(Mandatory)] [string] $PackageDirectory, [switch] $UpdateRuntime, [switch] $HostOnly)
$ErrorActionPreference = 'Stop'
$id = 'OpenWsa.AndroidSubsystem.A17'
$source = (Resolve-Path -LiteralPath $PackageDirectory).Path
$dest = Join-Path $env:ProgramFiles 'OpenWsa-A17-Native'
[xml]$xml = Get-Content -LiteralPath (Join-Path $source 'AppxManifest.xml') -Raw
if ($xml.Package.Identity.Name -ne $id -or $xml.Package.Identity.Publisher -ne 'CN=OpenWsa') { throw 'Expected the A17 test package' }
foreach ($name in 'boot.vhdx','system.vhdx','vendor.vhdx','misc.vhdx','userdata.vhdx','metadata.vhdx','Tools/kernel','Tools/openwsa-initrd.img','Tools/openwsa-embedded-gsi','WsaService/WsaServiceA17.exe','WsaClient/WsaClientA17.exe') {
    if (!(Test-Path -LiteralPath (Join-Path $source $name) -PathType Leaf)) { throw "Incomplete package: $name" }
}
if ((Get-Item -LiteralPath $source).Attributes -band [IO.FileAttributes]::ReparsePoint) { throw 'Unexpected reparse point at the input package root' }
if (Get-ChildItem -LiteralPath $source -Recurse -Force -Attributes ReparsePoint -ErrorAction Stop) { throw 'Unexpected reparse point in the input package' }
if ($UpdateRuntime -or $HostOnly) {
    $registered = Get-AppxPackage -Name $id
    if (!$registered -or $registered.InstallLocation -ne $dest) { throw 'Expected the registered A17 development package' }
    if (Get-Process -Name WsaClientA17,OpenWsaDeviceHostA17 -ErrorAction SilentlyContinue) { throw 'Shut down A17 before updating its runtime' }
    $svc = Get-Service -Name WsaServiceA17 -ErrorAction Stop
    if ($svc.Status -ne 'Stopped') { Stop-Service -Name WsaServiceA17 -ErrorAction Stop }
    $names = @('WsaClient/WsaClientA17.exe','WsaClient/OpenWsaDeviceHostA17.exe','WsaService/WsaServiceA17.exe','WsaProxy/WsaProxy.dll')
    if (!$HostOnly) {
        $names += 'Tools/openwsa-initrd.img','Tools/kernel','boot.vhdx','system.vhdx','vendor.vhdx','userdata.vhdx','metadata.vhdx'
    }
    $updated = [Collections.Generic.List[string]]::new()
    $backup = Join-Path $env:ProgramFiles ('OpenWsa-A17-backup-' + [guid]::NewGuid().ToString('N'))
    try {
        foreach ($name in $names) {
            $inputFile = Join-Path $source $name
            $target = Join-Path $dest $name
            if ((Get-FileHash -LiteralPath $inputFile).Hash -eq (Get-FileHash -LiteralPath $target).Hash) { continue }
            $saved = Join-Path $backup $name
            New-Item -ItemType Directory -Path ([IO.Path]::GetDirectoryName($saved)) -Force | Out-Null
            $new = $target + '.' + [guid]::NewGuid().ToString('N')
            Copy-Item -LiteralPath $inputFile -Destination $new -ErrorAction Stop
            [IO.File]::Replace($new, $target, $saved)
            $updated.Add($name)
        }
    } catch {
        foreach ($name in $updated) { [IO.File]::Replace((Join-Path $backup $name), (Join-Path $dest $name), $null) }
        throw
    }
    Write-Host "Updated $($updated.Count) runtime files. Previous files are in $backup."
    return
}
if (Get-Service -Name WsaServiceA17 -ErrorAction SilentlyContinue) { throw 'A17 is already installed. Shut down its VM and use -UpdateRuntime.' }
if (Test-Path -LiteralPath $dest) { throw "Destination already exists: $dest" }
New-Item -ItemType Directory -Path $dest | Out-Null
& robocopy.exe $source $dest /E /XJ /COPY:DAT /DCOPY:DT /MT:4 /R:2 /W:1 /NFL /NDL /NJH /NJS /NP | Out-Null
if ($LASTEXITCODE -ge 8) { throw "Failed to copy the A17 package: $LASTEXITCODE" }
Add-AppxPackage -Register (Join-Path $dest 'AppxManifest.xml') -ErrorAction Stop
$registered = Get-AppxPackage -Name $id
if (!$registered -or $registered.InstallLocation -ne $dest) { throw 'A17 package registration did not resolve to the expected install location' }
Get-Service -Name WsaServiceA17 -ErrorAction Stop | Select-Object Name,Status
