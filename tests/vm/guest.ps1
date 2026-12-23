# Runs inside the disposable Windows 10 test VM, at every logon. Each phase ends
# in a restart, a shutdown or a hibernation; phase.txt remembers what is next.
# Everything is reported through the serial port, which run.py reads.
#
# Covers what the Server jobs cannot: hibernation, Fast Startup, uninstalling.
$ErrorActionPreference = 'Continue'
$base = 'C:\wram'
$phaseFile = "$base\phase.txt"
$resultFile = "$base\results.txt"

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
    else { shutdown.exe /s /hybrid /f /t 3 } # what the Start menu does by default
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

# ---- hibernation -----------------------------------------------------------

function Show-PowerEvents([datetime]$since) {
    Get-WinEvent -FilterHashtable @{ LogName = 'System'; StartTime = $since } -ErrorAction SilentlyContinue |
        Where-Object ProviderName -Match 'Power|Kernel-Boot|volmgr|stor|disk|Ntfs|wram|WER|EventLog' | Sort-Object TimeCreated |
        ForEach-Object {
            Say "  $($_.TimeCreated.ToString('HH:mm:ss')) $($_.ProviderName) $($_.Id): $($_.Message -replace '\s+', ' ')"
            if ($_.Id -in 41, 29, 1001) {
                $data = ([xml]$_.ToXml()).Event.EventData.Data | Where-Object { $_.'#text' -and $_.'#text' -ne '0' }
                Say "      $(($data | ForEach-Object { "$($_.Name)=$($_.'#text')" }) -join ', ')"
            }
        }
}
function Record([string]$text) { Add-Content $resultFile "HIBERNATION $text"; Say "HIBERNATION $text" }

# Hibernates while a program uses more memory than there is, then has it check
# all of it. If the session is lost, the machine starts afresh instead, and the
# "lost:" case below records that and goes on with the next phase.
function Test-Hibernation([string]$name, [string]$nextPhase) {
    $out = "$base\swap.txt"
    $p = Start-Process "$base\wramtest.exe" "swap $($ram + 1024) 90" -PassThru -WindowStyle Hidden -RedirectStandardOutput $out -RedirectStandardError "$base\swap.err"
    $null = $p.Handle # keeps the exit code available
    for ($i = 0; $i -lt 900 -and -not $p.HasExited -and -not (Select-String 'swap: filled' $out -Quiet); $i++) { Start-Sleep 1 }
    if ($p.HasExited) { Say (Get-Content $out -Raw); Fail 'the swap test ended early' }
    Start-Sleep 15

    Add-Type -Namespace W -Name Clock -MemberDefinition '[DllImport("kernel32.dll")] public static extern bool QueryUnbiasedInterruptTime(out ulong t);'
    $awake = { $t = [uint64]0; [void][W.Clock]::QueryUnbiasedInterruptTime([ref]$t); $t / 1e7 }
    Get-ChildItem C:\ -Force -Filter hiberfil.sys | ForEach-Object { Say "hiberfil.sys: $([int]($_.Length / 1MB)) MB" }
    & "$base\wramctl.exe" status 2>&1 | ForEach-Object { Say "$_" }
    Set-Content $phaseFile "lost:$name|$nextPhase"
    Say "HIBERNATING ($name)"
    $before = Get-Date
    $t0 = & $awake
    shutdown.exe /h 2>&1 | ForEach-Object { Say "shutdown /h: $_" }
    Start-Sleep 60 # the machine is switched off somewhere in here
    $clock = ((Get-Date) - $before).TotalSeconds
    $off = $clock - ((& $awake) - $t0)
    Say "back; the clock moved on by $([int]$clock) s, of which $([int]$off) s switched off"
    Show-PowerEvents $before
    if ($off -gt 3) { Record "$name : ok" } else { Record "$name : REFUSED, Windows stayed on" }

    $p.WaitForExit()
    $lines = @(Get-Content $out -Tail 14) + @(Get-Content "$base\swap.err")
    $lines | ForEach-Object { Say $_ }
    if ($p.ExitCode) { Fail "$name : the data check failed after hibernating, exit code $($p.ExitCode)" }
    Next $nextPhase 'restart'
}

# ---- phases ------------------------------------------------------------------

