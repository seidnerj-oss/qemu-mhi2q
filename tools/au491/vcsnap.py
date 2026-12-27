#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Boot the mhi2-au491 cockpit once, snapshot it, restore it in seconds.

  vcsnap.py up --qemu Q --bios B --nor N --emmc E --guest-files G --dir D \\
               --qmp-sock M --accel A --probe CMD --ready-timeout SECS \\
               [-- extra QEMU arguments]
  vcsnap.py resume --qemu Q --dir D --qmp-sock M --accel A --probe CMD \\
               --ready-timeout SECS [-- extra QEMU arguments]
  vcsnap.py down --dir D

--probe is a shell command that exits 0 once the guest is ready for your
work, for example a request to a service of your own. It runs in --dir, at
most every 5 s. console-boot.log there is the guest's boot log, and
console.log is the log of the restored session:
  --probe 'grep -q "link: application running" console-boot.log'

up restores the snapshot in D when it was saved by the same QEMU binary from
the same inputs, accel and extra arguments. Otherwise it cold-boots from
clones of NOR and eMMC, waits until the probe succeeds, saves the VM and
restores what it saved, so every session it hands back comes from a restore.
Either way it leaves QEMU running in the background and returns once the
probe succeeds.

resume restores the snapshot in D from the input copies saved in it, so the
original inputs need not exist any more; it needs the same QEMU binary,
accel and extra arguments.

