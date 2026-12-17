param(
    [string]$PublicAdapter = "Ethernet 3",
    [int]$TimeoutSec = 60
)

Write-Host "Waiting for Redmi A5 HakiOS USB Ethernet (RNDIS VID_0525&PID_A4A2)..."
$rndis = $null
for ($i = 0; $i -lt $TimeoutSec; $i++) {
    $rndis = Get-NetAdapter -IncludeHidden -ErrorAction SilentlyContinue | Where-Object {
        $_.InterfaceDescription -match "Remote NDIS|RNDIS|Redmi A5 USB Ethernet" -and $_.Status -ne "Not Present"
    } | Select-Object -First 1
    if ($rndis) { break }
    Start-Sleep -Seconds 1
}

if (-not $rndis) {
    Write-Host "ERROR: Remote NDIS adapter did not appear within $TimeoutSec seconds."
    Get-PnpDevice -PresentOnly | Where-Object { $_.InstanceId -match "VID_0525|RNDIS" } | Format-Table Status, Class, FriendlyName, InstanceId -AutoSize
    exit 1
}

Write-Host "Found RNDIS adapter: '$($rndis.Name)' ($($rndis.InterfaceDescription)) Status=$($rndis.Status)"

# Enable Windows Internet Connection Sharing (ICS) via HNetCfg.HNetShare COM API
$m = New-Object -ComObject HNetCfg.HNetShare
$pub = $null
$priv = $null
foreach ($c in $m.EnumEveryConnection) {
    $props = $m.NetConnectionProps($c)
    if ($props.Name -eq $PublicAdapter) { $pub = $c }
    if ($props.Name -eq $rndis.Name) { $priv = $c }
}

if (-not $pub -or -not $priv) {
    Write-Host "ERROR: Could not locate HNetShare connections (pub=$($pub -ne $null), priv=$($priv -ne $null))."
    exit 1
}

$pubCfg = $m.INetSharingConfigurationForINetConnection($pub)
$privCfg = $m.INetSharingConfigurationForINetConnection($priv)
if ($pubCfg.SharingEnabled) { $pubCfg.DisableSharing() }
if ($privCfg.SharingEnabled) { $privCfg.DisableSharing() }
$pubCfg.EnableSharing(0)  # ICSSHARINGTYPE_PUBLIC
$privCfg.EnableSharing(1) # ICSSHARINGTYPE_PRIVATE
Write-Host "ICS enabled: '$PublicAdapter' -> '$($rndis.Name)' (DHCP/NAT 192.168.137.1 active!)"
Get-NetIPAddress -InterfaceAlias $rndis.Name -AddressFamily IPv4 -ErrorAction SilentlyContinue | Format-Table InterfaceAlias, IPAddress, PrefixLength -AutoSize