$phase = if (Test-Path $phaseFile) { (Get-Content $phaseFile).Trim() } else { 'prepare' }
Say "##### phase $phase"
$ram = [int]((Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory / 1MB)

$crash = Get-WinEvent -FilterHashtable @{ LogName = 'System'; ProviderName = 'Microsoft-Windows-WER-SystemErrorReporting' } -ErrorAction SilentlyContinue
if ($crash) {
    Say 'Windows has crashed:'
    Say $crash[0].Message
    if ($phase -notmatch 'wram|fast|uninstall' -and -not (Test-Path 'C:\Program Files\WRam')) {
        # Not ours: run.py starts over with a new installation.
        Say 'VM-UNSTABLE: Windows crashed before WRam was installed'
        shutdown.exe /s /f /t 5
        exit 1
    }
}

if ($phase -match '^lost:(.*)\|(.*)$') {
    $name, $phase = $Matches[1], $Matches[2]
    Record "$name : SESSION LOST, Windows started afresh"
    Show-PowerEvents (Get-Date).AddMinutes(-15)
    wevtutil cl System # so that the next phase does not trip over this
    Set-Content $phaseFile $phase
    Say "##### phase $phase"
} elseif ($crash) {
    Fail 'Windows crashed'
} elseif ($phase -ne 'prepare' -and (Get-WinEvent -FilterHashtable @{ LogName = 'System'; ProviderName = 'Microsoft-Windows-Kernel-Power'; Id = 41 } -ErrorAction SilentlyContinue)) {
    Show-PowerEvents (Get-Date).AddMinutes(-15)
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
            powercfg /change standby-timeout-ac 0; powercfg /change monitor-timeout-ac 0; powercfg /hibernate on
            bcdedit /set testsigning on
            certutil -f -addstore Root "$base\wram-test.cer" | Select-Object -Last 1
            certutil -f -addstore TrustedPublisher "$base\wram-test.cer" | Select-Object -Last 1
        }
        Next 'plain' 'restart'
    }
    'plain' {
        # Fails with "cannot find the file" for a while after Windows was installed.
        Say '=== turn off native memory compression (from the next start)'
        for ($i = 0; $i -lt 30; $i++) {
            $problem = $null
            try { Disable-MMAgent -MemoryCompression -ErrorAction Stop } catch { $problem = "$_" }
            if (-not $problem) { break }
            Start-Sleep 10
        }
        if ($problem) { Fail "cannot turn off memory compression: $problem" }
        # The comparison: can this VM do it at all?
        Test-Hibernation 'without WRam' 'install'
    }
    'install' {
        if ((Get-MMAgent).MemoryCompression) { Fail 'native memory compression is still on' }
        Run 'install' { & "$base\wramctl.exe" install --disk 3072 --limit 1536 }
        Next 'wram' 'restart'
    }
    'wram' {
        Wait-Swap
        Test-Hibernation 'with WRam' 'wram-full'
    }
    'wram-full' {
        Wait-Swap
        # By default the hibernation file is 40% of RAM, which counts on memory
        # being compressible. WRam's is not. Only worth a try if that failed.
        if (-not (Select-String 'with WRam : ok' $resultFile -SimpleMatch -Quiet)) {
            Run 'full-size hibernation file' { powercfg /hibernate /size 100 }
            Test-Hibernation 'with WRam, full-size file' 'before-fast'
        }
        Next 'fast-startup' 'shutdown with Fast Startup'
    }
    'before-fast' { Next 'fast-startup' 'shutdown with Fast Startup' }
    'fast-startup' {
        Wait-Swap
        Run 'swap after Fast Startup' { & "$base\wramtest.exe" swap ($ram + 1024) 60 }
        Run 'uninstall must refuse while swap is live' { & "$base\wramctl.exe" uninstall } 3010
        Next 'uninstall' 'restart'
    }
    'uninstall' {
        Run 'uninstall' { & "$base\wramctl.exe" uninstall }
        Run 'status' { & "$base\wramctl.exe" status }
        if (Test-Path 'C:\wram-overflow.sys') { Fail 'the overflow file was left behind' }
        if (Get-Service WRamSvc -ErrorAction SilentlyContinue) { Fail 'the service was left behind' }
        if (Get-PnpDevice -FriendlyName 'WRam*' -PresentOnly -ErrorAction SilentlyContinue) { Fail 'the device was left behind' }

        $results = @(Get-Content $resultFile)
        $results | ForEach-Object { Say $_ }
        if (-not ($results -match 'without WRam : ok')) { Say 'NOTE: this VM cannot hibernate even without WRam, so hibernation remains untested' }
        elseif (-not ($results -match 'with WRam : ok')) { Fail 'WRam breaks hibernation' }
        Say 'VM-PASS'
        shutdown.exe /s /f /t 3
    }
}