The snapshot is a migration stream written with the VM stopped (migrate to
file:), plus clones of both disks taken at that moment: migration carries RAM
and device state but not disk contents. A restore clones the saved disks
again, so writes made during a session never reach the snapshot. The Wi-Fi
model cannot be migrated and is off. A host renderer's state is not saved
either, so use this for work that does not need the pictures.
"""

import argparse
import hashlib
import json
import os
import shutil
import signal
import socket
import subprocess
import sys
import time

# How long one probe may take, and the gap between probes.
PROBE_TIMEOUT_S = 60
PROBE_INTERVAL_S = 5


def log(msg):
    print("vcsnap: %s" % msg, file=sys.stderr, flush=True)


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def tree_sha256(path):
    """One hash over the names and contents of the files below path."""
    h = hashlib.sha256()
    for folder, folders, files in os.walk(path):
        folders.sort()
        for name in sorted(files):
            full = os.path.join(folder, name)
            h.update(("%s\0%s\n" % (os.path.relpath(full, path),
                                    sha256(full))).encode())
    return h.hexdigest()


def fingerprint(args):
    """What a snapshot depends on, by content, not by path: a copied or moved
    input still matches (hashing the 1 GiB eMMC takes about 1.5 s)."""
    return {"qemu_sha256": sha256(args.qemu), "bios_sha256": sha256(args.bios),
            "nor_sha256": sha256(args.nor), "emmc_sha256": sha256(args.emmc),
            "guest_files_sha256": tree_sha256(args.guest_files),
            "accel": args.accel, "extra": args.extra}


class Qmp:
    def __init__(self, path, deadline):
        while True:
            try:
                self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                self.sock.connect(path)
                break
            except OSError:
                self.sock.close()
                if time.monotonic() > deadline:
                    raise TimeoutError("QMP socket %s never came up" % path)
                time.sleep(0.05)
        self.f = self.sock.makefile("rwb")
        self._recv()  # greeting
        self.cmd("qmp_capabilities")

    def _recv(self):
        while True:
            line = self.f.readline()
            if not line:
                raise ConnectionError("QMP connection closed")
            msg = json.loads(line)
            if "event" not in msg:
                return msg

    def cmd(self, name, **arguments):
        req = {"execute": name}
        if arguments:
            req["arguments"] = arguments
        self.f.write(json.dumps(req).encode() + b"\n")
        self.f.flush()
        reply = self._recv()
        if "error" in reply:
            raise RuntimeError("QMP %s: %s" % (name, reply["error"]))
        return reply["return"]

    def close(self):
        self.sock.close()


def unlink(path):
    try:
        os.unlink(path)
    except FileNotFoundError:
        pass


def clone(src, dst):
    unlink(dst)
    how = "-c" if sys.platform == "darwin" else "--reflink=auto"
    subprocess.run(["cp", how, src, dst], check=True)
    os.chmod(dst, 0o644)  # the source may be read-only; the guest writes here


def launch(args, nor, emmc, console, incoming):
    cmd = [args.qemu, "-M", "mhi2-au491,wifi=off,guest-files=%s"
           % args.guest_files, "-accel", args.accel,
           "-bios", args.bios,
           "-drive", "if=pflash,format=raw,file=%s" % nor,
           "-drive", "if=sd,index=0,format=raw,file=%s" % emmc,
           "-display", "none", "-monitor", "none",
           "-qmp", "unix:%s,server=on,wait=off" % args.qmp_sock,
           "-serial", "file:%s" % console] + args.extra
    if incoming:
        cmd += ["-incoming", "file:%s" % incoming]
    unlink(args.qmp_sock)
    unlink(console)
    with open(os.path.join(args.dir, "qemu.stderr"), "ab") as errlog:
        proc = subprocess.Popen(cmd, stdin=subprocess.DEVNULL,
                                stdout=errlog, stderr=errlog,
                                start_new_session=True)
    with open(os.path.join(args.dir, "qemu.pid"), "w") as f:
        f.write("%d\n" % proc.pid)
    return proc


def probe_once(args):
    """True when the probe command succeeds."""
    try:
        return subprocess.run(args.probe, shell=True, cwd=args.dir,
                              stdin=subprocess.DEVNULL,
                              stdout=subprocess.DEVNULL,
                              stderr=subprocess.DEVNULL,
                              timeout=PROBE_TIMEOUT_S).returncode == 0
    except subprocess.TimeoutExpired:
        return False


def wait_ready(args, proc, t0):
    """Probe until the guest is ready; return the number of probes."""
    deadline = t0 + args.ready_timeout
    attempt = 0
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            raise RuntimeError("QEMU exited with %d, see qemu.stderr"
                               % proc.returncode)
        attempt += 1
        if probe_once(args):
            return attempt
        time.sleep(PROBE_INTERVAL_S)
    raise TimeoutError("not ready after %d s" % args.ready_timeout)


def paths(d):
    return {k: os.path.join(d, v) for k, v in {
        "snap_mig": "snap/vm.mig", "snap_nor": "snap/nor.img",
        "snap_emmc": "snap/emmc.img", "snap_meta": "snap/meta.json",
        "snap_bios": "snap/bios.bin", "snap_guest": "snap/guest",
        "run_nor": "run/nor.img", "run_emmc": "run/emmc.img",
        "boot_nor": "boot/nor.img", "boot_emmc": "boot/emmc.img"}.items()}


def kill_running(d):
    pidfile = os.path.join(d, "qemu.pid")
    try:
        pid = int(open(pidfile).read())
    except (FileNotFoundError, ValueError):
        return
    try:
        os.kill(pid, signal.SIGTERM)
        for _ in range(100):
            os.kill(pid, 0)
            time.sleep(0.05)
        os.kill(pid, signal.SIGKILL)
    except ProcessLookupError:
        pass
    unlink(pidfile)


def cold_boot_and_save(args, p, fp):
    for k in ("boot_nor", "boot_emmc"):
        os.makedirs(os.path.dirname(p[k]), exist_ok=True)
    clone(args.nor, p["boot_nor"])
    clone(args.emmc, p["boot_emmc"])
    t0 = time.monotonic()
    console = os.path.join(args.dir, "console-boot.log")
    proc = launch(args, p["boot_nor"], p["boot_emmc"], console, None)
    attempts = wait_ready(args, proc, t0)
    t_ready = time.monotonic() - t0
    log("cold boot: ready after %.1f s (%d probes)" % (t_ready, attempts))

    qmp = Qmp(args.qmp_sock, time.monotonic() + 10)
    os.makedirs(os.path.dirname(p["snap_mig"]), exist_ok=True)
    for k in ("snap_mig", "snap_meta"):
        unlink(p[k])
    t1 = time.monotonic()
    qmp.cmd("stop")
    clone(p["boot_nor"], p["snap_nor"])
    clone(p["boot_emmc"], p["snap_emmc"])
    clone(args.bios, p["snap_bios"])
    shutil.rmtree(p["snap_guest"], ignore_errors=True)
    shutil.copytree(args.guest_files, p["snap_guest"])
    qmp.cmd("migrate", uri="file:%s" % p["snap_mig"])
    while True:
        st = qmp.cmd("query-migrate")
        if st.get("status") == "completed":
            break
        if st.get("status") in ("failed", "cancelled"):
            raise RuntimeError("migration %s: %s" %
                               (st.get("status"), st.get("error-desc")))
        time.sleep(0.1)
    t_save = time.monotonic() - t1
    qmp.cmd("quit")
    qmp.close()
    proc.wait(timeout=30)
    mig_bytes = os.path.getsize(p["snap_mig"])
    meta = dict(fp, cold_boot_ready_s=round(t_ready, 1),
                save_s=round(t_save, 2), mig_bytes=mig_bytes,
                saved_at=time.strftime("%Y-%m-%dT%H:%M:%S%z"))
    with open(p["snap_meta"], "w") as f:
        json.dump(meta, f, indent=1)
    log("saved in %.2f s (%d MiB stream)" % (t_save, mig_bytes >> 20))
    for k in ("boot_nor", "boot_emmc"):
        unlink(p[k])


def restore(args, p):
    for k in ("run_nor", "run_emmc"):
        os.makedirs(os.path.dirname(p[k]), exist_ok=True)
    t0 = time.monotonic()
    clone(p["snap_nor"], p["run_nor"])
    clone(p["snap_emmc"], p["run_emmc"])
    console = os.path.join(args.dir, "console.log")
    proc = launch(args, p["run_nor"], p["run_emmc"], console, p["snap_mig"])
    qmp = Qmp(args.qmp_sock, time.monotonic() + 30)
    while True:
        status = qmp.cmd("query-status")["status"]
        if status != "inmigrate":
            break
        if proc.poll() is not None:
            raise RuntimeError("QEMU exited with %d during restore"
                               % proc.returncode)
        time.sleep(0.05)
    if status in ("paused", "postmigrate", "prelaunch"):
        qmp.cmd("cont")
    elif status != "running":
        raise RuntimeError("unexpected run state after restore: %s" % status)
    t_loaded = time.monotonic() - t0
    qmp.close()
    attempts = wait_ready(args, proc, t0)
    t_ready = time.monotonic() - t0
    log("restore: state loaded %.2f s, ready %.2f s (%d probes)" %
        (t_loaded, t_ready, attempts))
    return proc.pid, t_loaded, t_ready


def cmd_up(args):
    os.makedirs(args.dir, exist_ok=True)
    kill_running(args.dir)
    p = paths(args.dir)
    fp = fingerprint(args)
    have = None
    if os.path.exists(p["snap_meta"]):
        with open(p["snap_meta"]) as f:
            have = json.load(f)
        if {k: have.get(k) for k in fp} != fp:
            log("snapshot inputs changed, cold-booting a new one")
            have = None
    if have is None:
        cold_boot_and_save(args, p, fp)
    pid, t_loaded, t_ready = restore(args, p)
    print(json.dumps({"pid": pid, "qmp_sock": args.qmp_sock,
                      "restored_s": round(t_loaded, 2),
                      "ready_s": round(t_ready, 2)}))


def check_resumable(args, p):
    """The snapshot in --dir, self-contained: its own NOR, eMMC, stage1 and
    guest file copies, so the original input files may be gone.  Raises unless it was
    saved by this exact QEMU binary with this accel and arguments (a migration stream only
    loads into the build that wrote it)."""
    for k in ("snap_meta", "snap_mig", "snap_nor", "snap_emmc", "snap_bios",
              "snap_guest"):
        if not os.path.exists(p[k]):
            raise SystemExit("vcsnap: no complete snapshot in %s (missing %s);"
                             " run 'up' once" % (args.dir, p[k]))
    with open(p["snap_meta"]) as f:
        have = json.load(f)
    want = {"qemu_sha256": sha256(args.qemu), "accel": args.accel,
            "extra": args.extra}
    got = {k: have.get(k) for k in want}
    if got != want:
        raise SystemExit("vcsnap: snapshot was saved with %s, not %s; run 'up'"
                         " to cold-boot a new one" % (got, want))


def cmd_resume(args):
    os.makedirs(args.dir, exist_ok=True)
    kill_running(args.dir)
    p = paths(args.dir)
    check_resumable(args, p)
    args.bios = p["snap_bios"]
    args.guest_files = p["snap_guest"]
    pid, t_loaded, t_ready = restore(args, p)
    print(json.dumps({"pid": pid, "qmp_sock": args.qmp_sock,
                      "restored_s": round(t_loaded, 2),
                      "ready_s": round(t_ready, 2)}))


def cmd_down(args):
    kill_running(args.dir)


def main():
    ap = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    up = sub.add_parser("up", help="restore (or boot, save, restore)")
    up.add_argument("--bios", required=True, help="stage1.bin")
    up.add_argument("--nor", required=True, help="nor.img (cloned)")
    up.add_argument("--emmc", required=True, help="emmc.img (cloned)")
    up.add_argument("--guest-files", required=True,
                    help="directory from build_guest.sh")
    resume = sub.add_parser("resume", help="restore the snapshot in --dir"
                            " from its own copies of the inputs")
    for sp in (up, resume):
        sp.add_argument("--qemu", required=True, help="qemu-system-arm path")
        sp.add_argument("--dir", required=True,
                        help="snapshot and run directory")
        sp.add_argument("--qmp-sock", required=True,
                        help="QMP socket (keep the path under 104 bytes)")
        sp.add_argument("--accel", required=True,
                        help="-accel value, e.g. tcg,thread=multi")
        sp.add_argument("--probe", required=True,
                        help="shell command that succeeds when ready")
        sp.add_argument("--ready-timeout", type=int, required=True,
                        help="seconds to wait for the probe")
    down = sub.add_parser("down", help="kill the QEMU started by up")
    down.add_argument("--dir", required=True)
    argv = sys.argv[1:]
    extra = []
    if "--" in argv:
        at = argv.index("--")
        argv, extra = argv[:at], argv[at + 1:]
    args = ap.parse_args(argv)
    args.extra = extra
    args.dir = os.path.abspath(args.dir)
    {"up": cmd_up, "resume": cmd_resume, "down": cmd_down}[args.cmd](args)


if __name__ == "__main__":
    main()
