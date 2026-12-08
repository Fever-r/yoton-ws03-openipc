#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Unit tests for ws03_flasher.

Everything here is host-only: no camera, no serial port, no SD card, no network.
A stateful `MockUboot` stands in for the console and a temporary directory
stands in for the card, so every gate and every phase can be exercised
deterministically.

MIT License -- Copyright (c) 2026 Fever-r and the yoton-ws03-openipc contributors
"""

from __future__ import annotations

import contextlib
import hashlib
import io
import json
import pathlib
import re
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

HERE = pathlib.Path(__file__).resolve()
SCRIPT = HERE.parents[1] / "ws03_flasher.py"
sys.path.insert(0, str(HERE.parents[1]))

import ws03_flasher as wf  # noqa: E402  (path is set up immediately above)


# --------------------------------------------------------------------------
# helpers
# --------------------------------------------------------------------------

def run_cli(argv, mock=None, clock=None, secret_provider=None):
    out, err = io.StringIO(), io.StringIO()
    code = wf.main(
        argv,
        transport_factory=(lambda _run: mock) if mock is not None else None,
        clock=clock,
        secret_provider=secret_provider,
        out=out,
        err=err,
    )
    return code, out.getvalue(), err.getvalue()


def cli_args(fixture, phase, *extra):
    return [
        phase, "--json",
        "--manifest", str(fixture.manifest_path),
        "--sd-dir", str(fixture.sd_dir),
        "--backup-dir", str(fixture.backup_dir),
        "--state-file", str(fixture.state_file),
    ] + list(extra)


def state_of(fixture):
    return json.loads(fixture.state_file.read_text(encoding="utf-8"))


def backup_token(fixture):
    try:
        return state_of(fixture)["backup"]["sha256"][:16]
    except (FileNotFoundError, KeyError):
        return None


class Sandbox:
    """A fixture with a single persistent mock, driven phase by phase."""

    def __init__(self, **kwargs):
        self._tmp = tempfile.TemporaryDirectory()
        self.root = pathlib.Path(self._tmp.name)
        self.fx = wf.build_fixtures(self.root, **kwargs)
        self.mock_kwargs = {}
        self.mock = None

    def start(self, **mock_kwargs):
        self.mock = self.fx.make_mock(**mock_kwargs)
        return self

    def phase(self, name, **overrides):
        return self.fx.run(name, mock=self.mock, **overrides)

    def prepare(self):
        for phase in ("check-env", "backup", "ramtest"):
            report, code = self.phase(phase)
            if code != 0:
                raise AssertionError("%s failed: %s" % (phase, report["blockers"]))
            if phase == "backup":
                report, code = self.backup_host()
                if code != 0:
                    raise AssertionError("backup host stage failed: %s" % report["blockers"])
        return self

    def backup_host(self):
        return self.phase("backup", verify_file=self.fx.sd_dir / state_of(self.fx)["backup"]["name"])

    def flash(self, **overrides):
        overrides.setdefault("accept_manifest", self.fx.manifest.sha256)
        overrides.setdefault("confirm_backup_sha256", backup_token(self.fx))
        return self.phase("flash", **overrides)

    def close(self):
        self._tmp.cleanup()

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()
        return False


class SandboxCase(unittest.TestCase):
    def sandbox(self, **kwargs):
        box = Sandbox(**kwargs)
        self.addCleanup(box.close)
        return box.start()


# --------------------------------------------------------------------------
# R9: the guard
# --------------------------------------------------------------------------

FORBIDDEN_LINES = [
    "saveenv",
    "env save",
    "setenv bootcmd run mmc",
    "sf write 0x80008000 0x50000 0x1000",
    "mtd write /tmp/x kernel",
    "mtd erase rootfs_data",
    "nand erase 0 0x1000",
    "flash_erase /dev/mtd2 0 1",
    "flashcp /tmp/x /dev/mtd2",
    "dd if=/tmp/x of=/dev/mtd1",
    "gvsdupdate",
    "exit",
    "poweroff",
    "halt",
    "reboot",
    "usb start",
    "tftp 0x80000000 image.bin",
    "dhcp",
    "mw 0x80000000 0 4",
    "cp 0x80000000 0x81000000 0x100",
    "go 0x80000000",
    "boot",
    "akv130Lall.bin",
    "bc_restore_other_unit.bin",
]


class TestGuard(SandboxCase):
    def setUp(self):
        self.box = self.sandbox()
        self.manifest = self.box.fx.manifest

    def test_forbidden_refused_in_every_phase(self):
        for phase in ("backup", "ramtest", "flash", "verify"):
            guard = wf.Guard(phase, self.manifest)
            for line in FORBIDDEN_LINES:
                with self.subTest(phase=phase, line=line):
                    with self.assertRaises(wf.Refused):
                        guard.check(line)

    def test_chaining_and_substitution_refused(self):
        guard = wf.Guard("flash", self.manifest)
        for line in ("mmc rescan; reset",
                     "sf probe 0 && reset",
                     "crc32 0x80000000 0x40000 | tee",
                     "fatload mmc 0:1 0x80000000 `echo x`",
                     "crc32 0x80000000 $(echo 0x10)"):
            with self.subTest(line=line):
                with self.assertRaises(wf.Refused):
                    guard.check(line)

    def test_address_floor_is_hard(self):
        guard = wf.Guard("flash", self.manifest)
        for line in ("sf update 0x80008000 0x0 0x1000",
                     "sf update 0x80008000 0x4ffff 0x1000",
                     "sf update 0x80008000 0x40000 0x1000",
                     "sf erase 0x0 0x10000",
                     "sf erase 0x4ffff 0x1000"):
            with self.subTest(line=line):
                with self.assertRaises(wf.Refused):
                    guard.check(line)

    def test_floor_matches_the_constant(self):
        self.assertEqual(wf.FLASH_FLOOR, 0x50000)
        self.assertEqual(wf.BOOT_REGION_LEN, 0x40000)
        self.assertEqual(wf.FLASH_SIZE, 8388608)

    def test_read_only_phases_have_no_write(self):
        for phase in ("backup", "ramtest", "verify"):
            guard = wf.Guard(phase, self.manifest)
            for line in ("sf update 0x80008000 0x50000 0x40000",
                         "sf erase 0x750000 0xb0000",
                         "reset"):
                with self.subTest(phase=phase, line=line):
                    with self.assertRaises(wf.Refused):
                        guard.check(line)

    def test_writes_only_in_flash_phase(self):
        for phase in wf.PHASES:
            if phase == "flash":
                continue
            with self.subTest(phase=phase):
                with self.assertRaises(wf.Refused):
                    wf.Guard(phase, self.manifest).check(
                        "sf update 0x80008000 0x50000 0x40000")

    def test_manifest_region_membership(self):
        guard = wf.Guard("flash", self.manifest)
        kernel, rootfs = self.manifest.write_regions
        with self.assertRaises(wf.Refused):
            guard.check("sf update 0x80008000 0x700000 0x40000")
        with self.assertRaises(wf.Refused):
            guard.check("sf update %s %s %s"
                        % (wf.hx(kernel.load_addr), wf.hx(rootfs.offset),
                           wf.hx(kernel.length)))
        with self.assertRaises(wf.Refused):
            guard.check("sf update 0x80008000 %s %s"
                        % (wf.hx(kernel.offset), wf.hx(kernel.length + 4)))

    def test_erase_is_overlay_only(self):
        guard = wf.Guard("flash", self.manifest)
        with self.assertRaises(wf.Refused):
            guard.check("sf erase 0x750000 0xc0000")
        with self.assertRaises(wf.Refused):
            guard.check("sf erase 0x740000 0xb0000")
        self.assertEqual(guard.check("sf erase 0x750000 0xb0000"),
                         "sf erase 0x750000 0xb0000")

    def test_ceiling(self):
        guard = wf.Guard("flash", self.manifest)
        with self.assertRaises(wf.Refused):
            guard.check("sf read 0x83800000 0x7f0000 0x20000")
        with self.assertRaises(wf.Refused):
            guard.check("sf erase 0x7f0000 0x20000")

    def test_valid_sequence_accepted(self):
        guard = wf.Guard("flash", self.manifest)
        kernel, rootfs = self.manifest.write_regions
        for line in (
            "mmc rescan",
            "bdinfo",
            "help sf",
            "sf probe 0",
            "fatls mmc 0:1",
            "sf read 0x83800000 0x0 0x40000",
            "fatload mmc 0:1 %s %s" % (wf.hx(kernel.load_addr), kernel.file),
            "crc32 %s %s" % (wf.hx(kernel.load_addr), wf.hx(kernel.length)),
            "sf update %s %s %s" % (wf.hx(kernel.load_addr),
                                    wf.hx(kernel.offset), wf.hx(kernel.length)),
            "sf update %s %s %s" % (wf.hx(rootfs.load_addr),
                                    wf.hx(rootfs.offset), wf.hx(rootfs.length)),
            "fatwrite mmc 0:1 0x83000000 backup.bin 0x800000",
            "bootm 0x80007fc0 - 0x81300000",
            "reset",
        ):
            with self.subTest(line=line):
                self.assertEqual(guard.check(line), line)

    def test_typos_are_not_on_the_whitelist(self):
        guard = wf.Guard("flash", self.manifest)
        for line in ("sf probe 1", "sf probe", "SF probe 0",
                     "fatload mmc 0:1 0x80008000 ../evil",
                     "fatload mmc 0:1 0x80008000 a b",
                     "crc32 0x80000000",
                     "reset now"):
            with self.subTest(line=line):
                with self.assertRaises(wf.Refused):
                    guard.check(line)

    def test_secret_in_a_line_is_refused(self):
        guard = wf.Guard("backup", self.manifest, secret="hunter2-hunter2")
        with self.assertRaises(wf.Refused):
            guard.check("crc32 0x80000000 0x40000 hunter2-hunter2")

    def test_newline_injection(self):
        guard = wf.Guard("flash", self.manifest)
        with self.assertRaises(wf.Refused):
            guard.check("mmc rescan\nreset")


# --------------------------------------------------------------------------
# manifest validation
# --------------------------------------------------------------------------

class TestManifest(SandboxCase):
    def test_good_manifest(self):
        box = self.sandbox()
        manifest = box.fx.manifest
        self.assertTrue(manifest.accepted())
        self.assertEqual([r.name for r in manifest.write_regions], ["kernel", "rootfs"])
        self.assertEqual(manifest.overlay_range(), (0x750000, 0xB0000))
        self.assertEqual(manifest.write_ranges(),
                         [(0x50000, 0x40000), (0x250000, 0x80000)])
        self.assertEqual(len(manifest.ram), 3)
        self.assertEqual(manifest.sha256, hashlib.sha256(manifest.raw).hexdigest())

    def _reject(self, mutate, needle):
        with tempfile.TemporaryDirectory() as tmp:
            with self.assertRaises(wf.Refused) as caught:
                wf.build_fixtures(tmp, overwrite=mutate)
        self.assertIn(needle, str(caught.exception).lower())

    def test_reject_bad_schema(self):
        self._reject(lambda d: d.pop("schema"), "schema")

    def test_reject_bad_sha256(self):
        self._reject(lambda d: d["regions"][0].__setitem__("sha256", "0" * 63), "sha256")

    def test_reject_bad_crc32(self):
        self._reject(lambda d: d["regions"][0].__setitem__("crc32", "zzzzzzzz"), "crc32")

    def test_reject_length_not_hex_of_size(self):
        self._reject(lambda d: d["regions"][0].__setitem__("length", wf.hx(0x1234)),
                     "hex form")

    def test_reject_offset_below_floor(self):
        self._reject(lambda d: d["regions"][0].__setitem__("offset", wf.hx(0x40000)),
                     "floor")

    def test_reject_overlap(self):
        def mutate(doc):
            doc["regions"][1]["offset"] = wf.hx(0x60000)
            doc["regions"][1]["length"] = wf.hx(0x80000)
        self._reject(mutate, "overlap")

    def test_reject_past_end_of_flash(self):
        def mutate(doc):
            doc["regions"][1]["length"] = wf.hx(0x800000)
            doc["regions"][1]["size"] = 0x800000
        self._reject(mutate, "past the end")

    def test_reject_unknown_sensor(self):
        self._reject(lambda d: d.__setitem__(
            "sensors", [{"name": "sc2331", "chip_id": "0x9c41"}]), "not supported")

    def test_reject_wrong_flash_size(self):
        self._reject(lambda d: d["flash"].__setitem__("size", 0x400000), "8 mib")

    def test_reject_vendor_filename(self):
        self._reject(lambda d: d["regions"][0].__setitem__("file", "akv130Lall.bin"),
                     "auto-updater")

    def test_reject_two_erase_regions(self):
        self._reject(lambda d: d["regions"].append(
            {"name": "overlay2", "erase": True,
             "offset": wf.hx(0x780000), "length": wf.hx(0x1000)}), "not allowed")

    def test_reject_missing_ram_image(self):
        self._reject(lambda d: d["ram"].pop(), "exactly three")

    def test_reject_duplicate_ram_address(self):
        self._reject(lambda d: d["ram"][1].__setitem__(
            "load_addr", d["ram"][0]["load_addr"]), "share a load address")

    def test_reject_missing_kernel(self):
        def mutate(doc):
            doc["regions"][0]["name"] = "boot"
        self._reject(mutate, "kernel")

    def test_manifest_without_boot_marker(self):
        self._reject(lambda d: d.pop("boot"), "boot.marker")

    def test_file_sizes_cover_every_image(self):
        box = self.sandbox()
        sizes = box.fx.manifest.file_sizes()
        self.assertEqual(len(sizes), 5)
        self.assertIn("uImage.ak3918av130", sizes)


# --------------------------------------------------------------------------
# redaction
# --------------------------------------------------------------------------

class TestRedaction(unittest.TestCase):
    def test_password_masked(self):
        red = wf.Redactor(["correct-horse"])
        self.assertEqual(red.redact("pw=correct-horse here"), "pw=[REDACTED] here")

    def test_full_mac_masked(self):
        red = wf.Redactor()
        mac = wf.derive_mac(1)
        masked = red.redact("unit " + mac)
        self.assertNotIn(mac, masked)
        self.assertIn("xx:xx:xx", masked)
        self.assertTrue(masked.startswith("unit " + mac[:8]))

    def test_sha512_crypt_masked(self):
        red = wf.Redactor()
        marker = "$" + "6" + "$"          # assembled: never store a credential-shaped literal
        sample = "root:" + marker + "abcdefgh$1234567890:19000:0:99999:7:::"
        out = red.redact(sample)
        self.assertNotIn(marker, out)
        self.assertNotIn("abcdefgh$1234567890", out)

    def test_key_value_masked(self):
        red = wf.Redactor()
        self.assertNotIn("s3cret-value", red.redact("password=s3cret-value"))
        self.assertNotIn("abc123xyz", red.redact("token: abc123xyz"))

    def test_assert_clean_raises(self):
        red = wf.Redactor(["long-enough-secret"])
        with self.assertRaises(wf.HardwareError):
            red.assert_clean("the value long-enough-secret leaked")
        red.assert_clean("nothing to see")

    def test_short_values_are_also_masked(self):
        red = wf.Redactor(["ab"])
        self.assertNotIn("ab", red.redact("echo ab"))


# --------------------------------------------------------------------------
# check-env
# --------------------------------------------------------------------------

class TestCheckEnv(SandboxCase):
    def test_ok_with_manifest_and_card(self):
        box = self.sandbox()
        report, code = box.phase("check-env")
        self.assertEqual(code, 0, report["blockers"])
        self.assertTrue(report["ok"])
        self.assertEqual(report["verdict"], "PASS")
        ids = {c["id"] for c in report["checks"]}
        for required in ("host.python", "manifest.schema", "manifest.sha256",
                         "card.present", "state.writable"):
            self.assertIn(required, ids)
        self.assertEqual(report["next_action"]["phase"], "backup")

    def test_missing_manifest_is_a_blocker(self):
        box = self.sandbox()
        report, code = box.fx.run("check-env", manifest=None, sd_dir=box.fx.sd_dir)
        self.assertEqual(code, wf.EXIT_REFUSED)
        self.assertTrue(any("manifest" in b for b in report["blockers"]))

    def test_bad_manifest_refused(self):
        box = self.sandbox()
        box.fx.manifest_path.write_text("{}", encoding="utf-8")
        report, code = box.phase("check-env")
        self.assertEqual(code, wf.EXIT_REFUSED)
        self.assertEqual(report["verdict"], "REFUSED")

    def test_missing_card_is_a_blocker(self):
        box = self.sandbox()
        report, code = box.fx.run("check-env", sd_dir=box.root / "nope")
        self.assertEqual(code, wf.EXIT_REFUSED)
        self.assertTrue(any("card" in b for b in report["blockers"]))

    def test_vendor_file_on_card_is_a_blocker(self):
        box = self.sandbox()
        (box.fx.sd_dir / "akv130Lall.bin").write_bytes(b"x")
        report, code = box.phase("check-env")
        self.assertEqual(code, wf.EXIT_REFUSED)
        self.assertTrue(any("card.safety" in b for b in report["blockers"]))

    def test_foreign_restore_slice_is_a_blocker(self):
        box = self.sandbox()
        (box.fx.sd_dir / "bc_restore_otherthing.bin").write_bytes(b"x")
        report, code = box.phase("check-env")
        self.assertEqual(code, wf.EXIT_REFUSED)

    def test_own_restore_slice_allowed_at_flash_only(self):
        box = self.sandbox()
        # check-env has no unit yet, so a restore slice is still a hazard there
        (box.fx.sd_dir / "bc_restore_whatever.bin").write_bytes(b"x")
        report, _code = box.phase("check-env")
        self.assertTrue(any("card.safety" in b for b in report["blockers"]))

    def test_fat32_subdirectory_is_not_a_blocker(self):
        box = self.sandbox()
        report, code = box.phase("check-env")
        self.assertEqual(code, 0, report["blockers"])

    def test_card_image_hash_mismatch(self):
        box = self.sandbox()
        target = box.fx.sd_dir / "uImage.ak3918av130"
        data = bytearray(target.read_bytes())
        data[0] ^= 0xFF
        target.write_bytes(bytes(data))
        report, code = box.phase("check-env")
        self.assertEqual(code, wf.EXIT_REFUSED)
        self.assertTrue(any("card.image" in b for b in report["blockers"]))

    def test_next_action_command_is_copyable(self):
        box = self.sandbox()
        report, _ = box.phase("check-env")
        self.assertIn("backup", report["next_action"]["command"])
        self.assertIn("--manifest", report["next_action"]["command"])


# --------------------------------------------------------------------------
# end-to-end happy path
# --------------------------------------------------------------------------

class TestHappyPath(SandboxCase):
    def test_full_flow(self):
        box = self.sandbox()
        box.fx.make_mock(sensor_chip="0xdc42")
        box.mock = box.fx.uboot
        for phase, expected_next in (("check-env", "backup"), ("backup", "backup"),
                                     ("ramtest", "flash")):
            report, code = box.phase(phase)
            self.assertEqual(code, 0, "%s: %s" % (phase, report["blockers"]))
            self.assertEqual(report["schema"], wf.SCHEMA)
            self.assertEqual(report["next_action"]["phase"], expected_next)
            if phase == "backup":
                self.assertFalse(state_of(box.fx)["backup"]["verified_host"])
                before = list(box.mock.lines)
                report, code = box.backup_host()
                self.assertEqual(code, 0, report["blockers"])
                self.assertEqual(report["next_action"]["phase"], "ramtest")
                self.assertEqual(before, box.mock.lines)

        report, code = box.flash()
        self.assertEqual(code, 0, report["blockers"])
        self.assertEqual(report["next_action"]["phase"], "verify")

        report, code = box.phase("verify")
        self.assertEqual(code, 0, report["blockers"])
        self.assertIsNone(report["next_action"])
        self.assertEqual(report["verdict"], "PASS")

        payload = state_of(box.fx)
        self.assertTrue(payload["backup"]["verified_host"])
        self.assertEqual(payload["backup"]["size"], wf.FLASH_SIZE)
        self.assertEqual(payload["ramtest"]["sensor"], "sc4336")
        self.assertEqual(payload["ramtest"]["chip_id"], "0xdc42")
        self.assertTrue(payload["flash"]["ok"])
        self.assertTrue(payload["verify"]["ok"])
        self.assertEqual(payload["flash"]["regions"], ["kernel", "rootfs", "overlay"])

    def test_backup_artifact(self):
        box = self.sandbox()
        box.prepare()
        backup = state_of(box.fx)["backup"]
        path = pathlib.Path(backup["path"])
        self.assertTrue(path.is_file())
        self.assertEqual(path.stat().st_size, wf.FLASH_SIZE)
        self.assertEqual(hashlib.sha256(path.read_bytes()).hexdigest(), backup["sha256"])
        self.assertEqual(wf.crc32_hex(path.read_bytes()), backup["crc32"])
        self.assertEqual(backup["boot_region_crc32"],
                         wf.crc32_hex(box.mock.flash[:wf.BOOT_REGION_LEN]))
        self.assertTrue(backup["name"].startswith("full8m_"))
        self.assertFalse(backup["name"].lower().startswith("akv130l"))

    def test_each_phase_reports_the_published_schema(self):
        box = self.sandbox()
        box.mock = box.fx.make_mock()
        report, _ = box.phase("check-env")
        for key in ("schema", "phase", "started_at", "finished_at", "ok", "verdict",
                    "unit", "checks", "artifacts", "blockers", "next_action",
                    "state_file", "errors"):
            self.assertIn(key, report)
        self.assertEqual(report["schema"], wf.SCHEMA)
        for check in report["checks"]:
            self.assertEqual(set(check), {"id", "ok", "detail"})

    def test_exact_backup_command_sequence(self):
        box = self.sandbox()
        box.mock = box.fx.make_mock()
        uid = "u" + wf.sha256_hex(("ws03:" + box.mock.mac).encode())[:12]
        name = "full8m_%s_20260101T000000Z.bin" % uid
        box.phase("check-env")
        box.mock.lines = []
        report, code = box.phase("backup")
        self.assertEqual(code, 0, report["blockers"])
        self.assertEqual(box.mock.lines, [
            "bdinfo",
            "fatls mmc 0:1",
            "sf probe 0",
            "sf read 0x80008000 0x0 0x800000",
            "crc32 0x80008000 0x800000",
            "help hash",
            "hash sha256 0x80008000 0x800000",
            "fatwrite mmc 0:1 0x80008000 %s 0x800000" % name,
            "fatload mmc 0:1 0x81000000 %s" % name,
            "crc32 0x81000000 0x800000",
            "hash sha256 0x81000000 0x800000",
            "sf read 0x80008000 0x0 0x40000",
            "crc32 0x80008000 0x40000",
        ])

    def test_exact_ramtest_command_sequence(self):
        box = self.sandbox()
        box.mock = box.fx.make_mock()
        box.prepare()
        box.mock.lines = []
        report, code = box.phase("ramtest")
        self.assertEqual(code, 0, report["blockers"])
        self.assertEqual(box.mock.lines, [
            "bdinfo",
            "fatls mmc 0:1",
            "fatload mmc 0:1 0x80007fc0 ram_uImage.bin",
            "crc32 0x80007fc0 0x30000",
            "fatload mmc 0:1 0x80c00000 ram_initrd.gz",
            "crc32 0x80c00000 0x40000",
            "fatload mmc 0:1 0x81300000 ws03.dtb",
            "crc32 0x81300000 0x2000",
            "bootm 0x80007fc0 - 0x81300000",
        ])

    def test_exact_flash_command_sequence(self):
        box = self.sandbox()
        box.mock = box.fx.make_mock()
        box.prepare()
        box.mock.lines = []
        report, code = box.flash()
        self.assertEqual(code, 0, report["blockers"])
        self.assertEqual(box.mock.lines, [
            "bdinfo",
            "sf probe 0",
            "fatls mmc 0:1",
            "sf read 0x81000000 0x0 0x40000",
            "crc32 0x81000000 0x40000",
            "fatload mmc 0:1 0x80008000 uImage.ak3918av130",
            "crc32 0x80008000 0x40000",
            "fatload mmc 0:1 0x80500000 rootfs.squashfs.ak3918av130",
            "crc32 0x80500000 0x80000",
            "fatload mmc 0:1 0x80008000 uImage.ak3918av130",
            "crc32 0x80008000 0x40000",
            "sf update 0x80008000 0x50000 0x40000",
            "sf read 0x81000000 0x50000 0x40000",
            "crc32 0x81000000 0x40000",
            "fatload mmc 0:1 0x80500000 rootfs.squashfs.ak3918av130",
            "crc32 0x80500000 0x80000",
            "sf update 0x80500000 0x250000 0x80000",
            "sf read 0x81000000 0x250000 0x80000",
            "crc32 0x81000000 0x80000",
            "sf erase 0x750000 0xb0000",
            "reset",
        ])

    def test_exact_verify_command_sequence(self):
        box = self.sandbox()
        box.mock = box.fx.make_mock()
        box.prepare()
        report, code = box.flash()
        self.assertEqual(code, 0, report["blockers"])
        box.mock.lines = []
        report, code = box.phase("verify")
        self.assertEqual(code, 0, report["blockers"])
        self.assertEqual(box.mock.lines, [
            "bdinfo",
            "sf probe 0",
            "sf read 0x81000000 0x50000 0x40000",
            "crc32 0x81000000 0x40000",
            "sf read 0x81000000 0x250000 0x80000",
            "crc32 0x81000000 0x80000",
            "sf read 0x81000000 0x750000 0xb0000",
            "crc32 0x81000000 0xb0000",
        ])

    def test_readback_buffer_differs_from_payload(self):
        box = self.sandbox()
        box.mock = box.fx.make_mock()
        box.prepare()
        box.mock.lines = []
        box.flash()
        for line in box.mock.lines:
            if line.startswith("sf read"):
                self.assertNotIn("0x80008000", line)
                self.assertNotIn("0x80500000", line)

    def test_two_sensors_are_both_accepted(self):
        for chip, name in (("0xdc42", "sc4336"), ("0xcc41", "sc3336")):
            with self.subTest(chip=chip):
                with Sandbox() as box:
                    box.start(sensor_chip=chip)
                    box.prepare()
                    report, code = box.phase("ramtest")
                    self.assertEqual(code, 0, report["blockers"])
                    self.assertEqual(state_of(box.fx)["ramtest"]["sensor"], name)


# --------------------------------------------------------------------------
# F3: the 8 MiB backup gate
# --------------------------------------------------------------------------

class TestBackupGate(SandboxCase):
    def test_camera_backup_alone_does_not_unlock_flash(self):
        box = self.sandbox()
        self.assertEqual(box.phase("backup", sd_dir=None)[1], 0)
        before = list(box.mock.lines)
        report, code = box.flash()
        self.assertEqual(code, wf.EXIT_REFUSED)
        self.assertIn("both backup stages", report["blockers"][-1])
        self.assertEqual(before, box.mock.lines)

    def test_verify_file_missing_camera_proof(self):
        box = self.sandbox()
        report, code = box.phase("backup", verify_file=box.root / "unrelated.bin")
        self.assertEqual(code, wf.EXIT_REFUSED)
        self.assertIn("complete stage one", report["blockers"][-1])
        self.assertEqual(box.mock.lines, [])

    def test_verify_file_missing_short_or_wrong_is_refused(self):
        box = self.sandbox()
        self.assertEqual(box.phase("backup", sd_dir=None)[1], 0)
        state = state_of(box.fx)["backup"]
        candidate = box.root / "candidate.bin"
        for data in (None, b"short", b"\x00" * wf.FLASH_SIZE):
            if data is not None:
                candidate.write_bytes(data)
            before = list(box.mock.lines)
            report, code = box.phase("backup", verify_file=candidate)
            self.assertEqual(code, wf.EXIT_REFUSED, report)
            self.assertEqual(before, box.mock.lines)
            self.assertFalse(state_of(box.fx)["backup"]["verified_host"])
        self.assertTrue(state["camera_sha256"])

    def test_legacy_camera_without_hash_can_verify_by_crc_and_size(self):
        box = self.sandbox()
        send = box.mock.send
        with mock.patch.object(box.mock, "send", side_effect=lambda line, **kw:
                               "Unknown command 'hash'\r\n" if line == "help hash"
                               else send(line, **kw)):
            self.assertEqual(box.phase("backup", sd_dir=None)[1], 0)
        self.assertIsNone(state_of(box.fx)["backup"]["camera_sha256"])
        self.assertEqual(box.backup_host()[1], 0)

    def test_camera_card_hash_mismatch_does_not_create_proof(self):
        box = self.sandbox()
        send = box.mock.send
        with mock.patch.object(box.mock, "send", side_effect=lambda line, **kw:
                               "SHA256 ==> " + "f" * 64 if line.startswith("hash sha256 0x81000000")
                               else send(line, **kw)):
            self.assertEqual(box.phase("backup", sd_dir=None)[1], wf.EXIT_HARDWARE)
        self.assertFalse(box.fx.state_file.exists())

    def test_flash_without_backup(self):
        box = self.sandbox()
        box.mock = box.fx.make_mock()
        box.phase("check-env")
        box.mock.lines = []
        report, code = box.flash()
        self.assertEqual(code, wf.EXIT_REFUSED)
        self.assertEqual(report["verdict"], "REFUSED")
        self.assertTrue(any("backup" in b for b in report["blockers"]))
        self.assertEqual(box.mock.lines, [], "nothing may reach the console")

    def test_backup_deleted_after_recording(self):
        box = self.sandbox()
        box.prepare()
        pathlib.Path(state_of(box.fx)["backup"]["path"]).unlink()
        report, code = box.flash()
        self.assertEqual(code, wf.EXIT_REFUSED)
        self.assertTrue(any("no longer on disk" in b for b in report["blockers"]))

    def test_backup_truncated(self):
        box = self.sandbox()
        box.prepare()
        path = pathlib.Path(state_of(box.fx)["backup"]["path"])
        path.write_bytes(path.read_bytes()[:1000])
        report, code = box.flash()
        self.assertEqual(code, wf.EXIT_REFUSED)
        self.assertTrue(any("8388608" in b for b in report["blockers"]))

    def test_backup_byte_flipped(self):
        box = self.sandbox()
        box.prepare()
        path = pathlib.Path(state_of(box.fx)["backup"]["path"])
        data = bytearray(path.read_bytes())
        data[0x100] ^= 0xFF
        path.write_bytes(bytes(data))
        report, code = box.flash()
        self.assertEqual(code, wf.EXIT_REFUSED)
        self.assertTrue(any("sha256 changed" in b for b in report["blockers"]))

    def test_recorded_crc32_mismatch(self):
        box = self.sandbox()
        box.prepare()
        payload = state_of(box.fx)
        payload["backup"]["crc32"] = "deadbeef"
        box.fx.state_file.write_text(json.dumps(payload), encoding="utf-8")
        report, code = box.flash()
        self.assertEqual(code, wf.EXIT_REFUSED)
        self.assertTrue(any("crc32 changed" in b for b in report["blockers"]))

    def test_boot_region_must_match_the_live_camera(self):
        box = self.sandbox()
        box.prepare()
        # A different camera's bootloader region, wearing the same state file.
        box.mock.flash[0x40] ^= 0xFF
        box.mock.lines = []
        report, code = box.flash()
        self.assertEqual(code, wf.EXIT_REFUSED)
        self.assertTrue(any("boot region" in b for b in report["blockers"]))
        self.assertFalse(any(line.startswith("sf update") for line in box.mock.lines))

    def test_backup_must_be_of_this_unit(self):
        box = self.sandbox()
        box.prepare()
        # A second camera answers now: the state marker names the first one.
        other = wf.MockUboot(box.fx.sd_dir, mac=wf.derive_mac(99),
                             boot_marker=box.fx.manifest.boot_marker)
        report, code = box.fx.run("flash", mock=other,
                                  accept_manifest=box.fx.manifest.sha256,
                                  confirm_backup_sha256=backup_token(box.fx))
        self.assertEqual(code, wf.EXIT_REFUSED)
        self.assertTrue(any("different camera" in b for b in report["blockers"]))


# --------------------------------------------------------------------------
# F5/F9: the unit- and sensor-bound state marker
# --------------------------------------------------------------------------

class TestStateMarker(SandboxCase):
    def test_missing_ramtest_marker(self):
        box = self.sandbox()
        box.phase("check-env")
        box.phase("backup")
        self.assertEqual(box.backup_host()[1], 0)
        report, code = box.flash()
        self.assertEqual(code, wf.EXIT_REFUSED)
        self.assertTrue(any("ramtest" in b for b in report["blockers"]))

    def test_ramtest_failed_marker(self):
        box = self.sandbox()
        box.prepare()
        payload = state_of(box.fx)
        payload["ramtest"]["ok"] = False
        box.fx.state_file.write_text(json.dumps(payload), encoding="utf-8")
        report, code = box.flash()
        self.assertEqual(code, wf.EXIT_REFUSED)

    def test_marker_from_other_camera(self):
        box = self.sandbox()
        box.prepare()
        payload = state_of(box.fx)
        payload["ramtest"]["unit"] = "u" + wf.sha256_hex(wf.derive_mac(99).encode())[:12]
        box.fx.state_file.write_text(json.dumps(payload), encoding="utf-8")
        report, code = box.flash()
        self.assertEqual(code, wf.EXIT_REFUSED)
        self.assertTrue(any("different camera" in b for b in report["blockers"]))

    def test_marker_from_other_unit_id(self):
        box = self.sandbox()
        box.prepare()
        payload = state_of(box.fx)
        payload["ramtest"]["unit"] = "u000000000000"
        box.fx.state_file.write_text(json.dumps(payload), encoding="utf-8")
        report, code = box.flash()
        self.assertEqual(code, wf.EXIT_REFUSED)

    def test_unknown_sensor_in_marker(self):
        box = self.sandbox()
        box.prepare()
        payload = state_of(box.fx)
        payload["ramtest"]["chip_id"] = "0x9c41"
        payload["ramtest"]["sensor"] = "sc2331"
        box.fx.state_file.write_text(json.dumps(payload), encoding="utf-8")
        report, code = box.flash()
        self.assertEqual(code, wf.EXIT_REFUSED)
        self.assertTrue(any("unrecognised sensor" in b for b in report["blockers"]))

    def test_sensor_name_must_match_chip_id(self):
        box = self.sandbox()
        box.prepare()
        payload = state_of(box.fx)
        payload["ramtest"]["sensor"] = "sc3336"
        box.fx.state_file.write_text(json.dumps(payload), encoding="utf-8")
        report, code = box.flash()
        self.assertEqual(code, wf.EXIT_REFUSED)

    def test_stale_marker(self):
        box = self.sandbox()
        box.prepare()
        payload = state_of(box.fx)
        payload["ramtest"]["at"] = "2000-01-01T00:00:00Z"
        box.fx.state_file.write_text(json.dumps(payload), encoding="utf-8")
        report, code = box.flash()
        self.assertEqual(code, wf.EXIT_REFUSED)
        self.assertTrue(any("old" in b for b in report["blockers"]))

    def test_marker_for_another_manifest(self):
        box = self.sandbox()
        box.prepare()
        payload = state_of(box.fx)
        payload["ramtest"]["manifest"] = "0" * 64
        box.fx.state_file.write_text(json.dumps(payload), encoding="utf-8")
        report, code = box.flash()
        self.assertEqual(code, wf.EXIT_REFUSED)
        self.assertTrue(any("different manifest" in b for b in report["blockers"]))

    def test_ramtest_refuses_unknown_sensor_before_writing(self):
        box = self.sandbox()
        box.start(sensor_chip="0x9c41")
        box.phase("check-env")
        box.phase("backup")
        box.mock.lines = []
        report, code = box.phase("ramtest")
        self.assertEqual(code, wf.EXIT_HARDWARE)
        self.assertTrue(any("unsupported sensor" in b for b in report["blockers"]))
        self.assertFalse(any(line.startswith("sf update") for line in box.mock.lines))
        self.assertFalse(state_of(box.fx).get("ramtest"))


# --------------------------------------------------------------------------
# the confirmation token and manifest acceptance
# --------------------------------------------------------------------------

class TestConfirmGates(SandboxCase):
    def test_missing_token(self):
        box = self.sandbox()
        box.prepare()
        report, code = box.phase("flash", accept_manifest=box.fx.manifest.sha256)
        self.assertEqual(code, wf.EXIT_REFUSED)
        self.assertTrue(any("confirm-backup-sha256" in b for b in report["blockers"]))

    def test_wrong_token(self):
        box = self.sandbox()
        box.prepare()
        report, code = box.phase("flash", accept_manifest=box.fx.manifest.sha256,
                                 confirm_backup_sha256="0" * 16)
        self.assertEqual(code, wf.EXIT_REFUSED)
        self.assertTrue(any("does not match" in b for b in report["blockers"]))

    def test_full_sha_is_not_the_token(self):
        box = self.sandbox()
        box.prepare()
        report, code = box.phase(
            "flash", accept_manifest=box.fx.manifest.sha256,
            confirm_backup_sha256=state_of(box.fx)["backup"]["sha256"])
        self.assertEqual(code, wf.EXIT_REFUSED)

    def test_short_token_is_rejected(self):
        box = self.sandbox()
        box.prepare()
        report, code = box.phase("flash", accept_manifest=box.fx.manifest.sha256,
                                 confirm_backup_sha256=backup_token(box.fx)[:8])
        self.assertEqual(code, wf.EXIT_REFUSED)

    def test_manifest_must_be_accepted(self):
        box = self.sandbox()
        box.prepare()
        report, code = box.phase("flash",
                                 confirm_backup_sha256=backup_token(box.fx))
        self.assertEqual(code, wf.EXIT_REFUSED)
        self.assertTrue(any("not accepted" in b for b in report["blockers"]))
        self.assertIn(box.fx.manifest.sha256, json.dumps(report["blockers"]))

    def test_wrong_accept_manifest(self):
        box = self.sandbox()
        box.prepare()
        report, code = box.phase("flash", accept_manifest="1" * 64,
                                 confirm_backup_sha256=backup_token(box.fx))
        self.assertEqual(code, wf.EXIT_REFUSED)

    def test_acceptance_is_remembered(self):
        box = self.sandbox()
        box.prepare()
        report, code = box.flash()
        self.assertEqual(code, 0, report["blockers"])
        self.assertIn(box.fx.manifest.sha256,
                      state_of(box.fx)["accepted_manifests"])


# --------------------------------------------------------------------------
# F8: the card safety gate
# --------------------------------------------------------------------------

class TestCardGate(SandboxCase):
    def test_vendor_auto_updater_name(self):
        box = self.sandbox()
        box.prepare()
        (box.fx.sd_dir / "akv130Lsd.bin").write_bytes(b"x")
        report, code = box.flash()
        self.assertEqual(code, wf.EXIT_REFUSED)
        self.assertTrue(any("card.safety" in b or "auto-updater" in b
                            for b in report["blockers"]))

    def test_vendor_name_uppercase(self):
        box = self.sandbox()
        box.prepare()
        (box.fx.sd_dir / "AKV130LOTA.BIN").write_bytes(b"x")
        report, code = box.flash()
        self.assertEqual(code, wf.EXIT_REFUSED)

    def test_foreign_restore_slice(self):
        box = self.sandbox()
        box.prepare()
        (box.fx.sd_dir / "bc_restore_fromanother.bin").write_bytes(b"x")
        report, code = box.flash()
        self.assertEqual(code, wf.EXIT_REFUSED)
        self.assertTrue(any("restore slice" in b for b in report["blockers"]))

    def test_own_restore_slice_is_allowed(self):
        box = self.sandbox()
        box.prepare()
        unit_id = state_of(box.fx)["unit"]["id"]
        (box.fx.sd_dir / ("bc_restore_%s.bin" % unit_id)).write_bytes(b"x")
        report, code = box.flash()
        self.assertEqual(code, 0, report["blockers"])

    def test_card_hazards_helper(self):
        with tempfile.TemporaryDirectory() as tmp:
            card = pathlib.Path(tmp)
            (card / "akv130Lall.bin").write_bytes(b"x")
            (card / "bc_restore_zzz.bin").write_bytes(b"x")
            self.assertEqual(len(wf.card_hazards(card)), 2)
            self.assertEqual(len(wf.card_hazards(card, unit_id="bbb")), 2)
            self.assertEqual(len(wf.card_hazards(card, unit_id="zzz")), 1)


# --------------------------------------------------------------------------
# F4: the write-and-verify retry
# --------------------------------------------------------------------------

class TestRetry(SandboxCase):
    def test_retry_reloads_payload_before_the_second_update(self):
        box = self.sandbox()
        box.start(corrupt_updates=(1,))
        box.prepare()
        box.mock.lines = []
        report, code = box.flash()
        self.assertEqual(code, 0, report["blockers"])
        updates = [i for i, line in enumerate(box.mock.lines)
                   if line.startswith("sf update")]
        self.assertEqual(len(updates), 3, "kernel twice, rootfs once")
        between = box.mock.lines[updates[0] + 1:updates[1]]
        self.assertTrue(any(line.startswith("fatload") for line in between),
                        "the payload must be reloaded from the card")
        self.assertTrue(any(line.startswith("crc32") for line in between),
                        "the reloaded payload must be re-checksummed")
        self.assertIn("fatload mmc 0:1 0x80008000 uImage.ak3918av130", between)
        self.assertIn("crc32 0x80008000 0x40000", between)

    def test_two_bad_readbacks_stop_the_run(self):
        box = self.sandbox()
        box.start(corrupt_updates=(1, 2))
        box.prepare()
        box.mock.lines = []
        report, code = box.flash()
        self.assertEqual(code, wf.EXIT_HARDWARE)
        self.assertEqual(report["verdict"], "FAIL")
        updates = [line for line in box.mock.lines if line.startswith("sf update")]
        self.assertEqual(len(updates), 2)
        self.assertFalse(any("rootfs" in line for line in updates),
                         "the next region must not be touched")
        self.assertFalse(any(line.startswith("sf erase") for line in box.mock.lines))
        self.assertFalse(any(line == "reset" for line in box.mock.lines))
        self.assertTrue(any("STOP" in b or "twice" in b for b in report["blockers"]))

    def test_corrupted_payload_is_caught_before_the_write(self):
        box = self.sandbox()
        box.mock = box.fx.make_mock()
        box.prepare()
        target = box.fx.sd_dir / "uImage.ak3918av130"
        data = bytearray(target.read_bytes())
        data[8] ^= 0xFF
        target.write_bytes(bytes(data))
        box.mock.lines = []
        report, code = box.flash()
        self.assertEqual(code, wf.EXIT_HARDWARE)
        self.assertFalse(any(line.startswith("sf update") for line in box.mock.lines))

    def test_wrong_size_on_card_is_fatal(self):
        box = self.sandbox()
        box.mock = box.fx.make_mock()
        box.prepare()
        target = box.fx.sd_dir / "uImage.ak3918av130"
        target.write_bytes(target.read_bytes()[:-16])
        box.mock.lines = []
        report, code = box.flash()
        self.assertEqual(code, wf.EXIT_HARDWARE)
        self.assertFalse(any(line.startswith("sf update") for line in box.mock.lines))

    def test_wrong_second_payload_on_camera_card_refuses_before_first_write(self):
        box = self.sandbox().prepare()
        path = box.fx.sd_dir / "rootfs.squashfs.ak3918av130"
        path.write_bytes(path.read_bytes()[:-1])
        box.mock.lines = []
        report, code = box.flash(sd_dir=None)
        self.assertEqual(code, wf.EXIT_HARDWARE, report)
        self.assertFalse(any(line.startswith("sf update") for line in box.mock.lines))


# --------------------------------------------------------------------------
# verify
# --------------------------------------------------------------------------

class TestVerify(SandboxCase):
    def test_verify_refuses_without_flash(self):
        box = self.sandbox()
        box.mock = box.fx.make_mock()
        box.phase("check-env")
        box.mock.lines = []
        report, code = box.phase("verify")
        self.assertEqual(code, wf.EXIT_REFUSED)
        self.assertEqual(box.mock.lines, [])

    def test_verify_detects_a_changed_kernel(self):
        box = self.sandbox()
        box.mock = box.fx.make_mock()
        box.prepare()
        box.flash()
        box.mock.flash[0x50010] ^= 0xFF
        report, code = box.phase("verify")
        self.assertEqual(code, wf.EXIT_REFUSED)
        self.assertTrue(any("verify.kernel" in b for b in report["blockers"]))

    def test_verify_detects_a_dirty_overlay(self):
        box = self.sandbox()
        box.mock = box.fx.make_mock()
        box.prepare()
        box.flash()
        box.mock.flash[0x750000] = 0x00
        report, code = box.phase("verify")
        self.assertEqual(code, wf.EXIT_REFUSED)
        self.assertTrue(any("verify.overlay" in b for b in report["blockers"]))

    def test_verify_detects_a_different_unit(self):
        box = self.sandbox()
        box.mock = box.fx.make_mock()
        box.prepare()
        box.flash()
        box.mock.mac = wf.derive_mac(77)
        report, code = box.phase("verify")
        self.assertEqual(code, wf.EXIT_REFUSED)
        self.assertTrue(any("not the unit" in b for b in report["blockers"]))


# --------------------------------------------------------------------------
# secrets (R10)
# --------------------------------------------------------------------------

class TestSecrets(SandboxCase):
    SECRET = "unit-test-boot-secret"

    def test_password_never_in_stdout_json_or_state(self):
        box = self.sandbox()
        box.start(echo_secret=self.SECRET)
        code, out, err = run_cli(
            cli_args(box.fx, "backup"),
            mock=box.mock, clock=box.fx.clock,
            secret_provider=lambda: self.SECRET,
        )
        self.assertEqual(code, 0, out)
        self.assertNotIn(self.SECRET, out)
        self.assertNotIn(self.SECRET, err)
        self.assertNotIn(self.SECRET, box.fx.state_file.read_text(encoding="utf-8"))
        report = json.loads(out)
        self.assertNotIn(self.SECRET, json.dumps(report))

    def test_password_never_in_a_report_file(self):
        box = self.sandbox()
        box.start(echo_secret=self.SECRET)
        report_path = box.root / "report.json"
        code, out, _err = run_cli(
            cli_args(box.fx, "backup", "--report", str(report_path)),
            mock=box.mock, clock=box.fx.clock,
            secret_provider=lambda: self.SECRET,
        )
        self.assertEqual(code, 0, out)
        self.assertNotIn(self.SECRET, report_path.read_text(encoding="utf-8"))

    def test_console_echo_of_the_password_is_masked(self):
        box = self.sandbox()
        box.start(echo_secret=self.SECRET)
        box.phase("check-env")
        report, code = box.phase("backup", secret_provider=lambda: self.SECRET)
        self.assertEqual(code, 0, report["blockers"])
        self.assertNotIn(self.SECRET, json.dumps(report))

    def test_there_is_no_password_flag(self):
        box = self.sandbox()
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stderr(err):
            code = wf.main(["check-env", "--password", "x"], out=out, err=err)
        self.assertEqual(code, wf.EXIT_USAGE)

    def test_command_carrying_the_password_is_refused(self):
        box = self.sandbox()
        box.mock = box.fx.make_mock()
        run = wf.Run("backup", box.fx.opts(phase="backup"),
                     transport_factory=lambda _r: box.mock)
        run.secret = self.SECRET
        run.redactor = wf.Redactor([self.SECRET])
        with self.assertRaises(wf.Refused):
            run.cmd("crc32 0x80000000 0x40000 %s" % self.SECRET)


class ScriptSerial:
    """A console that only accepts the exact expected input sequence."""
    def __init__(self, exchanges, initial=b""):
        self.exchanges = list(exchanges)
        self.pending = initial
        self.history = []

    def write(self, data):
        self.history.append(data)
        if not self.exchanges or self.exchanges[0][0] != data:
            raise AssertionError("unexpected serial input")
        self.pending += self.exchanges.pop(0)[1]

    def flush(self):
        pass

    def close(self):
        pass

    @property
    def in_waiting(self):
        return len(self.pending)

    def read(self, n):
        data, self.pending = self.pending[:n], self.pending[n:]
        return data


class TestDiscovery(SandboxCase):
    def serial(self, exchanges, initial=b""):
        obj = wf.SerialTransport("fixture")
        obj._serial = ScriptSerial(exchanges, initial)
        # No wall-clock waiting for the silent-console fixture.
        return obj

    def test_idle_uboot_reads_only_immutable_flash_identity(self):
        box = self.sandbox()
        bd = box.mock.send("bdinfo").encode()
        t = self.serial([
            (b"\r", b"\r\n=> "),
            (b"version\r", b"version\r\nU-Boot 2019.10\r\n=> "),
            (b"bdinfo\r", bd + b"=> "),
            (b"sf probe 0\r", b"SF: Detected test chip, total 8 MiB\r\n=> "),
            (b"sf read 0x80008000 0x0 0x50000\r", b"SF: 327680 bytes @ 0x0 Read: OK\r\n=> "),
            (b"crc32 0x80008000 0x50000\r", b"crc32 ==> 015a6e4b\r\n=> "),
        ])
        t.handshake(lambda: self.fail("idle U-Boot does not need a secret"))
        self.assertEqual(t.identity(), {"binding": "nor-prefix:015a6e4b", "source": "serial-uboot"})
        self.assertEqual(t._serial.exchanges, [])

    def test_idle_linux_reads_only_os_release_and_wlan_address(self):
        mac = wf.derive_mac(6)
        t = self.serial([
            (b"\r", b"\r\nroot@openipc:~# "),
            (b"cat /etc/os-release\r", b'NAME=Buildroot\r\nBOARD_ID=ws03\r\n'
                                      b'BOARD_SOC=ak3918av130\r\nroot@openipc:~# '),
            (b"cat /sys/class/net/wlan0/address\r", mac.encode() + b"\r\nroot@openipc:~# "),
        ])
        t.handshake(lambda: self.fail("Linux does not request a bootloader secret"))
        self.assertEqual(t.identity(), {"mac": mac, "source": "serial-linux"})
        self.assertEqual(t._serial.exchanges, [])

    def test_unknown_or_login_prompt_does_not_get_a_command_or_password(self):
        for response in (b"unclear\r\n", b"openipc login: ", b"Password: "):
            t = self.serial([(b"\r", response)])
            with self.assertRaises(wf.Refused):
                t.handshake(lambda: self.fail("not an U-Boot password prompt"), timeout=0.01)
            self.assertEqual(t._serial.history, [b"\r"])

    def test_missed_countdown_refuses_without_writing(self):
        t = self.serial([], b"Starting kernel ...\r\n")
        with self.assertRaisesRegex(wf.Refused, "window missed"):
            t.handshake(lambda: self.fail("no password here"), catch=True)
        self.assertEqual(t._serial.history, [])

    def test_autoboot_password_echo_never_leaves_handshake(self):
        box = self.sandbox()
        secret = "fake-console-test-only"
        t = self.serial([(b"\x03", b"\r\nPassword: "),
                         (secret.encode() + b"\r", secret.encode() + b"\r\n=> ")],
                        b"Hit any key to stop autoboot: 1")
        run = wf.Run("discover", box.fx.opts(phase="discover"), secret_provider=lambda: secret)
        t.handshake(run.ensure_secret, catch=True)
        self.assertEqual(t.kind, "uboot")
        self.assertEqual(t._serial.exchanges, [])
        self.assertNotIn(secret, json.dumps(run.to_dict()))
        self.assertNotIn(secret, t.redactor.redact("echo " + secret))

    def test_bad_password_not_retried(self):
        t = self.serial([(b"\x03", b"\r\nPassword: "),
                         (b"invalid\r", b"\r\nIncorrect\r\nPassword: ")],
                        b"Hit any key to stop autoboot: 1")
        with self.assertRaisesRegex(wf.Declined, "not accepted"):
            t.handshake(lambda: "invalid", catch=True)
        self.assertEqual(t._serial.exchanges, [])

    def test_blank_password_never_sent(self):
        box = self.sandbox()
        t = self.serial([(b"\x03", b"\r\nPassword: ")], b"Hit any key to stop autoboot: 1")
        run = wf.Run("discover", box.fx.opts(phase="discover"), secret_provider=lambda: "")
        with self.assertRaises(wf.Declined):
            t.handshake(run.ensure_secret, catch=True)
        self.assertEqual(t._serial.history, [b"\x03"])

    def test_non_tty_does_not_fall_back_to_echo(self):
        box = self.sandbox()
        run = wf.Run("discover", box.fx.opts(phase="discover"))
        with mock.patch.object(wf.getpass, "getpass", side_effect=wf.getpass.GetPassWarning):
            with self.assertRaises(wf.Declined):
                run.ensure_secret()

    def test_serial_wins_and_network_never_grants_camera_phases(self):
        box = self.sandbox()
        with mock.patch.object(wf, "discover_network") as probe:
            self.assertEqual(box.phase("discover", target="192.0.2.12")[1], 0)
            self.assertEqual(box.phase("flash", scan="192.0.2.0/24")[1], wf.EXIT_USAGE)
            probe.assert_not_called()

    def test_explicit_network_discovery_handles_zero_one_and_two(self):
        found = {"mac": wf.derive_mac(5), "source": "rtsp-neighbor"}
        with mock.patch.object(wf.shutil, "which", return_value="ip"), \
                mock.patch.object(wf.sys, "platform", "linux"), \
                mock.patch.object(wf, "_probe_ws03") as probe:
            with self.assertRaisesRegex(wf.Refused, "/24 or smaller"):
                wf.discover_network(None, "192.0.0.0/16")
            probe.assert_not_called()
            probe.return_value = found
            self.assertEqual(wf.discover_network("192.0.2.12", None), found)
            probe.assert_called_once_with("192.0.2.12")
            with self.assertRaisesRegex(wf.Refused, "2 candidates"):
                wf.discover_network(None, "192.0.2.0/30")
            probe.return_value = None
            with self.assertRaisesRegex(wf.Refused, "0 candidates"):
                wf.discover_network(None, "192.0.2.0/30")

    def test_unsafe_or_incomplete_bdinfo_refused(self):
        box = self.sandbox()
        bd = box.mock.send("bdinfo")
        self.assertEqual(wf.allocate_buffers(bd), (0x80008000, 0x81000000))
        with self.assertRaisesRegex(wf.HardwareError, "relocaddr"):
            wf.allocate_buffers(re.sub(r"relocaddr.*\n", "", bd))
        with self.assertRaisesRegex(wf.HardwareError, "no safe DRAM"):
            wf.allocate_buffers(re.sub(r"sp start.*", "sp start = 0x81002000", bd))


# --------------------------------------------------------------------------
# CLI contract
# --------------------------------------------------------------------------

class TestCLI(SandboxCase):
    def test_json_is_exactly_one_object(self):
        box = self.sandbox()
        box.mock = box.fx.make_mock()
        code, out, _err = run_cli(cli_args(box.fx, "check-env"), mock=box.mock,
                                  clock=box.fx.clock)
        self.assertEqual(code, 0)
        payload = json.loads(out)          # the whole stream must parse
        self.assertEqual(payload["schema"], wf.SCHEMA)

    def test_human_output_without_json(self):
        box = self.sandbox()
        box.mock = box.fx.make_mock()
        code, out, _err = run_cli(
            [a for a in cli_args(box.fx, "check-env") if a != "--json"],
            mock=box.mock, clock=box.fx.clock)
        self.assertEqual(code, 0)
        self.assertIn("verdict:", out)
        self.assertIn("state:", out)

    def test_phase_flag_and_positional_agree(self):
        box = self.sandbox()
        box.mock = box.fx.make_mock()
        argv = ["--phase", "check-env", "--json",
                "--manifest", str(box.fx.manifest_path),
                "--sd-dir", str(box.fx.sd_dir),
                "--state-file", str(box.fx.state_file)]
        code, out, _err = run_cli(argv, mock=box.mock, clock=box.fx.clock)
        self.assertEqual(code, 0, out)
        self.assertEqual(json.loads(out)["phase"], "check-env")

    def test_disagreeing_phases_refused(self):
        code, _out, _err = run_cli(["check-env", "--phase", "flash"])
        self.assertEqual(code, wf.EXIT_USAGE)

    def test_no_phase_is_usage_error(self):
        code, _out, _err = run_cli(["--json"])
        self.assertEqual(code, wf.EXIT_USAGE)

    def test_unknown_phase_is_usage_error(self):
        code, _out, _err = run_cli(["frobnicate"])
        self.assertEqual(code, wf.EXIT_USAGE)

    def test_report_file_matches_stdout(self):
        box = self.sandbox()
        box.mock = box.fx.make_mock()
        report_path = box.root / "r.json"
        code, out, _err = run_cli(
            cli_args(box.fx, "check-env", "--report", str(report_path)),
            mock=box.mock, clock=box.fx.clock)
        self.assertEqual(code, 0)
        self.assertEqual(json.loads(report_path.read_text(encoding="utf-8")),
                         json.loads(out))

    def test_no_hardcoded_unit_state_in_the_source(self):
        source = SCRIPT.read_text(encoding="utf-8")
        self.assertIsNone(re.search(r"\b\d{1,3}(\.\d{1,3}){3}\b", source),
                          "the source must not carry an IP address")
        self.assertIsNone(re.search(r"([0-9A-Fa-f]{2}:){5}[0-9A-Fa-f]{2}", source),
                          "the source must not carry a MAC address")
        self.assertIsNone(re.search(r"(?i)\b[0-9a-f]{32}\b", source),
                          "the source must not carry a hardcoded md5")
        for banned in ("CAM_IP", "HOSTNAME_WANT", "SERIAL_WANT", "MAC_WANT"):
            self.assertNotIn('"%s"' % banned, source)

    def test_version_flag(self):
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            code = wf.main(["--version"], out=buf)
        self.assertEqual(code, 0)
        self.assertIn("ws03-flasher", buf.getvalue())


MAINLINE_BDINFO = (
    "arch_number = 0x00000000\r\n"
    "boot_params = 0x80000100\r\n"
    "DRAM bank   = 0x00000000\r\n"
    "-> start    = 0x80000000\r\n"
    "-> size     = 0x04000000\r\n"
    "baudrate    = 115200 bps\r\n"
    "TLB addr    = 0x83ff0000\r\n"
    "relocaddr   = 0x83f73000\r\n"
    "reloc off   = 0x03773000\r\n"
    "irq_sp      = 0x83b52ee0\r\n"
    "sp start    = 0x83b52ed0\r\n"
)


class TestBuffers(unittest.TestCase):
    """The two 8 MiB RAM buffers must sit below the relocated U-Boot."""

    def test_parse_mainline_layout(self):
        start, size, low = wf.parse_bdinfo(MAINLINE_BDINFO)
        self.assertEqual((start, size, low), (0x80000000, 0x04000000, 0x83b52ed0))

    def test_buffers_are_placed_from_the_bottom(self):
        payload, readback = wf.allocate_buffers(MAINLINE_BDINFO)
        self.assertEqual((payload, readback), (0x80008000, 0x81000000))
        self.assertLessEqual(payload + wf.FLASH_SIZE, readback)
        self.assertLessEqual(readback + wf.FLASH_SIZE, 0x83b52ed0 - wf.UBOOT_MARGIN)

    def test_refuses_without_relocation_addresses(self):
        with self.assertRaises(wf.HardwareError):
            wf.allocate_buffers("DRAM bank   #0   0x80000000   0x04000000\r\n")

    def test_refuses_without_a_dram_bank(self):
        with self.assertRaises(wf.HardwareError):
            wf.allocate_buffers("relocaddr   = 0x83f73000\r\n")

    def test_refuses_when_uboot_sits_too_low(self):
        low = MAINLINE_BDINFO.replace("sp start    = 0x83b52ed0", "sp start    = 0x81500000")
        with self.assertRaises(wf.HardwareError):
            wf.allocate_buffers(low)

    def test_both_windows_end_margin_below_every_uboot_address(self):
        for name, offset in (("tight", 0x4ad120), ("roomy", 0x00c00000)):
            top = 0x80000000 + 0x04000000
            text = ("DRAM bank   = 0x00000000\r\n-> start    = 0x80000000\r\n"
                    "-> size     = 0x04000000\r\nrelocaddr   = %s\r\n"
                    "irq_sp      = %s\r\nsp start    = %s\r\n"
                    % (hex(top - 0x8d000), hex(top - offset), hex(top - offset - 0x10)))
            addrs = wf.parse_uboot_addrs(text)
            floor = min(addrs.values())
            payload, readback = wf.allocate_buffers(text)
            with self.subTest(name):
                self.assertEqual(payload, 0x80000000 + wf.PAYLOAD_OFFSET)
                self.assertEqual(readback, 0x80000000 + wf.READBACK_OFFSET)
                self.assertEqual(wf.UBOOT_MARGIN, 0x100000)
                self.assertLessEqual(payload + wf.FLASH_SIZE + wf.UBOOT_MARGIN, floor)
                self.assertLessEqual(readback + wf.FLASH_SIZE + wf.UBOOT_MARGIN, floor)

    def test_refuses_when_any_of_the_three_uboot_addresses_is_missing(self):
        import re as _re
        for label in ("relocaddr", "irq_sp", "sp start"):
            text = _re.sub(r"(?m)^%s .*\r\n" % label, "", MAINLINE_BDINFO)
            self.assertNotIn(label, text)
            with self.subTest(label), self.assertRaisesRegex(wf.HardwareError, label):
                wf.allocate_buffers(text)

    def test_refuses_when_a_uboot_address_is_outside_the_bank(self):
        text = MAINLINE_BDINFO.replace("irq_sp      = 0x83b52ee0", "irq_sp      = 0x90000000")
        with self.assertRaises(wf.HardwareError):
            wf.allocate_buffers(text)

    def test_readback_never_overlaps_a_real_rootfs_payload(self):
        # The v1.0.0 manifest loads the rootfs at 0x80500000 (as every recorded
        # manual flash did); a 5 MiB rootfs must still end below the read-back.
        _payload, readback = wf.allocate_buffers(MAINLINE_BDINFO)
        self.assertLessEqual(0x80500000 + 0x500000, readback)


class TestSubprocess(unittest.TestCase):
    def test_selftest_runs_isolated(self):
        proc = subprocess.run(
            [sys.executable, "-I", str(SCRIPT), "selftest", "--json"],
            capture_output=True, text=True, timeout=300,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr[-2000:])
        report = json.loads(proc.stdout)
        self.assertEqual(report["phase"], "selftest")
        self.assertTrue(report["ok"], report["blockers"])
        failed = [c for c in report["checks"] if not c["ok"]]
        self.assertEqual(failed, [])
        self.assertGreaterEqual(len(report["checks"]), 20)


if __name__ == "__main__":
    unittest.main(verbosity=2)
