# Guest side of the restart test (restart.py): restarts Windows again and again
# while a program is using more memory than there is. mode.txt says whether WRam
# is installed ("wram") or not ("plain", for comparison).
$ErrorActionPreference = 'Continue'
$base = 'C:\wram'
$cycles = 10

function Say([string]$text) {
    foreach ($line in $text -split "`r?`n") {
        try {
            $port = New-Object System.IO.Ports.SerialPort 'COM1', 115200
            $port.WriteTimeout = 5000
            $port.Open(); $port.Write("$line`n"); $port.Close()
        } catch { }
    }
}
function Show-Drivers {
    Add-Type -Namespace W -Name Drv -MemberDefinition @'
[DllImport("psapi.dll", SetLastError = true)] public static extern bool EnumDeviceDrivers([Out] long[] a, int size, out int needed);
[DllImport("psapi.dll", CharSet = CharSet.Unicode)] public static extern int GetDeviceDriverBaseNameW(long a, System.Text.StringBuilder s, int n);
'@
    $list = New-Object long[] 1024
    $need = 0
    if (-not [W.Drv]::EnumDeviceDrivers($list, 8192, [ref]$need)) { return }
    $all = foreach ($a in $list[0..([math]::Min(1023, $need / 8 - 1))]) {
        $s = New-Object Text.StringBuilder 260
        [void][W.Drv]::GetDeviceDriverBaseNameW($a, $s, 260)
        '{0}={1:x}' -f $s, $a
    }
    Say "drivers: $($all -join ' ')"
}

if (-not (Test-Path "$base\count.txt")) {
    New-Item -ItemType Directory -Force $base | Out-Null
    Copy-Item "$PSScriptRoot\*" $base -Recurse -Force
    Get-ChildItem $base -Recurse -File | ForEach-Object { $_.IsReadOnly = $false }
    Set-ItemProperty HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Run WRamTest "powershell -ExecutionPolicy Bypass -File $base\guest.ps1"
    powercfg /change standby-timeout-ac 0; powercfg /change monitor-timeout-ac 0
    powercfg /hibernate off
    bcdedit /set testsigning on | Out-Null
    foreach ($store in 'Root', 'TrustedPublisher') { certutil -f -addstore $store "$base\wram-test.cer" | Out-Null }
    Set-Content "$base\count.txt" 0
    Say 'GUEST prepared'
    shutdown.exe /r /f /t 3
    exit
}

$mode = (Get-Content "$base\mode.txt").Trim()
$n = [int](Get-Content "$base\count.txt")
Say "GUEST up, mode $mode, $n restarts done"
$crash = Get-WinEvent -FilterHashtable @{ LogName = 'System'; ProviderName = 'Microsoft-Windows-WER-SystemErrorReporting' } -ErrorAction SilentlyContinue
if ($crash) { Say "GUEST CRASHED: $($crash[0].Message)"; wevtutil cl System }

if ($mode -eq 'wram') {
    if (-not (Test-Path 'C:\Program Files\WRam\wramctl.exe')) {
        & "$base\wramctl.exe" install --disk 3072 --limit 1024 2>&1 | ForEach-Object { Say "$_" }
    }
    for ($i = 0; $i -lt 60; $i++) {
        $s = (& "$base\wramctl.exe" status 2>&1 | Out-String)
        if ($s -match 'Volume\{') { break }
        Start-Sleep 1
    }
    if ($s -notmatch 'Volume\{') { Say $s; Say 'GUEST FAILED: WRam swap is not up'; exit }
}
if ($n -ge $cycles) { Say 'GUEST DONE'; shutdown.exe /s /f /t 3; exit }

Show-Drivers
$out = "$base\swap.txt"
Start-Process "$base\wramtest.exe" "swap $([int]((Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory / 1MB) + 1024) 600" -WindowStyle Hidden -RedirectStandardOutput $out
for ($i = 0; $i -lt 180 -and -not (Select-String 'swap: filled' $out -Quiet); $i++) { Start-Sleep 1 }
Start-Sleep 5
if ($mode -eq 'wram') { (& "$base\wramctl.exe" status 2>&1) | Select-String 'Holding|overflow|Pagefile' | ForEach-Object { Say "$_" } }
Set-Content "$base\count.txt" ($n + 1)
Say "GUEST restarting, number $($n + 1)"
shutdown.exe /r /f /t 0
