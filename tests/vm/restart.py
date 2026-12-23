"""Restarts a Windows VM under memory pressure and pins down any hang.

usage: restart.py WINDOWS_ISO PAYLOAD_DIR WORK_DIR

For each hang it reports whether Windows was shutting down (no reset seen since
the guest asked for a restart) or starting up, what is on the screen, and what
every CPU is executing. Then it resets the VM and goes on.
"""
import json
import os
import re
import socket
import subprocess
import sys
import threading
import time

TOTAL_MINUTES = 80
HANG_MINUTES = 6
INSTALL_MINUTES = 15

iso, payload, work = (os.path.abspath(p) for p in sys.argv[1:4])
os.makedirs(work, exist_ok=True)
disk, seed, serial, qmp, events = (f"{work}/{n}" for n in ("disk.qcow2", "seed.iso", "serial.log", "qmp.sock", "events.sock"))
subprocess.run(["genisoimage", "-quiet", "-J", "-r", "-V", "WRAM", "-o", seed, payload], check=True)

start = time.time()
resets = []  # times at which the machine reset


def say(text):
    print(f"[host] +{(time.time() - start) / 60:5.1f} min: {text}", flush=True)


def monitor(*commands):
    """Runs QMP commands and returns their results."""
    results = []
    with socket.socket(socket.AF_UNIX) as s:
        s.settimeout(20)
        s.connect(qmp)
        f = s.makefile("rw")
        f.readline()
        for c in ({"execute": "qmp_capabilities"},) + commands:
            f.write(json.dumps(c) + "\n")
            f.flush()
            while True:
                r = json.loads(f.readline())
                if "event" not in r:
                    break
            results.append(r.get("return"))
    return results[1:]


def watch_events():
    s = socket.socket(socket.AF_UNIX)
    while True:
        try:
            s.connect(events)
            break
        except OSError:
            time.sleep(0.2)
    f = s.makefile("rw")
    f.readline()
    f.write('{"execute": "qmp_capabilities"}\n')
    f.flush()
    for line in f:
        e = json.loads(line)
        if e.get("event") in ("RESET", "SHUTDOWN", "GUEST_PANICKED"):
            say(f"event {e['event']}")
            if e["event"] == "RESET":
                resets.append(time.time())


def start_vm():
    subprocess.run(["qemu-img", "create", "-q", "-f", "qcow2", disk, "48G"], check=True)
    open(serial, "w").close()
    vm = subprocess.Popen([
        "qemu-system-x86_64", "-machine", "q35,accel=kvm", "-cpu", "host,hv_relaxed,hv_vapic,hv_time,hv_spinlocks=0x1fff",
        "-smp", "4,sockets=1,cores=4", "-m", "6144", "-rtc", "base=localtime", "-nic", "none", "-vga", "std", "-display", "none",
        "-drive", f"file={disk},if=none,id=disk,format=qcow2,cache=unsafe,discard=unmap", "-device", "ide-hd,drive=disk,bus=ide.0,bootindex=1",
        "-drive", f"file={iso},if=none,id=win,media=cdrom,readonly=on", "-device", "ide-cd,drive=win,bus=ide.1,bootindex=2",
        "-drive", f"file={seed},if=none,id=seed,media=cdrom,readonly=on", "-device", "ide-cd,drive=seed,bus=ide.2",
        "-chardev", f"file,id=com1,path={serial},append=on", "-serial", "chardev:com1",
        "-qmp", f"unix:{qmp},server=on,wait=off", "-qmp", f"unix:{events},server=on,wait=off",
    ])
    threading.Thread(target=watch_events, daemon=True).start()
    return vm


def screen():
    try:
        monitor({"execute": "screendump", "arguments": {"filename": f"{work}/screen.png", "format": "png"}})
        time.sleep(1)
        r = subprocess.run(["tesseract", f"{work}/screen.png", "-"], capture_output=True, text=True)
        text = " / ".join(line for line in r.stdout.splitlines() if line.strip())[:600]
        return f"{text or '(no text)'} [{os.path.getsize(work + '/screen.png')} byte image]"
    except OSError as e:
        return f"unavailable: {e}"


def cpus(log):
    """Where each CPU is, as driver+offset where the last driver list allows."""
    drivers = []
    lists = [line for line in log.splitlines() if line.startswith("drivers: ")]
    if lists:
        drivers = sorted((int(a, 16), n) for n, a in re.findall(r"(\S+)=([0-9a-f]{12,16})\b", lists[-1]))
    for _ in range(4):
        try:
            text = monitor({"execute": "human-monitor-command", "arguments": {"command-line": "info registers -a"}})[0]
        except OSError as e:
            say(f"no registers: {e}")
            return
        found = []
        for rip, hlt in re.findall(r"RIP=([0-9a-f]+).*?HLT=(\d)", text, re.S):
            a = int(rip, 16)
            below = [d for d in drivers if d[0] <= a]
            name = f"{below[-1][1]}+0x{a - below[-1][0]:x}" if below and a - below[-1][0] < 0x2000000 else rip
            found.append(name + (" (halted)" if hlt == "1" else ""))
        say("CPUs: " + ", ".join(found))
        time.sleep(3)


vm = start_vm()
printed, last_output, reinstalls, installed_at = 0, time.time(), 0, time.time()
hangs = {"shutting down": 0, "starting up": 0}
outcome = None
while outcome is None:
    time.sleep(3)
    with open(serial, errors="replace") as f:
        log = f.read()
    if len(log) > printed:
        for line in log[printed:].splitlines():
            if not line.startswith("drivers: "):
                say(line)
        printed, last_output = len(log), time.time()
    if "GUEST DONE" in log:
        outcome = "finished"
    elif "GUEST FAILED" in log:
        outcome = "the guest gave up"
    elif vm.poll() is not None:
        outcome = f"QEMU ended with exit code {vm.returncode}"
    elif time.time() - start > TOTAL_MINUTES * 60:
        outcome = "out of time"
    elif not log:
        if time.time() - installed_at > INSTALL_MINUTES * 60:
            say(f"Windows never came up. Screen: {screen()}")
            if reinstalls == 1:
                outcome = "Windows cannot be installed"
                break
            reinstalls += 1
            vm.kill()
            vm.wait()
            vm, installed_at, printed, last_output = start_vm(), time.time(), 0, time.time()
    elif time.time() - last_output > HANG_MINUTES * 60:
        where = "starting up" if resets and resets[-1] > last_output else "shutting down"
        hangs[where] += 1
        say(f"HANG while {where}. Screen: {screen()}")
        cpus(log)
        say("resetting the VM")
        monitor({"execute": "system_reset"})
        last_output = time.time()

if vm.poll() is None:
    vm.kill()
mode = open(f"{payload}/mode.txt").read().strip()
restarts = len(re.findall(r"^GUEST restarting", log, re.M))
crashes = log.count("GUEST CRASHED")
verdict = (f"mode {mode}: {restarts} restarts, {hangs['shutting down']} hangs while shutting down, "
           f"{hangs['starting up']} hangs while starting up, {crashes} crashes ({outcome})")
say(verdict)
bad = outcome != "finished" or crashes or any(hangs.values())
print(f"::{'error' if bad else 'notice'} title=Restarts::{verdict}", flush=True)
sys.exit(1 if bad else 0)
