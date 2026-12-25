#!/usr/bin/env python3
"""
Build the Android sandbox rootfs from the official Arch Linux ARM aarch64
tarball.

The official tarball (ArchLinuxARM-aarch64-latest.tar.gz) is a full install
for a real board: it carries the kernel, its modules, linux-firmware and
boot/network daemons. Under PRoot none of that can run, and it is most of the
size. This script copies the tarball to a new .tar.gz, leaving out the files
of those packages, and adjusts what PRoot needs:

  * Packages are removed the way `pacman -R` would: their files (as listed in
    /var/lib/pacman/local/<pkg>/files) and their local database entry are
    dropped, except paths another kept package also owns. A candidate that a
    kept package still depends on is kept, so the pacman database stays
    consistent (`pacman -Qk` / `-Dk` see no broken dependencies).
  * tzdata, ca-certificates* and p11-kit are never removed (PROTECTED): the
    app syncs /etc/localtime to the phone's zone and adds the phone's user CA
    certificates as trust anchors.
  * /boot contents, kernel modules and firmware left behind are dropped.
  * /etc/pacman.conf: DownloadUser is commented out, DisableSandbox is set
    (pacman's download sandbox calls setuid/landlock, which fail under
    PRoot on Android) and CheckSpace is commented out (statvfs on PRoot's
    mount table is meaningless).
  * /etc/resolv.conf is dropped (the app writes it), an initialised pacman
    keyring is dropped (each install creates its own on first pacman run).
  * Absolute symlinks are rewritten as relative ones, so host-side code that
    reads files of the rootfs never follows a link out of it.
  * Owners are set to root, extended attributes and PAX records are dropped;
    the archive is written in GNU tar format (the app's extractor reads
    ustar, GNU long names and PAX).

Only the Python standard library is used, and no file is extracted to disk,
so this runs the same on Linux, macOS, WSL and MSYS2.

Usage:
  build_archlinuxarm_rootfs.py SOURCE.tar.gz OUTPUT.tar.gz [--keep PKG ...] [--remove PKG ...]
"""

import argparse
import fnmatch
import gzip
import io
import os
import posixpath
import sys
import tarfile

# Packages removed when present (fnmatch patterns). Anything here that a
# kept package depends on stays.
REMOVE_CANDIDATES = [
    "linux-aarch64", "linux-aarch64-*", "linux-firmware", "linux-firmware-*",
    "mkinitcpio", "mkinitcpio-*", "firmware-*", "raspberrypi-*", "uboot-*",
    "haveged", "dhcpcd", "netctl", "openssh", "wpa_supplicant", "wireless_tools",
    "iw", "crda", "wireless-regdb", "ifplugd", "efibootmgr", "grub",
    "btrfs-progs", "xfsprogs", "jfsutils", "reiserfsprogs", "mdadm", "lvm2",
    "cryptsetup", "dosfstools", "net-tools",
]

# Packages never removed, even when a --remove pattern matches them: the app
# relies on them at runtime. tzdata: the guest's /etc/localtime follows the
# phone's zone (GuestTimezone.kt). ca-certificates*, p11-kit: the phone's user
# CAs go in as trust anchors and update-ca-trust rebuilds the bundle
# (GuestCaCertificates.kt).
PROTECTED = ["tzdata", "ca-certificates", "ca-certificates-*", "p11-kit"]

# Paths dropped whoever owns them (prefix match on the normalised name).
DROP_PREFIXES = [
    "boot/",
    "usr/lib/modules/",
    "usr/lib/firmware/",
    "etc/pacman.d/gnupg/",
    "var/cache/pacman/pkg/",
    "var/lib/pacman/sync/",
    "var/log/journal/",
]
DROP_EXACT = {"etc/resolv.conf", "etc/pacman.d/gnupg"}

# Files the app relies on; the build fails if one is missing.
REQUIRED = [
    "usr/bin/bash", "usr/bin/sh", "usr/bin/rm", "usr/bin/setsid", "usr/bin/ps",
    "usr/bin/awk", "usr/bin/base64", "usr/bin/stty", "usr/bin/pacman",
    "usr/bin/pacman-key", "usr/bin/gpg", "usr/bin/curl", "usr/lib/ld-linux-aarch64.so.1",
    "etc/pacman.conf", "etc/pacman.d/mirrorlist", "usr/share/pacman/keyrings/archlinuxarm.gpg",
    "usr/share/zoneinfo/UTC", "usr/bin/update-ca-trust", "usr/bin/trust",
]

