# Loads the real driver and verifies data through the whole Windows storage and
# memory stack. DO NOT RUN ON A MACHINE YOU CARE ABOUT: it trusts a throwaway
# certificate and deliberately exhausts memory. CI runs it on a disposable VM.
param(
    [Parameter(Mandatory)][ValidateSet('raw', 'overflow', 'swap', 'swap-tight', 'baseline')][string]$Test,
    [Parameter(Mandatory)][string]$Package,
    [Parameter(Mandatory)][string]$Tests
)
$ErrorActionPreference = 'Continue'
if (-not $env:CI) { throw 'Refusing to run outside CI.' }
$log = Join-Path $env:RUNNER_TEMP 'kernel.log'
$dump = Join-Path $env:RUNNER_TEMP 'stall.dmp'

function Step([string]$what, [scriptblock]$body, [switch]$MayFail) {
    "=== $what" | Tee-Object $log -Append
    $global:LASTEXITCODE = 0
    & $body 2>&1 | ForEach-Object { "$_" } | Tee-Object $log -Append
    if ($LASTEXITCODE -and -not $MayFail) { throw "$what failed with exit code $LASTEXITCODE" }
}

$failure = $null
try {
    Step 'machine' {
        $o = Get-CimInstance Win32_OperatingSystem
        "$($o.Caption) $($o.Version), $([int]($o.TotalVisibleMemorySize/1024)) MB RAM, $env:NUMBER_OF_PROCESSORS CPUs"
        bcdedit /enum '{current}' | Select-String testsigning
        "memory compression: $((Get-MMAgent).MemoryCompression)"
    }
    Step 'trust the test certificate' {
        foreach ($store in 'Root', 'TrustedPublisher') {
            Import-Certificate -FilePath "$Package\wram-test.cer" -CertStoreLocation "Cert:\LocalMachine\$store" | Out-Null
        }
    }
    if ($Test -eq 'raw') {
        # Driver Verifier without a reboot. Server 2022 can check IRQL and lock use
        # through /volatile, which has to come before the driver loads. Server 2025
        # needs /dif, which may turn a driver down, so there it is best effort.
        $dif = [Environment]::OSVersion.Version.Build -ge 26100
        if (-not $dif) {
            Step 'driver verifier' { verifier /volatile /adddriver wram.sys | Out-Null; verifier /volatile /flags 0x82B } -MayFail
        }
        Step 'install' { & "$Package\wramctl.exe" install --no-swap --disk 2048 --limit 2400 }
        if ($dif) { Step 'driver verifier' { verifier /dif 1 2 4 9 12 /now /driver wram.sys } -MayFail }
        Step 'raw I/O' { & "$Tests\wramtest.exe" raw 90 }
        Step 'did the verifier watch the driver' {
            $q = verifier /query | Out-String
            $q -split "`n" | Select-String 'Raise IRQLs|Acquire Spin|Pool Allocations (Att|Failed:)' | ForEach-Object { "$_".Trim() }
            $seen = $q -match '(Acquire Spin Locks|Pool Allocations Attempted):\s+[1-9]'
            "verifier active: $seen"
            $global:LASTEXITCODE = if ($seen -or $dif) { 0 } else { 1 }
        }
        Step 'start swap on the used disk' { & "$Package\wramctl.exe" start }
    } elseif ($Test -eq 'overflow') {
        # Little RAM allowed, so most of the disk lives in the overflow file.
        Step 'install' { & "$Package\wramctl.exe" install --no-swap --disk 2048 --limit 256 }
        Step 'raw I/O' { & "$Tests\wramtest.exe" raw 90 }
    } elseif ($Test -eq 'baseline') {
        # The swap test without WRam: tells our faults from the machine's.
        $ram = [int]((Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory / 1MB)
        Step 'ordinary pagefile' { & "$Tests\wramtest.exe" pagefile 8152 }
        Step 'swap' { & "$Tests\wramtest.exe" swap ($ram + 1536) 180 $dump }
    } else {
        $ram = [int]((Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory / 1MB)
        if ($Test -eq 'swap') { Step 'install' { & "$Package\wramctl.exe" install --disk 8192 } }
        else { Step 'install' { & "$Package\wramctl.exe" install --disk 8192 --limit 2048 } } # about 2.9 GB would fit it all, so some overflows
        Step 'swap' { & "$Tests\wramtest.exe" swap ($ram + 1536) 180 $dump }
        Step 'boot service' {
            sc.exe start WRamSvc; $global:LASTEXITCODE = 0
            Start-Sleep 5
            $s = Get-CimInstance Win32_Service -Filter "Name='WRamSvc'"
            "service: $($s.State), exit code $($s.ExitCode), $($s.StartMode)"
            if ($s.ExitCode) { $global:LASTEXITCODE = $s.ExitCode }
        }
        Step 'uninstall must refuse while swap is live' {
            & "$Package\wramctl.exe" uninstall
            $global:LASTEXITCODE = if ($LASTEXITCODE -eq 3010) { 0 } else { 1 }
        }
    }
    Step 'status' { & "$Package\wramctl.exe" status }
} catch { $failure = "$_"; "FAILED: $failure" | Tee-Object $log -Append }

if ((Test-Path $dump) -and (Get-Item $dump).Length) {
    # Read the kernel dump of a stalled machine right here; it is too large, and
    # too full of the machine's memory, to upload.
    Step 'kernel dump of the stall' {
        "dump size: $([int]((Get-Item $dump).Length / 1MB)) MB"
        $cdb = "${env:ProgramFiles(x86)}\Windows Kits\10\Debuggers\x64\cdb.exe"
        if (-not (Test-Path $cdb)) { 'cdb is not installed'; return }
        $env:_NT_SYMBOL_PATH = "srv*$env:RUNNER_TEMP\symbols*https://msdl.microsoft.com/download/symbols;$Package"
        & $cdb -z $dump -c '!vm 1; !running -ti; !stacks 2 wram; !stacks 2 storport; !stacks 2 nt!Mi; !process 0 17 wramtest.exe; !process 4 7; !locks; q'
    } -MayFail
}
if ($failure) {
    Step 'device' { pnputil /enum-devices /class SCSIAdapter } -MayFail
    Step 'setup log' { Get-Content C:\Windows\INF\setupapi.dev.log -Tail 60 } -MayFail
}
Step 'system events' {
    Get-WinEvent -FilterHashtable @{LogName = 'System'; Level = 1, 2, 3; StartTime = (Get-Date).AddMinutes(-15) } -ErrorAction SilentlyContinue |
        Where-Object ProviderName -Match 'disk|ntfs|storport|wram|volmgr|Resource' | Select-Object -First 15 |
        ForEach-Object { "$($_.ProviderName) $($_.Id): $($_.Message -replace '\s+', ' ')" }
} -MayFail

# Annotations are readable without signing in to GitHub.
# GitHub cuts them off at 4 KB, so keep the end, where the results are.
$text = (Get-Content $log -Raw).Trim()
if ($text.Length -gt 3600) { $text = $text.Substring($text.Length - 3600) }
$text = $text -replace '%', '%25' -replace "`r", '' -replace "`n", '%0A'
"::$(if ($failure) { 'error' } else { 'notice' }) title=Kernel test ($Test)::$text"
if ($failure) { exit 1 }
exit 0
