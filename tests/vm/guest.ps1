# Runs inside the disposable Windows 10 test VM, at every logon. Each phase ends
# in a restart, a shutdown or a hibernation; phase.txt remembers what is next.
# Everything is reported through the serial port, which run.py reads.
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
    else { shutdown.exe /s /hybrid /f /t 3 } # what the Start menu does by default
    exit 0
}
function Get-AwakeSeconds { $t = [uint64]0; [void][W.Clock]::QueryUnbiasedInterruptTime([ref]$t); $t / 1e7 }

# Hibernates and returns whether the machine was really switched off.
function Invoke-Hibernation {
    Add-Type -Namespace W -Name Clock -MemberDefinition '[DllImport("kernel32.dll")] public static extern bool QueryUnbiasedInterruptTime(out ulong t);'
    Get-Item C:\hiberfil.sys -Force -ErrorAction SilentlyContinue | ForEach-Object { Say "hiberfil.sys: $([int]($_.Length / 1MB)) MB" }
    Say (& "$base\wramctl.exe" status 2>&1 | Out-String)
    Say 'HIBERNATING'
    $before = Get-Date
    $awake = Get-AwakeSeconds
    shutdown.exe /h 2>&1 | ForEach-Object { Say "shutdown /h: $_" }
    Start-Sleep 60 # the machine is switched off somewhere in here
    $clock = ((Get-Date) - $before).TotalSeconds
    $off = $clock - ((Get-AwakeSeconds) - $awake)
    Say "back; the clock moved on by $([int]$clock) s, of which $([int]$off) s asleep"
    Get-WinEvent -FilterHashtable @{ LogName = 'System'; StartTime = $before } -ErrorAction SilentlyContinue |
        Where-Object ProviderName -Match 'Power|volmgr|storport|disk|Ntfs|wram' | Sort-Object TimeCreated |
        ForEach-Object { Say "  $($_.ProviderName) $($_.Id): $($_.Message -replace '\s+', ' ')" }
    $off -gt 3
}

function Wait-Swap {
    # The boot service has to bring the pagefile back by itself.
    for ($i = 0; $i -lt 40; $i++) {
        $s = (& "$base\wramctl.exe" status 2>&1 | Out-String)
        if ($s -match 'WRam disk:\s+PhysicalDrive' -and $s -match 'Volume\{') { Say "swap is up at check $($i + 1)"; Say $s; return }
        Start-Sleep 1
    }
    Say $s
    Get-Service WRamSvc -ErrorAction SilentlyContinue | ForEach-Object { Say "service: $($_.Status)" }
    Fail 'swap did not come back by itself after boot'
}

