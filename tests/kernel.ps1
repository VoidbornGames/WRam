# Loads the real driver and verifies data through the whole Windows storage and
# memory stack. DO NOT RUN ON A MACHINE YOU CARE ABOUT: it trusts a throwaway
# certificate and deliberately exhausts memory. CI runs it on a disposable VM.
param(
    [Parameter(Mandatory)][ValidateSet('raw', 'overflow', 'swap', 'swap-tight')][string]$Test,
    [Parameter(Mandatory)][string]$Package,
    [Parameter(Mandatory)][string]$Tests
)
$ErrorActionPreference = 'Continue'
if (-not $env:CI) { throw 'Refusing to run outside CI.' }
$log = Join-Path $env:RUNNER_TEMP 'kernel.log'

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
        # Driver Verifier without a reboot. The newer /dif command covers special
        # pool, IRQL, pool tracking, security and miscellaneous checks. Server 2022
        # only has /volatile, which checks IRQL and locking but not our pool use.
        $dif = [Environment]::OSVersion.Version.Build -ge 26100
        Step 'driver verifier' {
            if ($dif) { verifier /dif 1 2 4 9 12 /now /driver wram.sys }
            else { verifier /volatile /adddriver wram.sys | Out-Null; verifier /volatile /flags 0x82B }
        } -MayFail
        Step 'install' { & "$Package\wramctl.exe" install --no-swap --disk 2048 --limit 2400 }
        Step 'raw I/O' { & "$Tests\wramtest.exe" raw 90 }
        Step 'verifier really watched the driver' {
            $q = verifier /query | Out-String
            $q -split "`n" | Select-String 'Raise IRQLs|Acquire Spin|Pool Allocations (Att|Succ|Failed:)|MODULE|Peak Pool|\[X\]' | ForEach-Object { "$_".Trim() }
            $counter = if ($dif) { 'Pool Allocations Attempted' } else { 'Acquire Spin Locks' }
            $global:LASTEXITCODE = if ($q -match "${counter}:\s+[1-9]") { 0 } else { 1 }
        }
        Step 'start swap on the used disk' { & "$Package\wramctl.exe" start }
    } elseif ($Test -eq 'overflow') {
        # Little RAM allowed, so most of the disk lives in the overflow file.
        Step 'install' { & "$Package\wramctl.exe" install --no-swap --disk 2048 --limit 256 }
        Step 'raw I/O' { & "$Tests\wramtest.exe" raw 90 }
    } else {
        $ram = [int]((Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory / 1MB)
        if ($Test -eq 'swap') { Step 'install' { & "$Package\wramctl.exe" install --disk 8192 } }
        else { Step 'install' { & "$Package\wramctl.exe" install --disk 8192 --limit 768 } } # must overflow heavily
        Step 'swap' { & "$Tests\wramtest.exe" swap ($ram + 1536) 180 }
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
$text = (Get-Content $log -Raw).Trim()
if ($text.Length -gt 60000) { $text = $text.Substring($text.Length - 60000) }
$text = $text -replace '%', '%25' -replace "`r", '' -replace "`n", '%0A'
"::$(if ($failure) { 'error' } else { 'notice' }) title=Kernel test ($Test)::$text"
if ($failure) { exit 1 }
exit 0
