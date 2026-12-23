# Builds everything into out\. Needs Visual Studio 2022+ with C++; the driver
# also needs the Windows Driver Kit.
#   .\build.ps1                 tools, tests and driver, signed with a throwaway test certificate
#   .\build.ps1 -SkipDriver     tools and tests only
param([switch]$SkipDriver, [string]$Version = '1.0.0.0')
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$out = Join-Path $root 'out'
$obj = Join-Path $out 'obj'
Remove-Item $out -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force $obj, "$out\wram", "$out\tests" | Out-Null

function Invoke-Tool([string]$exe, [string[]]$arguments) {
    Write-Host "> $(Split-Path $exe -Leaf) $arguments"
    & $exe @arguments | ForEach-Object { Write-Host $_ } # unlike Out-Host, this can be captured
    if ($LASTEXITCODE) { throw "$(Split-Path $exe -Leaf) failed with exit code $LASTEXITCODE" }
}

# Import the compiler environment.
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath | Select-Object -First 1
if (-not $vs) { throw 'Visual Studio with C++ tools not found' }
$envBat = Join-Path $obj 'env.cmd'
Set-Content $envBat "@call `"$vs\VC\Auxiliary\Build\vcvars64.bat`" >nul`r`n@set" -Encoding ascii
cmd /c $envBat | ForEach-Object { if ($_ -match '^([^=]+)=(.*)$') { Set-Item "env:$($Matches[1])" $Matches[2] } }

Push-Location $root
try {
    $common = '/nologo', '/W4', '/WX', '/O2', '/Zi', "/Fo$obj\", "/Fd$obj\user.pdb"
    $link = '/link', '/INCREMENTAL:NO', '/OPT:REF', '/OPT:ICF'

    Invoke-Tool cl ($common + '/wd4127', '/wd4702', '/D_CRT_SECURE_NO_WARNINGS', 'tests\core_test.c', 'core\wram_codec.c', "/Fe$out\tests\core_test.exe" + $link)
    Invoke-Tool cl ($common + '/wd4127', '/wd4702', '/fsanitize=address', '/D_CRT_SECURE_NO_WARNINGS', 'tests\core_test.c', 'core\wram_codec.c', "/Fe$out\tests\core_test_asan.exe" + '/link', '/INCREMENTAL:NO')
    $cpp = $common + '/std:c++17', '/EHsc', '/MT', '/guard:cf', '/DUNICODE', '/D_UNICODE', '/D_CRT_SECURE_NO_WARNINGS'
    Invoke-Tool cl ($cpp + 'tools\wramctl.cpp', 'tools\wramlib.cpp', "/Fe$out\wram\wramctl.exe" + $link)
    Invoke-Tool cl ($cpp + 'tests\wramtest.cpp', 'tests\recorder.cpp', 'tools\wramlib.cpp', "/Fe$out\tests\wramtest.exe" + $link)

    if ($SkipDriver) { return }

    # Newest installed kit that has the kernel headers.
    $kit = (Get-ItemProperty 'HKLM:\SOFTWARE\WOW6432Node\Microsoft\Windows Kits\Installed Roots').KitsRoot10
    $ver = Get-ChildItem "$kit\Include" -Directory | Where-Object { Test-Path "$($_.FullName)\km\storport.h" } |
        Sort-Object { [version]$_.Name } | Select-Object -Last 1 -ExpandProperty Name
    if (-not $ver) { throw 'Windows Driver Kit not found (use -SkipDriver to build without it)' }
    Write-Host "WDK $ver"
    $inc = "$kit\Include\$ver"; $lib = "$kit\Lib\$ver\km\x64"
    $bin = "$kit\bin\$ver\x64"; $bin86 = "$kit\bin\$ver\x86"
    $pkg = "$out\wram"

    # /kernel forbids anything unsafe in a driver; the image is entirely
    # non-paged. 4324 and 4201 come from the WDK headers; 4702 is the code after a
    # bugcheck, which the user-mode build does reach.
    Invoke-Tool cl @('/nologo', '/c', '/kernel', '/W4', '/WX', '/wd4324', '/wd4201', '/wd4127', '/wd4702', '/O2', '/Oi', '/Zi', '/GS', '/guard:cf', '/Gz', '/GF', '/Gy',
        '/D_AMD64_', '/D_WIN64', '/DAMD64', '/DNTDDI_VERSION=0x0A000008', '/D_WIN32_WINNT=0x0A00', '/DWINVER=0x0A00', '/DNDEBUG',
        "/external:I$inc\km\crt", "/external:I$inc\km", "/external:I$inc\shared", '/external:W0',
        "/Fo$obj\", "/Fd$obj\driver.pdb", 'driver\wram.c', 'core\wram_core.c', 'core\wram_codec.c')
    Invoke-Tool link @('/nologo', '/DRIVER', '/SUBSYSTEM:NATIVE,10.00', '/ENTRY:GsDriverEntry', '/NODEFAULTLIB', '/GUARD:CF',
        '/DEBUG', '/RELEASE', '/OPT:REF', '/OPT:ICF', '/INCREMENTAL:NO', "/LIBPATH:$lib", "/OUT:$pkg\wram.sys", "/PDB:$pkg\wram.pdb",
        "$obj\wram.obj", "$obj\wram_core.obj", "$obj\wram_codec.obj",
        'ntoskrnl.lib', 'hal.lib', 'storport.lib', 'BufferOverflowFastFailK.lib')

    Copy-Item driver\wram.inf $pkg
    Invoke-Tool "$bin\stampinf.exe" @('-f', "$pkg\wram.inf", '-d', '*', '-v', $Version)

    # The private key exists only for this build. The machine that installs the
    # driver has to be told to trust the public half (wram-test.cer).
    $cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject 'CN=WRam test signing (not for production)' `
        -CertStoreLocation Cert:\CurrentUser\My -NotAfter (Get-Date).AddYears(5)
    try {
        Export-Certificate -Cert $cert -FilePath "$pkg\wram-test.cer" | Out-Null
        $sign = 'sign', '/fd', 'SHA256', '/sha1', $cert.Thumbprint
        Invoke-Tool "$bin\signtool.exe" ($sign + "$pkg\wram.sys")
        Invoke-Tool "$bin86\inf2cat.exe" @("/driver:$pkg", '/os:10_VB_X64', '/uselocaltime')
        Invoke-Tool "$bin\signtool.exe" ($sign + "$pkg\wram.cat")
    } finally {
        Remove-Item "Cert:\CurrentUser\My\$($cert.Thumbprint)" -DeleteKey
    }
} finally { Pop-Location }
