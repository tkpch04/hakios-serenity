param(
    [int]$Secs = 0,
    [int]$Cpus = 7,
    [string]$Extra = ""
)
$adb = "C:\adb\adb.exe"
$flag = "HAKIOS_BOOT_ONCE:cpus=$($Cpus):secs=$($Secs)"
if ($Extra) { $flag += ":extra=$($Extra)" }

Write-Host "Arming one-shot HakiOS (Mali-G57 + Battery + Buttons + Brightness + RTC + Haptics) boot: $flag"
$cmd = "echo `"$flag`" > /dev/pmsg0`nsync`nexit`n"
$cmd | & $adb shell su
& $adb reboot
Write-Host "Rebooting into iOS 16.5 (hold 5 fingers for 1.5s anytime to return to Android)..."
