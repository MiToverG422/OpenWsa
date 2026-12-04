#!/usr/bin/env python3
"""
OpenWsa v2.3.0 Final Release Matrix Builder (Signed + Multi-Language + GitHub)
Repository: https://github.com/Chanyouhi/OpenWsa (Apache-2.0)

Builds:
  1. OpenWSA-v2.3.0-Stock-x64.zip            (No-GMS + Stock Boot)
  2. OpenWSA-v2.3.0-GMS-x64.zip              (Minimal GMS + Stock Boot)
  3. OpenWSA-v2.3.0-Magisk-x64.zip           (No-GMS + Magisk v31.1 Boot)
  4. OpenWSA-v2.3.0-GMS-Magisk-x64.zip       (Minimal GMS + Magisk v31.1 Boot)
  5. OpenWSA-v2.3.0-Boot-Tools-x64.zip       (Standalone stock_boot.img + magisk_patched_boot.img + VHDX + kernel)
  6. OpenWSA-v2.3.0-Addon-MinimalGMS-x64.zip (Recovery-flashable Minimal GMS addon)
  7. OpenWSA-v2.3.0-Addon-RemoveGMS-x64.zip  (Recovery-flashable No-GMS restore addon)
  + SHA256SUMS.txt + RELEASE_MANIFEST.md
"""
import hashlib
import os
import shutil
import time
import zipfile
from pathlib import Path

VERSION = "v2.3.0"
REPO_URL = "https://github.com/Chanyouhi/OpenWsa"
CERT_THUMBPRINT = "BA9CDD33F937F4DC41C05C72512557AAD21499E6"

OUT_DIR = Path(r"F:\OpenWSA_Release_v2.3.0")
WSA_BASE = Path(r"D:\WSABuilds\WSA")
NOGMS_DIR = Path(r"F:\OpenWSA_NoGMS_v2.3.0_20261129\runtime")
BOOT_DIR = Path(r"F:\OpenWsaBuild\boot")
GMS_PKG_DIR = Path(r"F:\OpenWsaBuild\gms_packages")

SKIP_SUFFIXES = {".pdb", ".tmp", ".bak"}
SKIP_RELPATHS = {
    # build_combo_zip generates these entries for every release archive.
    "install.ps1",
    "readme.md",
    "run-install.cmd",
    "tools/sync.log",
}
OVERRIDE_KEYS = {"boot.vhdx", "system.vhdx", "product.vhdx", "system_ext.vhdx", "vendor.vhdx"}
REQUIRED_DATA_DISKS = {"metadata.vhdx", "userdata.vhdx"}