LOCAL_DB = "var/lib/pacman/local/"


def norm(name):
    """Archive path without ./ or leading /, '' for the root."""
    return "/".join(p for p in name.split("/") if p not in ("", "."))


def strip_version(dep):
    for i, c in enumerate(dep):
        if c in "<>=":
            return dep[:i]
    return dep


def parse_sections(text):
    """pacman desc/files format: %KEY% then values, blank line ends."""
    out, key = {}, None
    for line in text.splitlines():
        if line.startswith("%") and line.endswith("%") and len(line) > 2:
            key = line[1:-1]
            out.setdefault(key, [])
        elif line == "":
            key = None
        elif key is not None:
            out[key].append(line)
    return out


class Package:
    def __init__(self, dirname):
        self.dirname = dirname  # e.g. bash-5.2.037-1
        self.name = None
        self.depends = []
        self.provides = []
        self.files = []

    def names(self):
        return {self.name} | {strip_version(p) for p in self.provides}


def read_local_db(source):
    """Pass 1: the pacman local database inside the tarball."""
    pkgs = {}
    with tarfile.open(source, "r|*") as tf:
        for m in tf:
            n = norm(m.name)
            if not n.startswith(LOCAL_DB) or not m.isfile():
                continue
            rest = n[len(LOCAL_DB):].split("/")
            if len(rest) != 2 or rest[1] not in ("desc", "files"):
                continue
            text = tf.extractfile(m).read().decode("utf-8", "replace")
            pkg = pkgs.setdefault(rest[0], Package(rest[0]))
            sec = parse_sections(text)
            if rest[1] == "desc":
                pkg.name = (sec.get("NAME") or [rest[0]])[0]
                pkg.depends = [strip_version(d) for d in sec.get("DEPENDS", [])]
                pkg.provides = sec.get("PROVIDES", [])
            else:
                pkg.files = [norm(f) for f in sec.get("FILES", [])]
    return {p.name: p for p in pkgs.values() if p.name}


def plan_removal(pkgs, extra_remove, keep):
    patterns = REMOVE_CANDIDATES + list(extra_remove)
    removed = {n for n in pkgs if any(fnmatch.fnmatchcase(n, p) for p in patterns) and n not in keep
               and not any(fnmatch.fnmatchcase(n, p) for p in PROTECTED)}
    kept_for_deps = {}
    changed = True
    while changed:
        changed = False
        kept = [p for n, p in pkgs.items() if n not in removed]
        satisfied = set()
        for p in kept:
            satisfied |= p.names()
        for n in sorted(removed):
            names = pkgs[n].names()
            for k in kept:
                need = [d for d in k.depends if d in names and d not in satisfied]
                if need:
                    removed.discard(n)
                    kept_for_deps[n] = k.name
                    changed = True
                    break
            if changed:
                break
    return removed, kept_for_deps


def fix_pacman_conf(text):
    out, saw_sandbox, in_options = [], False, False
    for line in text.splitlines():
        s = line.strip()
        if s.startswith("[") and s.endswith("]"):
            if in_options and not saw_sandbox:
                at = len(out)
                while at > 0 and out[at - 1].strip() == "":
                    at -= 1
                out[at:at] = ["DisableSandbox   # Minis: pacman's download sandbox (setuid, landlock) fails under PRoot"]
                saw_sandbox = True
            in_options = s == "[options]"
        bare = s.lstrip("#").strip()
        if bare.startswith("DownloadUser") and not s.startswith("#"):
            out.append("#" + line + "   # Minis: pacman cannot switch users under PRoot")
            continue
        if bare == "CheckSpace" and not s.startswith("#"):
            out.append("#CheckSpace   # Minis: free-space check is meaningless under PRoot")
            continue
        if bare == "DisableSandbox":
            saw_sandbox = True
            out.append("DisableSandbox")
            continue
        out.append(line)
    if not saw_sandbox:
        out.append("[options]")
        out.append("DisableSandbox")
    return "\n".join(out) + "\n"


