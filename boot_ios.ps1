param(
    [int]$Secs = 1800,
    [int]$Cpus = 7,
    [string]$Extra = ""
)
$adb = "C:\adb\adb.exe"
$flag = "HAKIOS_BOOT_ONCE:cpus=$Cpus`:secs=$Secs"
if ($Extra) { $flag += ":extra=$Extra" }
Write-Host "Arming Redmi A5 (serenity) for iOS 16.5 ($Cpus CPUs, ${Secs}s, 125Hz Novatek touch)..."
Write-Host "  Return to Android anytime: hold 5 fingers for 1.5s, hold VolDown 4s, or reboot."
$cmd = "echo '$flag' > /dev/pmsg0; sync; reboot"
$cmd | & $adb shell su