INSTALL_PS1 = r'''#Requires -RunAsAdministrator
<#
.SYNOPSIS
    OpenWsa v2.3.0 One-Click Installer (Certificate Trust + MSIX Registration)
    GitHub: https://github.com/Chanyouhi/OpenWsa
#>
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $MyInvocation.MyCommand.Path

Write-Host "=====================================================" -ForegroundColor Cyan
Write-Host "  OpenWsa v2.3.0 Installer (Apache-2.0)" -ForegroundColor Cyan
Write-Host "  https://github.com/Chanyouhi/OpenWsa" -ForegroundColor Cyan
Write-Host "=====================================================" -ForegroundColor Cyan

# 1. Trust CN=OpenWsa code-signing certificate
$cer = Join-Path $root "OpenWsa.cer"
if (Test-Path $cer) {
    Write-Host "[1/4] Installing OpenWsa.cer into LocalMachine\Root & TrustedPeople..."
    Import-Certificate -FilePath $cer -CertStoreLocation "Cert:\LocalMachine\Root" | Out-Null
    Import-Certificate -FilePath $cer -CertStoreLocation "Cert:\LocalMachine\TrustedPeople" | Out-Null
    Write-Host "      Certificate trusted successfully." -ForegroundColor Green
} else {
    Write-Warning "OpenWsa.cer not found; skipping certificate import."
}

# 2. Clean any stale per-user HKCU COM ProxyStub overrides from older/moved installs & enable sideloading
Write-Host "[2/4] Cleaning stale COM overrides & ensuring Windows registration policy..."
foreach ($k in @(
    "HKCU:\Software\Classes\CLSID\{76913B52-F9EB-4FAE-8DE7-24C20BDCF37B}",
    "HKCU:\Software\Classes\Interface\{02754A08-9A4F-48DA-8209-51238D00278A}",
    "HKCU:\Software\Classes\Interface\{04A4E322-4148-44AF-9053-A7BEDD09178C}",
    "HKCU:\Software\Classes\Interface\{3C80B0C2-966E-4AC8-BA88-793970E0650B}",
    "HKCU:\Software\Classes\Interface\{6A0E8133-9C70-4193-821F-A6FF231D5665}",
    "HKCU:\Software\Classes\Interface\{A2FD4EB6-587F-4646-A548-E245BDDF6FEB}",
    "HKCU:\Software\Classes\Interface\{BC35C837-7915-45DE-AC1B-7A743AAD7188}",
    "HKCU:\Software\Classes\Interface\{D5873B8F-2048-4877-83A2-473DBA08ABD2}",
    "HKCU:\Software\Classes\Interface\{E080792C-6458-49A4-AA35-D77EE2C6B1C9}"
)) {
    if (Test-Path $k) { Remove-Item $k -Recurse -Force -ErrorAction SilentlyContinue }
}
$unlockKey = "HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\AppModelUnlock"
if (-not (Test-Path $unlockKey)) { New-Item -Path $unlockKey -Force | Out-Null }
Set-ItemProperty -Path $unlockKey -Name "AllowAllTrustedApps" -Type DWord -Value 1
Set-ItemProperty -Path $unlockKey -Name "AllowDevelopmentWithoutDevLicense" -Type DWord -Value 1

# 3. Register MSIX package from extracted folder & seed LocalCache VHDX files if missing
$manifest = Join-Path $root "AppxManifest.xml"
if (-not (Test-Path -LiteralPath $manifest -PathType Leaf)) {
    throw "AppxManifest.xml not found in $root"
}
Write-Host "[3/4] Registering OpenWsa package & seeding LocalCache..."
Add-AppxPackage -Register $manifest -ForceApplicationShutdown
$pkg = Get-AppxPackage -Name "OpenWsa.AndroidSubsystem" -ErrorAction Stop
if (-not $pkg.PackageFamilyName) {
    throw "Could not find the registered OpenWsa package for the current user."
}
$localCache = Join-Path $env:LOCALAPPDATA "Packages\$($pkg.PackageFamilyName)\LocalCache"
New-Item -ItemType Directory -Force -Path $localCache,(Join-Path $localCache "SharedTemp") | Out-Null
foreach ($disk in @("metadata.vhdx", "userdata.vhdx")) {
    $dstDisk = Join-Path $localCache $disk
    if (Test-Path -LiteralPath $dstDisk -PathType Leaf) { continue }

    $srcDisk = Join-Path $root $disk
    if (-not (Test-Path -LiteralPath $srcDisk -PathType Leaf)) {
        throw "Missing OpenWsa data disk image: $srcDisk. Extract the complete release archive before installing."
    }

    # Publish the disk only after the copy finishes. A same-directory move preserves an existing target.
    $tempDisk = Join-Path $localCache (".$disk." + [guid]::NewGuid().ToString("N") + ".tmp")
    try {
        [System.IO.File]::Copy($srcDisk, $tempDisk)
        try {
            [System.IO.File]::Move($tempDisk, $dstDisk)
        } catch [System.IO.IOException] {
            if (Test-Path -LiteralPath $dstDisk -PathType Leaf) { continue }
            throw
        }
        Write-Host "      Seeded $disk -> LocalCache" -ForegroundColor Cyan
    } finally {
        if ([System.IO.File]::Exists($tempDisk)) { [System.IO.File]::Delete($tempDisk) }
    }
}
Write-Host "      Package registered successfully." -ForegroundColor Green

# 4. Launch OpenWsa Settings + auto-start Android Settings on first install so all Android apps & icons sync automatically!
Write-Host "[4/4] Launching OpenWsa Settings & initializing Android subsystem..."
Start-Process -FilePath "explorer.exe" -ArgumentList "wsa-settings:"
Start-Sleep -Seconds 1
Start-Process -FilePath "explorer.exe" -ArgumentList "wsa://com.android.settings"
Write-Host ""
Write-Host "Done! OpenWsa v2.3.0 is installed. Star us on GitHub: https://github.com/Chanyouhi/OpenWsa" -ForegroundColor Green
'''

