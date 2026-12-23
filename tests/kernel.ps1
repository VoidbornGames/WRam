# Loads the real driver and verifies data through the whole Windows storage and
# memory stack. DO NOT RUN ON A MACHINE YOU CARE ABOUT: it trusts a throwaway
# certificate and deliberately exhausts memory. CI runs it on a disposable VM.
param(
    [Parameter(Mandatory)][ValidateSet('raw', 'swap', 'swap-tight')][string]$Test,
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
        # Driver Verifier without a reboot: special pool, IRQL checking, pool
        # tracking, deadlock detection, miscellaneous checks.
        Step 'driver verifier' { verifier /volatile /flags 0x82B; verifier /volatile /adddriver wram.sys } -MayFail
        Step 'install' { & "$Package\wramctl.exe" install --no-swap --disk 2048 --limit 2400 }
        Step 'raw I/O' { & "$Tests\wramtest.exe" raw 90 }
        Step 'verifier state' { verifier /query } -MayFail
        Step 'start swap on the used disk' { & "$Package\wramctl.exe" start }
    } else {
        $ram = [int]((Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory / 1MB)
        if ($Test -eq 'swap') { Step 'install' { & "$Package\wramctl.exe" install --disk 8192 } }
        else { Step 'install' { & "$Package\wramctl.exe" install --disk 8192 --limit 768 } } # must refuse writes, safely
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
