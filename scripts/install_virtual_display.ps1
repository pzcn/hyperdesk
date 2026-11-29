<#
.SYNOPSIS
Check or install open-source Virtual-Display-Driver (MttVDD) for OpenSuperScreen standalone SuperScreen.
No UU Remote required when MttVDD is installed and its companion pipe service is running.
#>

$ErrorActionPreference = "Stop"

Write-Host "=== OpenSuperScreen Virtual Display Check ===" -ForegroundColor Cyan

if (Test-Path "\\.\pipe\MTTVirtualDisplayPipe") {
    Write-Host "[OK] MttVDD named pipe (\\.\pipe\MTTVirtualDisplayPipe) is running." -ForegroundColor Green
    Write-Host "     OpenSuperScreen can now hot-plug 3024x1890 @ 120Hz virtual monitors automatically!"
    exit 0
}

Write-Host "[Info] \\.\pipe\MTTVirtualDisplayPipe is not active." -ForegroundColor Yellow

$vddDevices = pnputil /enum-devices /class Display | Select-String -Pattern "MttVDD|Virtual Display Driver|IddSample"
if ($vddDevices) {
    Write-Host "[Info] A Virtual Display Driver device was found in Device Manager, but the MttVDD pipe app/service is not running." -ForegroundColor Yellow
} else {
    Write-Host "[Info] MttVDD driver is not installed yet."
    Write-Host "       Without MttVDD (when physical monitor is on), OpenSuperScreen still works via native monitor + GPU scaling."
    Write-Host "       To support true 16:10 (3024x1890 @ 120Hz) virtual monitors or headless/monitor-off streaming:"
}

Write-Host ""
Write-Host "Install steps (open-source signed Virtual-Display-Driver / MttVDD):"
Write-Host "  1. Download latest release from: https://github.com/VirtualDrivers/Virtual-Display-Driver/releases"
Write-Host "     Or install via winget (Administrator PowerShell):"
Write-Host "       winget install VirtualDrivers.VirtualDisplayDriver"
Write-Host "  2. Launch the Virtual Display Driver companion / service so \\.\pipe\MTTVirtualDisplayPipe is active."
Write-Host "  3. Restart OpenSuperScreen Host (oss_gui.exe / oss.exe) with SuperScreen enabled."
