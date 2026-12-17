<#
.SYNOPSIS
  Native Windows host helper for poplar USB CDC-NCM Ethernet (ue0) and live
  XNU kernel console log over UDP port 5140.

.EXAMPLE
  .\tools\poplar-usbnet.ps1
  .\tools\poplar-usbnet.ps1 -Out logs\xnu-usb.txt
#>
param(
    [string]$Out = '',
    [int]$Port = 5140,
    [string]$HostIp = '192.168.7.1',
    [string]$PhoneIp = '192.168.7.2',
    [string]$Mac = '02-00-5E-77-EE-01'
)
$ErrorActionPreference = 'Stop'

$RepoRoot = Split-Path -Parent $PSScriptRoot
if ($Out) {
    if (-not [System.IO.Path]::IsPathRooted($Out)) {
        $Out = [System.IO.Path]::GetFullPath((Join-Path $RepoRoot $Out))
    } else {
        $Out = [System.IO.Path]::GetFullPath($Out)
    }
    $dir = Split-Path -Parent $Out
    if ($dir) { [System.IO.Directory]::CreateDirectory($dir) | Out-Null }
}

Write-Host "Waiting for poplar USB CDC-NCM adapter (MAC $Mac)..."
$adapter = $null
while (-not $adapter) {
    $adapter = Get-NetAdapter -ErrorAction SilentlyContinue | Where-Object {
        $_.MacAddress -eq $Mac -or $_.InterfaceDescription -like '*Poplar iOS*'
    } | Select-Object -First 1
    if (-not $adapter) { Start-Sleep -Milliseconds 500 }
}

Write-Host ("Found adapter: {0} ({1}, status={2}, MAC={3})" -f $adapter.Name, $adapter.InterfaceDescription, $adapter.Status, $adapter.MacAddress)

$existing = Get-NetIPAddress -InterfaceIndex $adapter.ifIndex -AddressFamily IPv4 -ErrorAction SilentlyContinue |
    Where-Object { $_.IPAddress -eq $HostIp }

if (-not $existing) {
    Write-Host "Assigning static IP $HostIp/24 to '$($adapter.Name)'..."
    $isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
        [Security.Principal.WindowsBuiltInRole]::Administrator
    )
    if (-not $isAdmin) {
        Write-Warning "Not running as Administrator. Re-run in an elevated PowerShell once so Windows assigns $HostIp/24 (Windows remembers it across reboots), or set $HostIp/24 manually on '$($adapter.Name)'."
    } else {
        Get-NetIPAddress -InterfaceIndex $adapter.ifIndex -AddressFamily IPv4 -ErrorAction SilentlyContinue |
            Remove-NetIPAddress -Confirm:$false -ErrorAction SilentlyContinue
        New-NetIPAddress -InterfaceIndex $adapter.ifIndex -IPAddress $HostIp -PrefixLength 24 | Out-Null
        Set-NetIPInterface -InterfaceIndex $adapter.ifIndex -Dhcp Disabled -ErrorAction SilentlyContinue
        Write-Host "Configured $HostIp/24 on '$($adapter.Name)'."
    }
} else {
    Write-Host "Adapter already has $HostIp/24."
}

$pingOk = Test-Connection -ComputerName $PhoneIp -Count 1 -Quiet -ErrorAction SilentlyContinue
Write-Host ("Link check {0} -> {1}: {2}" -f $HostIp, $PhoneIp, ($(if ($pingOk) { 'reachable' } else { 'no reply yet (still listening)' })))
Write-Host ("Listening for live XNU console on UDP port {0}{1} (Ctrl+C to stop)..." -f $Port, ($(if ($Out) { " -> $Out" } else { '' })))

$udp = New-Object System.Net.Sockets.UdpClient($Port)
$udp.Client.ReceiveTimeout = 500
$ep = New-Object System.Net.IPEndPoint([System.Net.IPAddress]::Any, 0)
$utf8 = [System.Text.Encoding]::UTF8

try {
    while ($true) {
        try {
            $bytes = $udp.Receive([ref]$ep)
            if ($bytes -and $bytes.Length -gt 0) {
                $text = $utf8.GetString($bytes)
                [Console]::Write($text)
                if ($Out) {
                    [System.IO.File]::AppendAllText($Out, $text, $utf8)
                }
            }
        } catch [System.Net.Sockets.SocketException] {
            if ($_.Exception.SocketErrorCode -ne [System.Net.Sockets.SocketError]::TimedOut) {
                throw
            }
        }
    }
} finally {
    $udp.Close()
}
