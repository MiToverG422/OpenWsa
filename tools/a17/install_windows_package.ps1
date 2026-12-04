#Requires -RunAsAdministrator
[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $PackageDirectory,
    [switch] $UpdateRuntime,
    [switch] $HostOnly,
    [ValidateSet('system.vhdx','vendor.vhdx','boot.vhdx','userdata.vhdx','metadata.vhdx','Tools/kernel','Tools/openwsa-initrd.img')]
    [string[]] $RuntimeFiles,
    [ValidatePattern('^profile-[0-9]{2}$')] [string] $TestProfile
)
$ErrorActionPreference = 'Stop'
$id = 'OpenWsa.AndroidSubsystem.A17'
function Get-SharedFileHash([string] $path) {
    $stream = [IO.File]::Open($path, 'Open', 'Read', [IO.FileShare]::ReadWrite)
    try { return (Get-FileHash -InputStream $stream -Algorithm SHA256 -ErrorAction Stop).Hash }
    finally { $stream.Dispose() }
}
function Assert-PreparedDisk([string] $path) {
    $stream = [IO.File]::Open($path, 'Open', 'Read', [IO.FileShare]::ReadWrite)
    try {
        $header = [byte[]]::new(8)
        if ($stream.Length -lt 1MB -or $stream.Read($header, 0, 8) -ne 8 -or
            [Text.Encoding]::ASCII.GetString($header) -cne 'vhdxfile') {
            throw "Expected a prepared VHDX disk at $path"
        }
    } finally { $stream.Dispose() }
}
$source = (Resolve-Path -LiteralPath $PackageDirectory).Path
$dest = Join-Path $env:ProgramFiles 'OpenWsa-A17-Native'
[xml]$xml = Get-Content -LiteralPath (Join-Path $source 'AppxManifest.xml') -Raw
if ($xml.Package.Identity.Name -ne $id -or $xml.Package.Identity.Publisher -ne 'CN=OpenWsa') { throw 'Expected the A17 test package' }
foreach ($name in 'boot.vhdx','system.vhdx','vendor.vhdx','misc.vhdx','userdata.vhdx','metadata.vhdx','Tools/kernel','Tools/openwsa-initrd.img','Tools/openwsa-embedded-gsi','WsaService/WsaServiceA17.exe','WsaClient/WsaClientA17.exe') {
    if (!(Test-Path -LiteralPath (Join-Path $source $name) -PathType Leaf)) { throw "Incomplete package: $name" }
}
if ((Get-Item -LiteralPath $source).Attributes -band [IO.FileAttributes]::ReparsePoint) { throw 'Unexpected reparse point at the input package root' }
if (Get-ChildItem -LiteralPath $source -Recurse -Force -Attributes ReparsePoint -ErrorAction Stop) { throw 'Unexpected reparse point in the input package' }
if ($UpdateRuntime -or $HostOnly -or $RuntimeFiles -or $TestProfile) {
    $registered = Get-AppxPackage -Name $id
    if (!$registered -or $registered.InstallLocation -ne $dest) { throw 'Expected the registered A17 development package' }
    if (Get-Process -Name WsaClientA17,OpenWsaDeviceHostA17 -ErrorAction SilentlyContinue) { throw 'Shut down A17 before updating its runtime' }
    $svc = Get-Service -Name WsaServiceA17 -ErrorAction Stop
    if ($svc.Status -ne 'Stopped') { Stop-Service -Name WsaServiceA17 -ErrorAction Stop }
    if ($TestProfile) {
        $cache = Join-Path $env:LOCALAPPDATA "Packages/$($registered.PackageFamilyName)/LocalCache/Profiles/$TestProfile"
        foreach ($name in 'userdata.vhdx','metadata.vhdx') {
            Assert-PreparedDisk (Join-Path $cache $name)
        }
        $profile = Join-Path $dest "Profiles/$TestProfile"
        New-Item -ItemType Directory -Path $profile -Force | Out-Null
        foreach ($name in 'boot.vhdx','misc.vhdx') {
            $disk = Join-Path $profile $name
            if (!(Test-Path -LiteralPath $disk)) {
                $temp = $disk + '.' + [guid]::NewGuid().ToString('N')
                Copy-Item -LiteralPath (Join-Path $source $name) -Destination $temp -ErrorAction Stop
                [IO.File]::Move($temp, $disk)
            }
        }
    }
    $names = @('WsaClient/WsaClientA17.exe','WsaClient/OpenWsaDeviceHostA17.exe','WsaService/WsaServiceA17.exe','WsaProxy/WsaProxy.dll')
    if ($RuntimeFiles) {
        $names += $RuntimeFiles
    } elseif (!$HostOnly) {
        $names += 'Tools/openwsa-initrd.img','Tools/kernel','boot.vhdx','system.vhdx','vendor.vhdx','userdata.vhdx','metadata.vhdx'
    }
    # HCS can retain a read-only VHDX handle after its VM stops. Publish a new immutable
    # disk and switch a 64-character selector after all host components have succeeded.
    $systemHash = $null
    if ('system.vhdx' -in $names) {
        $names = $names | Where-Object { $_ -ne 'system.vhdx' }
        $inputImage = Join-Path $source 'system.vhdx'
        $systemHash = (Get-SharedFileHash $inputImage).ToLowerInvariant()
        $image = Join-Path $dest "system-$systemHash.vhdx"
        if (!(Test-Path -LiteralPath $image)) {
            $candidate = Get-ChildItem -LiteralPath $dest -File -Filter 'system.vhdx.*' |
                Where-Object { $_.Name -match '^system\.vhdx\.[0-9a-f]{32}$' -and
                    $_.Length -eq (Get-Item -LiteralPath $inputImage).Length -and (Get-SharedFileHash $_.FullName) -eq $systemHash } |
                Select-Object -First 1
            if ($candidate) {
                [IO.File]::Move($candidate.FullName, $image)
            } else {
                $copy = Join-Path $dest ('system.vhdx.' + [guid]::NewGuid().ToString('N'))
                Copy-Item -LiteralPath $inputImage -Destination $copy -ErrorAction Stop
                if ((Get-SharedFileHash $copy) -ne $systemHash) { throw 'Copied system disk hash mismatch' }
                [IO.File]::Move($copy, $image)
            }
        } elseif ((Get-SharedFileHash $image) -ne $systemHash) {
            throw 'Existing immutable system disk hash mismatch'
        }
    }
    # Preflight all selected files before replacing any installed component.
    $changed = foreach ($name in $names) {
        $sourceHash = Get-SharedFileHash (Join-Path $source $name)
        $targetHash = Get-SharedFileHash (Join-Path $dest $name)
        if ($sourceHash -ne $targetHash) { $name }
    }
    $updated = [Collections.Generic.List[string]]::new()
    $newSelectors = [Collections.Generic.List[string]]::new()
    $backup = Join-Path $env:ProgramFiles ('OpenWsa-A17-backup-' + [guid]::NewGuid().ToString('N'))
    try {
        foreach ($name in $changed) {
            $inputFile = Join-Path $source $name
            $target = Join-Path $dest $name
            $saved = Join-Path $backup $name
            New-Item -ItemType Directory -Path ([IO.Path]::GetDirectoryName($saved)) -Force | Out-Null
            $new = $target + '.' + [guid]::NewGuid().ToString('N')
            Copy-Item -LiteralPath $inputFile -Destination $new -ErrorAction Stop
            [IO.File]::Replace($new, $target, $saved)
            $updated.Add($name)
        }
        $selectors = [ordered]@{'Tools/active-system.sha256' = $systemHash; 'Tools/active-test-profile' = $TestProfile}
        foreach ($name in $selectors.Keys) {
            $value = $selectors[$name]
            if (!$value) { continue }
            $target = Join-Path $dest $name
            $exists = Test-Path -LiteralPath $target
            if ($exists -and [IO.File]::ReadAllText($target) -ceq $value) { continue }
            $next = $target + '.' + [guid]::NewGuid().ToString('N')
            [IO.File]::WriteAllText($next, $value, [Text.Encoding]::ASCII)
            if ($exists) {
                $saved = Join-Path $backup $name
                New-Item -ItemType Directory -Path ([IO.Path]::GetDirectoryName($saved)) -Force | Out-Null
                [IO.File]::Replace($next, $target, $saved)
                $updated.Add($name)
            } else {
                [IO.File]::Move($next, $target)
                $newSelectors.Add($name)
            }
        }
    } catch {
        foreach ($name in $newSelectors) { [IO.File]::Delete((Join-Path $dest $name)) }
        $updated.Reverse()
        foreach ($name in $updated) {
            $saved = Join-Path $backup $name
            [IO.File]::Replace($saved, (Join-Path $dest $name), ($saved + '.failed'))
        }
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