RUN_INSTALL_CMD = '''@echo off
title OpenWsa v2.3.0 Installer
net session >nul 2>&1
if %errorlevel% neq 0 (
    powershell -NoProfile -Command "Start-Process -FilePath '%~f0' -Verb RunAs"
    exit /b
)
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0Install.ps1"
pause
'''


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            chunk = f.read(4 * 1024 * 1024)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest().upper()


def collect_base_files():
    entries = []
    for root, dirs, files in os.walk(WSA_BASE):
        dirs.sort()
        files.sort()
        for fn in files:
            full = Path(root) / fn
            rel = full.relative_to(WSA_BASE).as_posix()
            rel_low = rel.lower()
            if full.suffix.lower() in SKIP_SUFFIXES:
                continue
            if rel_low in SKIP_RELPATHS:
                continue
            if rel_low in OVERRIDE_KEYS:
                continue
            entries.append((full, rel))
    missing_disks = REQUIRED_DATA_DISKS.difference(rel.lower() for _, rel in entries)
    if missing_disks:
        raise FileNotFoundError(f"Missing required data disk images in {WSA_BASE}: {', '.join(sorted(missing_disks))}")
    return entries


def make_variant_readme(variant_desc: str, bootloader_unlocked_note: bool) -> str:
    bl_en = (
        "Pre-patched with Magisk v31.1 — keep Bootloader UNLOCKED (do NOT re-lock)."
        if bootloader_unlocked_note
        else "Stock boot.vhdx — works with locked or unlocked Bootloader."
    )
    bl_zh = (
        "已预刷 Magisk v31.1 — 请保持 Bootloader 解锁状态（切勿重新上锁）。"
        if bootloader_unlocked_note
        else "原版 boot.vhdx — 兼容上锁或解锁 Bootloader。"
    )
    return f"""# OpenWsa {VERSION} — {variant_desc}

**GitHub**: {REPO_URL}  
**License**: Apache-2.0  
**Code Signing**: `CN=OpenWsa` (RSA-4096 / SHA-256 + DigiCert RFC3161 Timestamp, Thumbprint `{CERT_THUMBPRINT}`)

---

## English Quick Start

- **Android Base**: Android 15 QPR2 (API 35 / BP1A) `x86_64` + Intel Houdini (`arm64-v8a` / `armeabi-v7a`) · Linux 6.6 LTS
- **Bootloader Note**: {bl_en}
- **Installation**:
  1. Extract the entire `OpenWSA` folder to a permanent location (e.g. `D:\\OpenWSA`).
  2. Double-click **`Run-Install.cmd`** (runs `Install.ps1` as Administrator to trust `OpenWsa.cer` and register `AppxManifest.xml`).
  3. Open **OpenWsa** from Start Menu (auto-follows Windows UI language across 8 languages: `en-US`, `zh-CN`, `zh-TW`, `ja-JP`, `ko-KR`, `de-DE`, `fr-FR`, `es-ES`).

### Key Features
- **Zero-Rebuild Silky-Smooth Live Window Resize** (monitor-ceiling SwapChain + DComp `SetClip` + native Android Freeform live reflow)
- **True Multi-GPU Selection**: High Performance (dGPU) / Power Saving (iGPU) / Specific GPU with zero-copy WDDM NT Handle D3D11 <-> ANGLE <-> Vulkan
- **Real VM Lifecycle**: OnDemand / PartiallyRunning (HCS Pause 0% CPU) / Continuous
- **Multi-Language Host UI (8 Languages + Follow Windows)** & automatic first-boot Android locale sync
- **Built-in Pixel-style Bootloader / AOSP Recovery / fastbootd** (`OpenWsaRecovery.exe`) with 1-click Rollback
- **Windows Native Bridges**: Desktop Widget (App Box / Floating Orb), VirtioFS Shared Folder (`/sdcard/Windows`), Windows Hello Biometrics, SMTC Media, Audio & Airplane Mode sync, Native Windows TSF IME

---

## 简体中文快速上手

- **系统底座**：Android 15 QPR2 (API 35 / BP1A) `x86_64` + Intel Houdini (`arm64-v8a` / `armeabi-v7a`) · Linux 6.6 LTS
- **Bootloader 说明**：{bl_zh}
- **安装步骤**：
  1. 将整个 `OpenWSA` 目录解压到固定路径（如 `D:\\OpenWSA`，安装后请勿随意移动）。
  2. 双击运行 **`Run-Install.cmd`**（自动以管理员身份导入 `OpenWsa.cer` 信任证书并注册 `AppxManifest.xml`）。
  3. 从开始菜单打开 **OpenWsa**（默认自动跟随 Windows 系统语言，支持 8 国语言自由切换）。

---

## 繁體中文 / 日本語 / 한국어

- **繁體中文**：解壓縮至固定資料夾後，雙擊 **`Run-Install.cmd`** 即可自動信任簽章憑證並安裝 OpenWsa（支援繁體中文與 8 國語言切換）。
- **日本語**：任意の固定フォルダーに展開後、**`Run-Install.cmd`** を実行すると証明書インポートとパッケージ登録が自動完了します（日本語含む 8 言語対応）。
- **한국어**：고정 폴더에 압축 해제 후 **`Run-Install.cmd`** 를 실행하면 인증서 신뢰 등록과 설치가 자동으로 완료됩니다(한국어 포함 8개 언어 지원).

---

Like OpenWsa? Star us or contribute on GitHub: {REPO_URL}
"""


