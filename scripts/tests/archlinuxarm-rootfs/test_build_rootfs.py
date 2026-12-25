#!/usr/bin/env python3
"""Unit tests for scripts/build_archlinuxarm_rootfs.py.

Run: python3 test_build_rootfs.py  (stdlib unittest, no deps, no network)

A small synthetic tarball laid out like ArchLinuxARM-aarch64-latest.tar.gz
(PAX headers, ./ prefixes, a pacman local database) stands in for the real
600 MB one.
"""

import io
import os
import sys
import tarfile
import tempfile
import unittest
from contextlib import redirect_stdout

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."))
import build_archlinuxarm_rootfs as b  # noqa: E402

REQ = [r for r in b.REQUIRED if r not in ("usr/bin/sh", "etc/pacman.conf", "usr/share/zoneinfo/UTC")]


def make_source(path):
    t = tarfile.open(path, "w:gz", format=tarfile.PAX_FORMAT)

    def d(n):
        i = tarfile.TarInfo("./" + n); i.type = tarfile.DIRTYPE; i.mode = 0o755; t.addfile(i)

    def f(n, data=b"x", mode=0o755):
        i = tarfile.TarInfo("./" + n); i.size = len(data); i.mode = mode
        i.pax_headers = {"SCHILY.xattr.security.capability": "x"}
        t.addfile(i, io.BytesIO(data))

    def link(n, target, hard=False):
        i = tarfile.TarInfo("./" + n); i.type = tarfile.LNKTYPE if hard else tarfile.SYMTYPE
        i.linkname = target; t.addfile(i)

    def pkg(dirn, name, deps, files, provides=()):
        d("var/lib/pacman/local/" + dirn)
        desc = "%%NAME%%\n%s\n\n%%VERSION%%\n1-1\n\n" % name
        if deps:
            desc += "%DEPENDS%\n" + "\n".join(deps) + "\n\n"
        if provides:
            desc += "%PROVIDES%\n" + "\n".join(provides) + "\n\n"
        f("var/lib/pacman/local/%s/desc" % dirn, desc.encode(), 0o644)
        f("var/lib/pacman/local/%s/files" % dirn, ("%FILES%\n" + "\n".join(files) + "\n\n").encode(), 0o644)

    for x in ["boot", "etc", "etc/pacman.d", "etc/pacman.d/gnupg", "etc/ssh", "usr", "usr/bin", "usr/lib",
              "usr/lib/modules", "usr/lib/modules/6.1", "usr/lib/firmware", "usr/share", "usr/share/pacman",
              "usr/share/pacman/keyrings", "usr/share/zoneinfo", "var", "var/lib", "var/lib/pacman",
              "var/lib/pacman/local"]:
        d(x)
    link("bin", "usr/bin")
    for r in REQ:
        f(r)
    link("usr/bin/sh", "bash")
    f("usr/bin/perl5.40", b"perl")
    link("usr/bin/perl", "./usr/bin/perl5.40", hard=True)
    f("boot/Image", b"K" * 100)
    f("usr/lib/modules/6.1/a.ko", b"M" * 100)
    f("usr/lib/firmware/fw.bin", b"F" * 100)
    f("etc/pacman.d/gnupg/trustdb.gpg")
    f("usr/share/zoneinfo/UTC", b"tz")
    link("etc/localtime", "/usr/share/zoneinfo/UTC")
    link("etc/resolv.conf", "/run/systemd/resolve/stub-resolv.conf")
    f("etc/ssh/sshd_config", b"cfg", 0o644)
    f("usr/share/" + "deep/" * 25 + "file.txt", b"long", 0o644)
    dev = tarfile.TarInfo("./dev/null"); dev.type = tarfile.CHRTYPE; t.addfile(dev)
    f("etc/pacman.conf", b"[options]\nHoldPkg = pacman glibc\nArchitecture = auto\nCheckSpace\n"
      b"DownloadUser = alpm\n\nSigLevel = Required DatabaseOptional\n\n[core]\n"
      b"Include = /etc/pacman.d/mirrorlist\n", 0o644)
    pkg("bash-5.2-1", "bash", ["glibc"], ["usr/", "usr/bin/", "usr/bin/bash", "usr/bin/sh"], ["sh"])
    pkg("glibc-2.40-1", "glibc", [], ["usr/", "usr/lib/", "usr/lib/ld-linux-aarch64.so.1"])
    pkg("linux-aarch64-6.1-1", "linux-aarch64", ["coreutils", "kmod", "mkinitcpio>=0.7"],
        ["boot/", "boot/Image", "usr/", "usr/lib/", "usr/lib/modules/", "usr/lib/modules/6.1/",
         "usr/lib/modules/6.1/a.ko"])
    pkg("linux-firmware-1-1", "linux-firmware", [], ["usr/", "usr/lib/", "usr/lib/firmware/", "usr/lib/firmware/fw.bin"])
    pkg("mkinitcpio-39-1", "mkinitcpio", ["bash"], ["usr/", "usr/bin/"])
    pkg("openssh-9-1", "openssh", ["glibc"], ["etc/", "etc/ssh/", "etc/ssh/sshd_config"])
    pkg("sshfs-3-1", "sshfs", ["openssh>=8"], ["usr/", "usr/bin/"])
    pkg("tzdata-2025a-1", "tzdata", [], ["usr/", "usr/share/", "usr/share/zoneinfo/", "usr/share/zoneinfo/UTC"])
    pkg("ca-certificates-utils-20240618-1", "ca-certificates-utils", ["p11-kit"],
        ["usr/", "usr/bin/", "usr/bin/update-ca-trust"])
    pkg("p11-kit-0.25-1", "p11-kit", [], ["usr/", "usr/bin/", "usr/bin/trust"])
    t.close()


class BuildRootfsTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        src = os.path.join(cls.tmp.name, "src.tar.gz")
        cls.out = os.path.join(cls.tmp.name, "out.tar.gz")
        make_source(src)
        with redirect_stdout(io.StringIO()):
            cls.removed, _ = b.build(src, cls.out)
        with tarfile.open(cls.out) as t:
            cls.members = {m.name: m for m in t.getmembers()}
            cls.pacman_conf = t.extractfile("etc/pacman.conf").read().decode()

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def test_kernel_firmware_and_their_only_dependents_are_removed(self):
        self.assertEqual({"linux-aarch64", "linux-firmware", "mkinitcpio"}, set(self.removed))
        for gone in ["boot/Image", "usr/lib/modules/6.1/a.ko", "usr/lib/firmware/fw.bin",
                     "var/lib/pacman/local/linux-aarch64-6.1-1/desc", "var/lib/pacman/local/mkinitcpio-39-1"]:
            self.assertNotIn(gone, self.members)

    def test_a_candidate_another_package_depends_on_stays(self):
        self.assertIn("etc/ssh/sshd_config", self.members)
        self.assertIn("var/lib/pacman/local/openssh-9-1/desc", self.members)

    def test_shared_directories_stay(self):
        for kept in ["usr", "usr/lib", "usr/bin"]:
            self.assertIn(kept, self.members)

    def test_pacman_conf_is_set_up_for_proot(self):
        lines = [l.split("#")[0].strip() for l in self.pacman_conf.splitlines()]
        self.assertIn("DisableSandbox", lines)
        self.assertNotIn("CheckSpace", lines)
        self.assertNotIn("DownloadUser = alpm", lines)
        options = self.pacman_conf.split("[core]")[0]
        self.assertIn("DisableSandbox", options)

    def test_links_and_names(self):
        m = self.members
        self.assertEqual("usr/bin", m["bin"].linkname)
        self.assertEqual("../usr/share/zoneinfo/UTC", m["etc/localtime"].linkname)
        self.assertTrue(m["usr/bin/perl"].islnk())
        self.assertEqual("usr/bin/perl5.40", m["usr/bin/perl"].linkname)
        self.assertIn("usr/share/" + "deep/" * 25 + "file.txt", m)
        self.assertFalse(any(n.startswith("./") for n in m))

    def test_generated_and_host_files_are_dropped(self):
        for gone in ["etc/resolv.conf", "etc/pacman.d/gnupg", "etc/pacman.d/gnupg/trustdb.gpg", "dev/null"]:
            self.assertNotIn(gone, self.members)

    def test_owners_and_pax_records_are_reset(self):
        for m in self.members.values():
            self.assertEqual((0, 0), (m.uid, m.gid))
            self.assertEqual({}, m.pax_headers)

    def test_tzdata_and_trust_store_packages_are_never_removed(self):
        with tempfile.TemporaryDirectory() as d:
            src = os.path.join(d, "s.tar.gz")
            out = os.path.join(d, "o.tar.gz")
            make_source(src)
            with redirect_stdout(io.StringIO()):
                removed, written = b.build(src, out, extra_remove=["tzdata", "ca-certificates*", "p11-kit", "sshfs"])
            self.assertIn("sshfs", removed)
            for name in ["tzdata", "ca-certificates-utils", "p11-kit"]:
                self.assertNotIn(name, removed)
            for path in ["usr/share/zoneinfo/UTC", "usr/bin/update-ca-trust", "usr/bin/trust"]:
                self.assertIn(path, written)

    def test_missing_required_path_fails(self):
        with tempfile.TemporaryDirectory() as d:
            src = os.path.join(d, "s.tar.gz")
            with tarfile.open(src, "w:gz") as t:
                i = tarfile.TarInfo("var/lib/pacman/local/glibc-1/desc")
                data = b"%NAME%\nglibc\n\n"
                i.size = len(data); t.addfile(i, io.BytesIO(data))
            with redirect_stdout(io.StringIO()), self.assertRaises(SystemExit):
                b.build(src, os.path.join(d, "o.tar.gz"))
            self.assertFalse(os.path.exists(os.path.join(d, "o.tar.gz")))


if __name__ == "__main__":
    unittest.main()