def relative_link(member_name, target):
    if not target.startswith("/"):
        return target
    rel = posixpath.relpath(norm(target) or ".", posixpath.dirname(member_name) or ".")
    return rel


def build(source, output, extra_remove=(), keep=()):
    pkgs = read_local_db(source)
    if not pkgs:
        raise SystemExit("error: no pacman local database found in %s" % source)
    removed, kept_for_deps = plan_removal(pkgs, extra_remove, set(keep))

    kept_paths = set()
    for n, p in pkgs.items():
        if n not in removed:
            kept_paths.update(p.files)
    drop = set()
    for n in removed:
        for f in pkgs[n].files:
            if f not in kept_paths:
                drop.add(f)
        drop.add(LOCAL_DB + pkgs[n].dirname)
    removed_dirs = [LOCAL_DB + pkgs[n].dirname + "/" for n in removed]

    def dropped(n):
        if n in drop or n in DROP_EXACT:
            return True
        # Strictly inside a dropped prefix (the prefix dir itself stays).
        if any((n + "/").startswith(p) and n + "/" != p for p in DROP_PREFIXES):
            return True
        return any(n.startswith(d) for d in removed_dirs)

    written, dropped_count, seen = set(), 0, set()
    kept_bytes = dropped_bytes = 0
    tmp = output + ".partial"
    with tarfile.open(source, "r|*") as src, \
            open(tmp, "wb") as raw, \
            gzip.GzipFile(filename="", mode="wb", fileobj=raw, compresslevel=9, mtime=0) as gz, \
            tarfile.open(fileobj=gz, mode="w|", format=tarfile.GNU_FORMAT) as dst:
        for m in src:
            n = norm(m.name)
            if not n or n in seen:
                continue
            if dropped(n):
                dropped_count += 1
                dropped_bytes += m.size if m.isfile() else 0
                continue
            seen.add(n)
            info = tarfile.TarInfo(n)
            info.mode = m.mode
            info.mtime = m.mtime
            info.uid = info.gid = 0
            info.uname = info.gname = "root"
            data = None
            if m.isfile():
                info.type = tarfile.REGTYPE
                info.size = m.size
                f = src.extractfile(m)
                if n == "etc/pacman.conf":
                    text = fix_pacman_conf(f.read().decode("utf-8"))
                    payload = text.encode("utf-8")
                    info.size = len(payload)
                    data = io.BytesIO(payload)
                else:
                    data = f
                kept_bytes += info.size
            elif m.isdir():
                info.type = tarfile.DIRTYPE
            elif m.issym():
                info.type = tarfile.SYMTYPE
                info.linkname = relative_link(n, m.linkname)
            elif m.islnk():
                target = norm(m.linkname)
                if target not in written:
                    # Its target was dropped; nothing to link to.
                    dropped_count += 1
                    continue
                info.type = tarfile.LNKTYPE
                info.linkname = target
            else:
                # Device nodes, FIFOs: PRoot binds the host /dev.
                dropped_count += 1
                continue
            dst.addfile(info, data)
            written.add(n)
    os.replace(tmp, output)

    missing = [r for r in REQUIRED if r not in written]
    print("Removed packages (%d): %s" % (len(removed), ", ".join(sorted(removed)) or "none"))
    for n, by in sorted(kept_for_deps.items()):
        print("Kept %s: %s depends on it" % (n, by))
    print("Entries written: %d, dropped: %d" % (len(written), dropped_count))
    print("File bytes kept: %.1f MiB, dropped: %.1f MiB" % (kept_bytes / 2**20, dropped_bytes / 2**20))
    if missing:
        os.remove(output)
        raise SystemExit("error: the rootfs is missing required paths: " + ", ".join(missing))
    return removed, written


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("source")
    ap.add_argument("output")
    ap.add_argument("--remove", action="append", default=[], help="also remove this package (fnmatch pattern)")
    ap.add_argument("--keep", action="append", default=[], help="never remove this package")
    a = ap.parse_args(argv)
    build(a.source, a.output, a.remove, a.keep)


if __name__ == "__main__":
    main()