$phase = if (Test-Path $phaseFile) { (Get-Content $phaseFile).Trim() } else { 'prepare' }
Say "##### phase $phase"
$ram = [int]((Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory / 1MB)

# A crash between phases would otherwise look like a normal restart.
$crash = Get-WinEvent -FilterHashtable @{ LogName = 'System'; ProviderName = 'Microsoft-Windows-WER-SystemErrorReporting' } -ErrorAction SilentlyContinue
if ($crash) { Say $crash[0].Message; Fail 'Windows crashed' }
if ($phase -ne 'prepare') {
    $dirty = Get-WinEvent -FilterHashtable @{ LogName = 'System'; ProviderName = 'Microsoft-Windows-Kernel-Power'; Id = 41 } -ErrorAction SilentlyContinue
    if ($dirty) { Fail 'Windows did not shut down cleanly' }
}

switch ($phase) {
    'prepare' {
        New-Item -ItemType Directory -Force $base | Out-Null
        Copy-Item "$PSScriptRoot\*" $base -Recurse -Force
        Get-ChildItem $base -Recurse -File | ForEach-Object { $_.IsReadOnly = $false }
        $os = Get-CimInstance Win32_OperatingSystem
        Say "$($os.Caption) $($os.Version), $ram MB RAM"
        Set-ItemProperty HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Run WRamTest "powershell -ExecutionPolicy Bypass -File $base\guest.ps1"
        Run 'power settings' {
            powercfg /change standby-timeout-ac 0; powercfg /change monitor-timeout-ac 0
            powercfg /hibernate on; powercfg /a; $global:LASTEXITCODE = 0
        }
        Run 'test signing' { bcdedit /set testsigning on }
        Run 'trust the test certificate' {
            certutil -f -addstore Root "$base\wram-test.cer" | Select-Object -Last 1
            certutil -f -addstore TrustedPublisher "$base\wram-test.cer" | Select-Object -Last 1
        }
        # Settings take effect at the restart; verifier answers 2 to say so.
        Say '=== full Driver Verifier'
        verifier /standard /driver wram.sys | ForEach-Object { Say "$_" }
        Next 'verified' 'restart'
    }
    'verified' {
        # Fails with "cannot find the file" for a while after Windows was installed.
        Say '=== turn off native memory compression (from the next start)'
        for ($i = 0; $i -lt 30; $i++) {
            $problem = $null
            try { Disable-MMAgent -MemoryCompression -ErrorAction Stop } catch { $problem = "$_" }
            if (-not $problem) { break }
            Start-Sleep 10
        }
        if ($problem) { Fail "cannot turn off memory compression: $problem" }
        Say "done after $($i * 10) s"
        Run 'install, little RAM allowed' { & "$base\wramctl.exe" install --no-swap --disk 1024 --limit 256 }
        Run 'raw I/O under Driver Verifier' { & "$base\wramtest.exe" raw 60 }
        Run 'add the boot service' { & "$base\wramctl.exe" install --disk 1024 --limit 256 }
        Run 'start swap' { & "$base\wramctl.exe" start }
        Run 'swap under Driver Verifier' { & "$base\wramtest.exe" swap ($ram + 512) 60 }
        Say '=== what Driver Verifier saw'
        $q = verifier /query | Out-String
        $q -split "`n" | Select-String 'Flags|\[X\]|Raise IRQLs|Acquire Spin|Pool Alloc|MODULE|Peak Pool' | ForEach-Object { Say "$_".Trim() }
        if ($q -notmatch 'wram\.sys') { Fail 'Driver Verifier was not watching wram.sys' }
        Next 'boot' 'restart'
    }
    'boot' {
        Wait-Swap
        if ((Get-MMAgent).MemoryCompression) { Fail 'native memory compression is still on' }
        Say 'native memory compression is off'
        verifier /reset | Out-Null
        # From here on, the setup a real PC would have.
        Run 'change the size' { & "$base\wramctl.exe" install --disk 3072 --limit 1536 }
        Next 'hibernate' 'restart'
    }
    'hibernate' {
        Wait-Swap
        Say '=== hibernate in the middle of heavy swapping'
        $out = "$base\swap.txt"
        $p = Start-Process "$base\wramtest.exe" "swap $($ram + 1024) 600" -PassThru -WindowStyle Hidden -RedirectStandardOutput $out -RedirectStandardError "$base\swap.err"
        $null = $p.Handle # keeps the exit code available
        for ($i = 0; $i -lt 900 -and -not $p.HasExited -and -not (Select-String 'swap: filled' $out -Quiet); $i++) { Start-Sleep 1 }
        if ($p.HasExited) { Say (Get-Content $out -Raw); Fail 'the swap test ended early' }
        Start-Sleep 20
        # By default the hibernation file is 40% of RAM, which counts on memory
        # being compressible. WRam's is not.
        if (Invoke-Hibernation) { Say 'hibernation works with the default file size' }
        else {
            Say 'NOTE: no hibernation with the default file size; trying the full size'
            Run 'full-size hibernation file' { powercfg /hibernate /size 100 }
            if (-not (Invoke-Hibernation)) { Fail 'Windows did not hibernate' }
            Say 'hibernation works with the full file size only'
        }
        Say 'RESUMED'
        $p.WaitForExit()
        (Get-Content $out -Tail 14) + (Get-Content "$base\swap.err") | ForEach-Object { Say $_ }
        if ($p.ExitCode) { Fail "the swap test failed after resuming, exit code $($p.ExitCode)" }
        Next 'fast-startup' 'shutdown with Fast Startup'
    }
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
        Say 'VM-PASS'
        shutdown.exe /s /f /t 3
    }
}
