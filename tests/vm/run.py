"""Installs Windows in QEMU and runs guest.ps1 in it. Linux host with KVM only.

usage: run.py WINDOWS_ISO PAYLOAD_DIR WORK_DIR

PAYLOAD_DIR holds the WRam package, wramtest.exe, guest.ps1 and autounattend.xml.
Restarts the VM whenever it switches itself off, which is how it hibernates.
"""
import json
import os
import socket
import subprocess
import sys
import time

TOTAL_MINUTES = 100
SILENT_MINUTES = 30  # a swamped guest can be quiet for long, but not this long
INSTALL_MINUTES = 12  # normally 3 to 5; after that, start over

iso, payload, work = (os.path.abspath(p) for p in sys.argv[1:4])
os.makedirs(f"{work}/screens", exist_ok=True)
disk, seed, serial, qmp = (f"{work}/{n}" for n in ("disk.qcow2", "seed.iso", "serial.log", "qmp.sock"))
subprocess.run(["genisoimage", "-quiet", "-J", "-r", "-V", "WRAM", "-o", seed, payload], check=True)
open(serial, "w").close()


def blank_disk():
    subprocess.run(["qemu-img", "create", "-q", "-f", "qcow2", disk, "48G"], check=True)


blank_disk()

command = [
    "qemu-system-x86_64", "-machine", "q35,accel=kvm", "-cpu", "host,hv_relaxed,hv_vapic,hv_time,hv_spinlocks=0x1fff",
    "-smp", "4,sockets=1,cores=4", "-m", "6144", "-rtc", "base=localtime", "-nic", "none", "-vga", "std", "-display", "none",
    "-global", "ICH9-LPC.disable_s3=0", "-global", "ICH9-LPC.disable_s4=0",
    "-drive", f"file={disk},if=none,id=disk,format=qcow2,cache=unsafe,discard=unmap", "-device", "ide-hd,drive=disk,bus=ide.0,bootindex=1",
    "-drive", f"file={iso},if=none,id=win,media=cdrom,readonly=on", "-device", "ide-cd,drive=win,bus=ide.1,bootindex=2",
    "-drive", f"file={seed},if=none,id=seed,media=cdrom,readonly=on", "-device", "ide-cd,drive=seed,bus=ide.2",
    "-chardev", f"file,id=com1,path={serial},append=on", "-serial", "chardev:com1",
    "-qmp", f"unix:{qmp},server=on,wait=off",
]


def screenshot(name):
    try:
        with socket.socket(socket.AF_UNIX) as s:
            s.settimeout(10)
            s.connect(qmp)
            f = s.makefile("rw")
            f.readline()
            for c in ({"execute": "qmp_capabilities"},
                      {"execute": "screendump", "arguments": {"filename": f"{work}/screens/{name}.png", "format": "png"}}):
                f.write(json.dumps(c) + "\n")
                f.flush()
                f.readline()
    except OSError as e:
        print(f"[host] no screenshot: {e}", flush=True)


def show_screen():
    """Prints the text on the VM's screen, to tell what a silent guest is doing."""
    screenshot("latest")
    time.sleep(1)
    r = subprocess.run(["tesseract", f"{work}/screens/latest.png", "-"], capture_output=True, text=True)
    lines = [line for line in r.stdout.splitlines() if line.strip()]
    print("[host] on the screen: " + (" / ".join(lines)[:1500] or "(no text)"), flush=True)


start = last_output = time.time()
log, printed, boots, result = "", 0, 0, None
last_look, installed_at, reinstalls = start, start, 0
vm = None
while result is None:
    if vm is None or vm.poll() is not None:
        if vm is not None and vm.returncode:
            result = f"QEMU failed with exit code {vm.returncode}"
            break
        boots += 1
        print(f"[host] +{(time.time() - start) / 60:.0f} min: switching the VM on (time {boots})", flush=True)
        if boots > 12:
            result = "the VM keeps switching itself off"
            break
        vm = subprocess.Popen(command)
    time.sleep(5)
    with open(serial, errors="replace") as f:
        log = f.read()
    if len(log) > printed:
        sys.stdout.write(log[printed:])
        sys.stdout.flush()
        printed, last_output = len(log), time.time()
    # Each of these must have switched the machine off, or it proved nothing.
    # Results are printed more than once, so count different lines.
    offs = len({line for line in log.splitlines() if line.startswith("HIBERNATION ") and line.endswith(" : ok")})
    offs += "##### phase fast-startup" in log
    if "VM-PASS" not in log and "VM-FAIL" not in log and offs > boots - 1:
        result = f"the guest reports {offs} power-offs, but there were only {boots - 1}"
    elif "VM-PASS" in log:
        result = ""
    elif "VM-FAIL" in log:
        result = log[log.index("VM-FAIL"):].splitlines()[0]
    elif time.time() - start > TOTAL_MINUTES * 60:
        result = f"not finished after {TOTAL_MINUTES} minutes"
    elif time.time() - last_output > SILENT_MINUTES * 60:
        result = f"no output for {SILENT_MINUTES} minutes"
    if time.time() - max(last_output, last_look) > 4 * 60:
        last_look = time.time()
        show_screen()
    # Faults of the VM, not of WRam, which is not installed at either point.
    never_up = not log and time.time() - installed_at > INSTALL_MINUTES * 60
    if (never_up or "VM-UNSTABLE" in log) and not result:
        if reinstalls == 2:
            result = "the VM is too unstable to test anything"
            break
        reinstalls += 1
        print(f"[host] installing Windows again ({reinstalls} of 2)", flush=True)
        vm.kill()
        vm.wait()
        vm, boots, printed, log = None, 0, 0, ""
        open(serial, "w").close()
        blank_disk()
        installed_at = last_output = last_look = time.time()
        continue
    if result or int(time.time() - start) % 120 < 5:
        screenshot(f"{int(time.time() - start) // 60:03d}min")

if vm and vm.poll() is None:
    vm.kill()
report = log.strip()[-3500:] + (f"\n[host] FAILED: {result}" if result else "\n[host] passed")
report = report.replace("%", "%25").replace("\r", "").replace("\n", "%0A")
print(f"\n::{'error' if result else 'notice'} title=Windows 10 VM::{report}", flush=True)
sys.exit(1 if result else 0)
