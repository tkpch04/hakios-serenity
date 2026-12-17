$adb = "C:\adb\adb.exe"
$stock = "C:\Users\Timothy Kenneth\.gemini\antigravity\brain\0e89ea3b-c4f7-49f9-b808-ee2505fdfd68\scratch\redmi_a5_backup\boot_b_stock.img"
if (-not (Test-Path $stock)) { throw "Stock backup not found: $stock" }
& $adb push $stock /data/local/tmp/boot_b_stock.img
& $adb shell "su -c 'blockdev --setrw /dev/block/by-name/boot_b && dd if=/data/local/tmp/boot_b_stock.img of=/dev/block/by-name/boot_b bs=1M conv=fsync && sync && rm -f /data/local/tmp/boot_b_stock.img'"
Write-Host "Restored stock boot_b cleanly. Rebooting..."
& $adb reboot