def build_combo_zip(
    zip_name: str,
    variant_desc: str,
    boot_vhdx: Path,
    system_vhdx: Path,
    product_vhdx: Path,
    system_ext_vhdx: Path,
    vendor_vhdx: Path,
    base_files: list,
    bootloader_unlocked_note: bool,
):
    out_path = OUT_DIR / zip_name
    t0 = time.time()
    print(f"[PACK] Building {zip_name} ({variant_desc}) ...", flush=True)

    readme_md = make_variant_readme(variant_desc, bootloader_unlocked_note)

    with zipfile.ZipFile(out_path, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=1) as zf:
        zf.writestr("OpenWSA/README.md", readme_md.encode("utf-8"))
        zf.writestr("OpenWSA/Install.ps1", INSTALL_PS1.encode("utf-8-sig"))
        zf.writestr("OpenWSA/Run-Install.cmd", RUN_INSTALL_CMD.encode("ascii"))
        for src, rel in base_files:
            zf.write(src, arcname=f"OpenWSA/{rel}")
        zf.write(boot_vhdx, arcname="OpenWSA/boot.vhdx")
        zf.write(system_vhdx, arcname="OpenWSA/system.vhdx")
        zf.write(product_vhdx, arcname="OpenWSA/product.vhdx")
        zf.write(system_ext_vhdx, arcname="OpenWSA/system_ext.vhdx")
        zf.write(vendor_vhdx, arcname="OpenWSA/vendor.vhdx")

    dt = time.time() - t0
    mb = out_path.stat().st_size / (1024 * 1024)
    print(f"  -> Done {zip_name}: {mb:.1f} MB in {dt:.1f}s", flush=True)
    return out_path


