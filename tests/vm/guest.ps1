# Runs inside the disposable Windows 10 test VM, at every logon. Each phase ends
# in a restart or a shutdown; phase.txt remembers what is next.
# Everything is reported through the serial port, which run.py reads.
#
# Covers what the Server jobs cannot: a real client Windows across a restart, a
# shutdown and an uninstallation. Hibernation is not tested: WRam turns it off.
$ErrorActionPreference = 'Continue'
$base = 'C:\wram'
$phaseFile = "$base\phase.txt"

function Say([string]$text) {
    foreach ($line in $text -split "`r?`n") {
        try {
            $port = New-Object System.IO.Ports.SerialPort 'COM1', 115200
            $port.WriteTimeout = 5000
            $port.Open(); $port.Write("$line`n"); $port.Close()
        } catch { }
    }
}
function Fail([string]$why) {
    Say "VM-FAIL: $why"
    shutdown.exe /s /f /t 5
    exit 1
}
function Run([string]$title, [scriptblock]$body, [int]$expect = 0) {
    Say "=== $title"
    $global:LASTEXITCODE = 0
    & $body 2>&1 | ForEach-Object { Say "$_" }
    if ($LASTEXITCODE -ne $expect) { Fail "$title ended with exit code $LASTEXITCODE" }
}
function Next([string]$phase, [string]$how) {
    Set-Content $phaseFile $phase
    Say "--- next: $phase ($how)"
    if ($how -eq 'restart') { shutdown.exe /r /f /t 3 }
    else { shutdown.exe /s /f /t 3 }
    exit 0
}
function Wait-Swap {
    # The boot service has to bring the pagefile back by itself.
    for ($i = 0; $i -lt 40; $i++) {
        $s = (& "$base\wramctl.exe" status 2>&1 | Out-String)
        if ($s -match 'WRam disk:\s+PhysicalDrive' -and $s -match 'Volume\{') { Say "swap is up at check $($i + 1)"; return }
        Start-Sleep 1
    }
    Say $s
    Get-Service WRamSvc -ErrorAction SilentlyContinue | ForEach-Object { Say "service: $($_.Status)" }
    Fail 'swap did not come back by itself after boot'
}

# Where the drivers are in memory, so that a crash address in the next report can
# be matched to one of them.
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

# Asks Windows, not the registry that wramctl reads.
function Test-HibernationOn {
    $available = ((powercfg /a) -join "`n") -split 'not available' | Select-Object -First 1
    $available -match '(?m)^\s+Hibernate\s*$'
}

# ---- phases ------------------------------------------------------------------