def build_boot_tools_zip():
    out_path = OUT_DIR / f"OpenWSA-{VERSION}-Boot-Tools-x64.zip"
    print(f"[PACK] Building {out_path.name} ...", flush=True)
    files = [
        (BOOT_DIR / "stock_boot.img", "stock_boot.img"),
        (BOOT_DIR / "magisk_v31.1_patched_boot.img", "magisk_v31.1_patched_boot.img"),
        (BOOT_DIR / "boot.stock.vhdx", "boot.stock.vhdx"),
        (BOOT_DIR / "boot.magisk.vhdx", "boot.magisk.vhdx"),
        (WSA_BASE / "Tools" / "kernel", "kernel"),
    ]
    hashes_lines = [f"{sha256_file(src)}  {arc}" for src, arc in files]

    readme = (
        f"OpenWsa {VERSION} Standalone Boot & Magisk Tools Package\n"
        f"GitHub: {REPO_URL}\n"
        f"=======================================================\n"
        f"Contents:\n"
        f"  - stock_boot.img                  : Stock Android 15 boot image (ANDROID! v3, 64 MiB) for custom Magisk/KernelSU patching\n"
        f"  - magisk_v31.1_patched_boot.img   : Pre-patched Magisk v31.1 boot image (verified magiskd active on A15 QPR2)\n"
        f"  - boot.stock.vhdx                 : Stock VHDX partition image (1-click restore)\n"
        f"  - boot.magisk.vhdx                : Pre-flashed Magisk VHDX partition image\n"
        f"  - kernel                          : Matching Linux 6.6 LTS kernel binary\n"
        f"\n"
        f"How to flash via OpenWsaRecovery / fastboot:\n"
        f"  1. Enter Bootloader / fastbootd: OpenWsaRecovery.exe --mode fastbootd (or adb reboot fastboot)\n"
        f"  2. Ensure Bootloader is UNLOCKED.\n"
        f"  3. Flash via GUI ('Flash boot.img') OR CLI:\n"
        f"       fastboot -s tcp:127.0.0.1:5554 flash boot magisk_v31.1_patched_boot.img\n"
        f"       fastboot -s tcp:127.0.0.1:5554 reboot\n"
        f"  4. Restore stock boot anytime:\n"
        f"       fastboot -s tcp:127.0.0.1:5554 flash boot stock_boot.img\n"
        f"\n"
        f"WARNING: Never re-lock the Bootloader while a Magisk-patched boot image is flashed!\n"
    )

    with zipfile.ZipFile(out_path, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
        zf.writestr("README_BOOT.txt", readme.encode("utf-8"))
        zf.writestr("BOOT_SHA256SUMS.txt", ("\n".join(hashes_lines) + "\n").encode("utf-8"))
        for src, arc in files:
            zf.write(src, arcname=arc)

    mb = out_path.stat().st_size / (1024 * 1024)
    print(f"  -> Done {out_path.name}: {mb:.1f} MB", flush=True)
    return out_path


def main():
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    base_files = collect_base_files()
    print(f"Collected {len(base_files)} shared runtime files from {WSA_BASE}", flush=True)

    stock_boot = BOOT_DIR / "boot.stock.vhdx"
    magisk_boot = BOOT_DIR / "boot.magisk.vhdx"

    nogms_sys  = NOGMS_DIR / "system.vhdx"
    nogms_prod = NOGMS_DIR / "product.vhdx"
    nogms_sext = NOGMS_DIR / "system_ext.vhdx"
    nogms_vend = NOGMS_DIR / "vendor.vhdx"

    gms_sys  = WSA_BASE / "system.vhdx"
    gms_prod = WSA_BASE / "product.vhdx"
    gms_sext = WSA_BASE / "system_ext.vhdx"
    gms_vend = WSA_BASE / "vendor.vhdx"

    artifacts = []
    # 4 Full Combinations (all signed, multi-language, device=OpenWsa, smooth resize, fixed VirtioFS)
    artifacts.append((
        build_combo_zip(f"OpenWSA-{VERSION}-Stock-x64.zip", "No-GMS + Stock Boot", stock_boot, nogms_sys, nogms_prod, nogms_sext, nogms_vend, base_files, False),
        "无 GMS + 无 Magisk（最纯净原版 · 已签名 · 8 国语言）",
    ))
    artifacts.append((
        build_combo_zip(f"OpenWSA-{VERSION}-GMS-x64.zip", "Minimal GMS + Stock Boot", stock_boot, gms_sys, gms_prod, gms_sext, gms_vend, base_files, False),
        "极简 GMS + 无 Magisk（Play 商店/服务/GSF · 已签名 · 8 国语言）",
    ))
    artifacts.append((
        build_combo_zip(f"OpenWSA-{VERSION}-Magisk-x64.zip", "No-GMS + Magisk v31.1", magisk_boot, nogms_sys, nogms_prod, nogms_sext, nogms_vend, base_files, True),
        "无 GMS + 预刷 Magisk v31.1（已签名 · 8 国语言）",
    ))
    artifacts.append((
        build_combo_zip(f"OpenWSA-{VERSION}-GMS-Magisk-x64.zip", "Minimal GMS + Magisk v31.1", magisk_boot, gms_sys, gms_prod, gms_sext, gms_vend, base_files, True),
        "极简 GMS + 预刷 Magisk v31.1（全功能玩机版 · 已签名 · 8 国语言）",
    ))

    # Standalone Boot Tools Package
    artifacts.append((
        build_boot_tools_zip(),
        "独立 Boot 套装（原版 stock_boot.img + Magisk 修补版 + VHDX + kernel）",
    ))

    # Copy both Recovery-flashable GMS Addon packages
    gms_addon_dst = OUT_DIR / f"OpenWSA-{VERSION}-Addon-MinimalGMS-x64.zip"
    nogms_addon_dst = OUT_DIR / f"OpenWSA-{VERSION}-Addon-RemoveGMS-x64.zip"
    shutil.copy2(GMS_PKG_DIR / "OpenWSA-MinimalGMS-A15-BP1A-x86_64.zip", gms_addon_dst)
    shutil.copy2(GMS_PKG_DIR / "OpenWSA-RemoveGMS-A15-BP1A-x86_64.zip", nogms_addon_dst)
    artifacts.append((gms_addon_dst, "Recovery 独立刷机包：一键加装极简 GMS"))
    artifacts.append((nogms_addon_dst, "Recovery 独立刷机包：一键卸回纯净无 GMS"))

    # Copy public OpenWsa.cer alongside releases for convenience
    shutil.copy2(WSA_BASE / "OpenWsa.cer", OUT_DIR / "OpenWsa.cer")

    # Compute SHA-256 sums + verify zip central directories
    print("\n[VERIFY] Computing SHA-256 checksums & writing manifest...", flush=True)
    sha_lines = []
    md_rows = []
    total_bytes = 0
    for path, desc in artifacts:
        sz = path.stat().st_size
        total_bytes += sz
        with zipfile.ZipFile(path, "r") as zf:
            names = zf.namelist()
            if not names:
                raise RuntimeError(f"Empty zip: {path}")
        digest = sha256_file(path)
        sha_lines.append(f"{digest}  {path.name}")
        md_rows.append(f"| `{path.name}` | {sz / (1024*1024):.1f} MB | {desc} | `{digest[:16]}...` |")
        print(f"  OK {path.name} ({sz / (1024*1024):.1f} MB, {len(names)} files) SHA256={digest[:16]}...", flush=True)

    (OUT_DIR / "SHA256SUMS.txt").write_text("\n".join(sha_lines) + "\n", encoding="utf-8")

    manifest_md = (
        f"# OpenWsa {VERSION} Final Release Matrix\n\n"
        f"- **GitHub Repository**: {REPO_URL} (`Apache-2.0`)\n"
        f"- **Android Base**: Android 15 QPR2 (API 35 / BP1A) `x86_64` + Intel Houdini (`arm64-v8a`, `armeabi-v7a`) · Device Name: `OpenWsa`\n"
        f"- **Kernel**: Linux 6.6 LTS (`SHA-256: 5F7A625B5D72FF79E7595D9EE069D939AAE321EF611FD0CB21BF68B76526B48A`)\n"
        f"- **Code Signing**: `CN=OpenWsa` (RSA-4096 / SHA-256 + DigiCert RFC3161 Timestamp · Thumbprint `{CERT_THUMBPRINT}`)\n"
        f"- **Multi-Language UI**: 8 languages (`zh-CN`, `zh-TW`, `en-US`, `ja-JP`, `ko-KR`, `de-DE`, `fr-FR`, `es-ES`) + Follow Windows\n"
        f"- **Total Size (All 7 Packages)**: {total_bytes / (1024*1024*1024):.2f} GB\n\n"
        f"## Package Matrix\n\n"
        f"| Package | Size | Description | SHA-256 (prefix) |\n"
        f"| :--- | ---: | :--- | :--- |\n"
        + "\n".join(md_rows)
        + "\n\nFull SHA-256 checksums are in `SHA256SUMS.txt`. See `SOURCE_INVENTORY.md` for complete source code statistics.\n"
    )
    (OUT_DIR / "RELEASE_MANIFEST.md").write_text(manifest_md, encoding="utf-8")
    print(f"\n=== ALL 7 FINAL SIGNED RELEASE PACKAGES READY ({total_bytes / (1024*1024*1024):.2f} GB total) ===", flush=True)


if __name__ == "__main__":
    main()