$phase = if (Test-Path $phaseFile) { (Get-Content $phaseFile).Trim() } else { 'prepare' }
Say "##### phase $phase"
$ram = [int]((Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory / 1MB)

$crash = Get-WinEvent -FilterHashtable @{ LogName = 'System'; ProviderName = 'Microsoft-Windows-WER-SystemErrorReporting' } -ErrorAction SilentlyContinue
if ($crash) {
    Say 'Windows has crashed:'
    Say $crash[0].Message
    if (-not (Test-Path 'C:\Program Files\WRam')) {
        # Not ours: run.py starts over with a new installation.
        Say 'VM-UNSTABLE: Windows crashed before WRam was installed'
        shutdown.exe /s /f /t 5
        exit 1
    }
}

if ($crash) { Fail 'Windows crashed' }
if ($phase -ne 'prepare' -and (Get-WinEvent -FilterHashtable @{ LogName = 'System'; ProviderName = 'Microsoft-Windows-Kernel-Power'; Id = 41 } -ErrorAction SilentlyContinue)) {
    Fail 'Windows did not shut down cleanly'
}
Show-Drivers

switch ($phase) {
    'prepare' {
        New-Item -ItemType Directory -Force $base | Out-Null
        Copy-Item "$PSScriptRoot\*" $base -Recurse -Force
        Get-ChildItem $base -Recurse -File | ForEach-Object { $_.IsReadOnly = $false }
        $os = Get-CimInstance Win32_OperatingSystem
        Say "$($os.Caption) $($os.Version), $ram MB RAM"
        Set-ItemProperty HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Run WRamTest "powershell -ExecutionPolicy Bypass -File $base\guest.ps1"
        Run 'settings' {
            powercfg /change standby-timeout-ac 0; powercfg /change monitor-timeout-ac 0
            bcdedit /set testsigning on
            certutil -f -addstore Root "$base\wram-test.cer" | Select-Object -Last 1
            certutil -f -addstore TrustedPublisher "$base\wram-test.cer" | Select-Object -Last 1
        }
        # quick.txt: only install and uninstall.
        if (Test-Path "$base\quick.txt") { Next 'quick' 'restart' }
        Next 'compression' 'restart'
    }
    'quick' {
        if (-not (Test-HibernationOn)) { Fail 'expected hibernation to be on before installing' }
        Run 'install' { & "$base\wramctl.exe" install --disk 3072 --limit 1536 }
        if (Test-HibernationOn) { Fail 'installing did not turn hibernation off' }
        Run 'swap' { & "$base\wramtest.exe" swap ($ram + 512) 20 }
        Run 'uninstall must refuse while swap is live' { & "$base\wramctl.exe" uninstall } 3010
        Next 'uninstall' 'restart'
    }
    'compression' {
        $tries = "$base\compression-tries.txt"
        $n = if (Test-Path $tries) { [int](Get-Content $tries) } else { 0 }
        $on = (Get-MMAgent).MemoryCompression
        Say "native memory compression: $on, after $n tries"
        if ($n -and -not $on) { Next 'install' 'restart' }
        if ($n -ge 4) { Fail 'cannot turn off native memory compression' }
        Set-Content $tries ($n + 1)
        # It fails with "cannot find the file" for a while after Windows was
        # installed, and is forgotten if the restart follows at once.
        for ($i = 0; $i -lt 30; $i++) {
            $problem = $null
            try { Disable-MMAgent -MemoryCompression -ErrorAction Stop } catch { $problem = "$_" }
            if (-not $problem) { break }
            Start-Sleep 10
        }
        Say "result: $(if ($problem) { $problem } else { 'accepted' })"
        Start-Sleep 60
        Next 'compression' 'restart'
    }
    'install' {
        if ((Get-MMAgent).MemoryCompression) { Fail 'native memory compression is still on' }
        # On by default, without the setting ever having been touched.
        if (-not (Test-HibernationOn)) { Fail 'expected hibernation to be on before installing' }
        Run 'install' { & "$base\wramctl.exe" install --disk 3072 --limit 1536 }
        if (Test-HibernationOn) { Fail 'installing did not turn hibernation off' }
        Run 'swap right after installing' { & "$base\wramtest.exe" swap ($ram + 1024) 60 }
        Next 'restarted' 'restart'
    }
    'restarted' {
        Wait-Swap
        Run 'swap after a restart' { & "$base\wramtest.exe" swap ($ram + 1024) 60 }
        Next 'switched-off' 'shutdown'
    }
    'switched-off' {
        Wait-Swap
        Run 'swap after a shutdown' { & "$base\wramtest.exe" swap ($ram + 1024) 60 }
        # The way out if Windows ever fails to start with WRam installed.
        Run 'refuse the driver' { bcdedit /set testsigning off }
        Next 'without-driver' 'restart'
    }
    'without-driver' {
        $s = (& "$base\wramctl.exe" status 2>&1 | Out-String)
        Say $s
        if ($s -notmatch 'not present') { Fail 'WRam still loaded with test signing off' }
        Say 'Windows starts without WRam when test signing is off'
        Run 'allow the driver again' { bcdedit /set testsigning on }
        Next 'with-driver-again' 'restart'
    }
    'with-driver-again' {
        Wait-Swap
        Run 'uninstall must refuse while swap is live' { & "$base\wramctl.exe" uninstall } 3010
        Next 'uninstall' 'restart'
    }
    'uninstall' {
        Run 'uninstall' { & "$base\wramctl.exe" uninstall }
        Run 'status' { & "$base\wramctl.exe" status }
        if (Test-Path 'C:\wram-overflow.sys') { Fail 'the overflow file was left behind' }
        if (Get-Service WRamSvc -ErrorAction SilentlyContinue) { Fail 'the service was left behind' }
        if (Get-PnpDevice -FriendlyName 'WRam*' -PresentOnly -ErrorAction SilentlyContinue) { Fail 'the device was left behind' }
        if (-not (Test-HibernationOn)) { Fail 'uninstalling did not turn hibernation back on' }
        Say 'VM-PASS'
        shutdown.exe /s /f /t 3
    }
}
