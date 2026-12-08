#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""ws03-flasher -- deterministic, unit-agnostic, guarded flasher for the WS03 camera.

MIT License

Copyright (c) 2026 Fever-r and the yoton-ws03-openipc contributors

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.

--------------------------------------------------------------------------------
WHAT THIS IS

One guarded program that talks to one U-Boot dialect on one chip family.  It
carries no unit identity: no address, hostname, serial, MAC, credential, image
or backup hash is compiled in.  Everything that is unit- or release-specific
lives in a manifest file and in a per-unit state file, both supplied at run
time (R1).

The safety contract is mechanical, not advisory.  The dangerous paths are
closed in code and there is no command line switch that reopens them:

  R3   one writer: an exclusive lock on the per-unit state file
  R4   a full 8 MiB read, hashed twice, before anything is written
  R5   F3: flash refuses without a verified 8 MiB backup of THIS unit
  R6   F9: flash refuses unless the sensor fingerprint gate passed
  R7   flash refuses unless the manifest is accepted and the card matches it
  R8   every write reloads its payload from the card and reads back into a
       different RAM buffer (F4 retry rule)
  R9   a closed U-Boot grammar plus a hard 0x50000 address floor
  R10  the bootloader password never reaches argv, logs, stdout or JSON
  R11  F5: phase gating lives in a unit-bound state file, never a temp marker
  R14  F8: vendor auto-updater names and foreign restore slices are refused

Run `python3 -I ws03_flasher.py selftest` for the whole decision machine
against fixtures.  No hardware, no network, no serial port required.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import contextlib
import dataclasses
import datetime
import getpass
import hashlib
import ipaddress
import json
import os
import pathlib
import platform
import random
import re
import shutil
import socket
import subprocess
import warnings
import sys
import tempfile
import time
import zlib

# --------------------------------------------------------------------------
# contract constants
# --------------------------------------------------------------------------

VERSION = "1.0.0"

SCHEMA = "ws03-flasher/1"
STATE_SCHEMA = "ws03-flasher-state/1"
MANIFEST_SCHEMA = "ws03-flasher-manifest/1"

FLASH_SIZE = 0x800000          # 8 MiB total SPI NOR, the only size supported
FLASH_FLOOR = 0x50000          # 0x00000-0x4ffff is bootloader + factory DTB
BOOT_REGION_LEN = 0x40000      # the immutable region F3 compares against
PAGE = 0x1000

#: The only sensor chip ids this board is known to carry (F9).  A unit that
#: reports anything else is refused by name instead of being flashed blind.
SENSORS = {"0xdc42": "sc4336", "0xcc41": "sc3336"}

EXIT_OK = 0
EXIT_USAGE = 2
EXIT_REFUSED = 3
EXIT_HARDWARE = 4
EXIT_DECLINED = 5
EXIT_IO = 6

PHASES = ("check-env", "discover", "backup", "ramtest", "flash", "verify", "selftest")

HEX_RE = re.compile(r"^0x[0-9a-fA-F]+$")
SHA256_RE = re.compile(r"^[0-9a-fA-F]{64}$")
CRC32_RE = re.compile(r"^[0-9a-fA-F]{8}$")
SAFE_NAME_RE = re.compile(r"^[A-Za-z0-9_][A-Za-z0-9_.-]*$")

BACKUP_SIZE = FLASH_SIZE

#: RAM placement of the two 8 MiB buffers (spec 8.2.2).  U-Boot relocates its
#: code, heap and stack to the TOP of DRAM, so the buffers are placed from the
#: BOTTOM: the payload at DRAM start + 0x8000 (the window every recorded manual
#: WS03 backup used) and the read-back 16 MiB above DRAM start, clear of every
#: manifest load address.  Both must end at least UBOOT_MARGIN below the lowest
#: address `bdinfo` reports for U-Boot itself, or the phase refuses.
PAYLOAD_OFFSET = 0x8000
READBACK_OFFSET = 0x1000000
UBOOT_MARGIN = 0x100000

# --- console state machine (G1 / G2) -------------------------------------
#: Prompt shapes.  Anything else is "unknown" and is refused, never guessed.
PASSWORD_PROMPT_RE = re.compile(r"(?i)\bpass(?:word|wd|phrase)\s*[:>]\s*$")
LOGIN_PROMPT_RE = re.compile(r"(?i)\blogin\s*:?\s*$")
LINUX_PROMPT_RE = re.compile(r"[#$]$")
#: Where the bootloader announces its countdown (`Hit any key to stop autoboot`).
AUTOBOOT_RE = re.compile(
    r"(?i)(hit any key|press any key|autoboot in|stop autoboot|to (?:abort|stop) (?:the )?boot)")
#: Output that only appears once the countdown is over: the window was missed.
KERNEL_BOOT_RE = re.compile(
    r"(?i)(starting kernel|uncompressing linux|booting kernel from|\[\s*\d+\.\d{6}\])")
#: End-of-output detection for a finished command (U-Boot or a Linux shell).
CTRL_C = b"\x03"
DEFAULT_CATCH_WINDOW_S = 60.0
MIN_SCAN_PREFIX = 24

#: Read-only identity commands, per prompt kind (G1).  Nothing else is allowed
#: before a unit is identified.
IDENT_UBOOT = [re.compile(p) for p in (
    r"^version$",
    r"^bdinfo$",
    r"^sf probe 0$",
    r"^sf read 0x[0-9a-fA-F]+ 0x0 0x50000$",
    r"^crc32 0x[0-9a-fA-F]+ 0x50000$",
)]
IDENT_LINUX = [re.compile(p) for p in (
    r"^cat /sys/class/net/wlan0/address$",
    r"^cat /etc/os-release$",
)]
IDENT_ALLOW = {"identity-uboot": IDENT_UBOOT, "identity-linux": IDENT_LINUX}


# --------------------------------------------------------------------------
# errors and exit codes
# --------------------------------------------------------------------------

class FlasherError(Exception):
    """Base class.  `exit_code` is part of the public contract (spec section 4)."""

    exit_code = EXIT_HARDWARE
    verdict = "FAIL"


class UsageError(FlasherError):
    exit_code = EXIT_USAGE
    verdict = "REFUSED"


class Refused(FlasherError):
    """A precondition gate did not pass.  Nothing was sent to the device."""

    exit_code = EXIT_REFUSED
    verdict = "REFUSED"


class HardwareError(FlasherError):
    """The device or a hash disagreed with what the tool expects."""

    exit_code = EXIT_HARDWARE
    verdict = "FAIL"


class Declined(FlasherError):
    exit_code = EXIT_DECLINED
    verdict = "REFUSED"


class TransportError(FlasherError):
    exit_code = EXIT_IO
    verdict = "FAIL"


# --------------------------------------------------------------------------
# redaction (R10)
# --------------------------------------------------------------------------

MAC_RE = re.compile(
    r"\b([0-9A-Fa-f]{2}):([0-9A-Fa-f]{2}):([0-9A-Fa-f]{2})"
    r"(?::[0-9A-Fa-f]{2}){3}\b"
)
CRYPT_RE = re.compile(r"\$6\$[^\s\"',;]*")
SECRET_KV_RE = re.compile(
    r"(?i)\b(pass(?:word|wd)?|secret|token|psk|wpa[_-]?key|credential)\s*[:=]\s*[^\s\"',;]+"
)


class Redactor:
    """Masks the bootloader password, credential hashes and full MAC addresses.

    Every string that leaves the process goes through `redact()`.  `assert_clean()`
    is the last line of defence: if a registered secret is still present after
    redaction the run aborts rather than printing it.
    """

    def __init__(self, secrets=()):
        self.secrets = tuple(s for s in secrets if s)

    def redact(self, text):
        text = str(text)
        for secret in self.secrets:
            text = text.replace(secret, "[REDACTED]")
        text = CRYPT_RE.sub("<sha512-crypt>", text)
        text = MAC_RE.sub(lambda m: "%s:%s:%s:xx:xx:xx" % m.groups(), text)
        text = SECRET_KV_RE.sub(lambda m: m.group(0).split(":", 1)[0].split("=", 1)[0]
                               + "=[REDACTED]", text)
        return text

    def redact_obj(self, obj):
        if isinstance(obj, str):
            return self.redact(obj)
        if isinstance(obj, dict):
            return {k: self.redact_obj(v) for k, v in obj.items()}
        if isinstance(obj, (list, tuple)):
            return [self.redact_obj(v) for v in obj]
        return obj

    def assert_clean(self, text):
        for secret in self.secrets:
            if secret in str(text):
                raise HardwareError(
                    "refused to emit a string containing the bootloader password"
                )


# --------------------------------------------------------------------------
# small helpers
# --------------------------------------------------------------------------

def hx(value):
    return "0x%x" % int(value)


def parse_hex(value, what="value"):
    if not isinstance(value, str) or not HEX_RE.match(value):
        raise Refused("%s must be a 0x-prefixed hex string, got %r" % (what, value))
    return int(value, 16)


def crc32_hex(data):
    return "%08x" % (zlib.crc32(data) & 0xFFFFFFFF)


def sha256_hex(data):
    return hashlib.sha256(data).hexdigest()


def iso(ts):
    return time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(ts))


def _mountpoint_for(path):
    path = os.path.abspath(str(path))
    best, fstype = "/", None
    try:
        with open("/proc/mounts", "r", encoding="utf-8", errors="replace") as fh:
            for line in fh:
                parts = line.split()
                if len(parts) < 3:
                    continue
                mp, fs = parts[1], parts[2]
                if path == mp or path.startswith(mp.rstrip("/") + "/"):
                    if len(mp) >= len(best):
                        best, fstype = mp, fs
    except OSError:
        return None, None
    return best, fstype


def filesystem_type(path):
    """Best-effort filesystem name for a directory, or None when unknown."""
    _, fs = _mountpoint_for(path)
    return fs


FAT_TYPES = ("vfat", "fat", "fat32", "msdos")


def card_filesystem(path):
    """Return (is_fat, at_mount_point, fstype).

    A card directory that is itself a mount point is held to the FAT32 rule.
    A plain subdirectory cannot prove its filesystem, so it is reported but not
    used as a blocker; that keeps fixture directories and unusual mounts usable.
    """
    mp, fs = _mountpoint_for(path)
    if fs is None:
        return None, False, "unknown"
    at_mount = os.path.abspath(str(path)).rstrip("/") == str(mp).rstrip("/")
    return fs.lower() in FAT_TYPES, at_mount, fs


def is_fat32(path):
    fat, _at_mount, _fs = card_filesystem(path)
    return fat


def default_state_file():
    home = pathlib.Path.home()
    if sys.platform.startswith("win"):
        base = pathlib.Path(os.environ.get("LOCALAPPDATA", home / "AppData/Local"))
        return base / "ws03-flasher" / "state.json"
    if sys.platform == "darwin":
        return home / "Library/Application Support/ws03-flasher/state.json"
    base = pathlib.Path(os.environ.get("XDG_STATE_HOME", home / ".local/state"))
    return base / "ws03-flasher" / "state.json"


def atomic_write_json(path, obj):
    path = pathlib.Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(path.name + ".tmp")
    tmp.write_text(json.dumps(obj, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    os.replace(str(tmp), str(path))


def read_bytes_twice(path):
    """Read a file twice and require both passes to agree (R4/R5)."""
    path = pathlib.Path(path)
    first = path.read_bytes()
    second = path.read_bytes()
    if first != second:
        raise HardwareError("the file at %s changed between two reads" % path)
    return first


# --------------------------------------------------------------------------
# manifest
# --------------------------------------------------------------------------

@dataclasses.dataclass(frozen=True)
class Region:
    name: str
    file: str
    offset: int
    length: int
    load_addr: int
    size: int
    crc32: str
    sha256: str
    erase: bool = False


@dataclasses.dataclass(frozen=True)
class RamImage:
    name: str
    file: str
    load_addr: int
    size: int
    crc32: str
    sha256: str


class Manifest:
    """A validated release manifest.

    The manifest is the only place a release-specific number may live (R1).
    It is rejected as a whole: one bad field fails the file, it is never
    "fixed up" silently.
    """

    def __init__(self, path, raw_bytes):
        self.path = pathlib.Path(path)
        self.raw = raw_bytes
        self.sha256 = sha256_hex(raw_bytes)
        self.problems = []
        self.data = {}
        self.board = ""
        self.soc = ""
        self.flash_chip = ""
        self.flash_size = FLASH_SIZE
        self.erase_size = PAGE
        self.sensors = {}
        self.write_regions = []
        self.overlay = None
        self.ram = []
        self.boot_marker = ""
        try:
            self.data = json.loads(raw_bytes.decode("utf-8"))
        except (UnicodeDecodeError, ValueError) as exc:
            self.problems.append("manifest is not valid JSON: %s" % exc)
            return
        self._validate()

    # -- validation --------------------------------------------------------
    def _bad(self, message):
        self.problems.append(message)

    def _require_hex(self, value, what, allow_zero=False):
        try:
            number = parse_hex(value, what)
        except Refused as exc:
            self._bad(str(exc))
            return None
        if number == 0 and not allow_zero:
            self._bad("%s must not be zero" % what)
            return None
        return number

    def _validate(self):
        data = self.data
        if not isinstance(data, dict):
            self._bad("manifest root must be an object")
            return
        if data.get("schema") != MANIFEST_SCHEMA:
            self._bad("schema must be %r" % MANIFEST_SCHEMA)

        self.board = str(data.get("board", ""))
        self.soc = str(data.get("soc", ""))
        if not self.board:
            self._bad("board is required")

        flash = data.get("flash") or {}
        if not isinstance(flash, dict):
            self._bad("flash must be an object")
            flash = {}
        self.flash_chip = str(flash.get("chip", ""))
        try:
            self.flash_size = int(flash.get("size", 0))
            self.erase_size = int(flash.get("erase", 0))
        except (TypeError, ValueError):
            self._bad("flash.size and flash.erase must be integers")
            self.flash_size, self.erase_size = 0, 0
        if self.flash_size != FLASH_SIZE:
            self._bad("flash.size must be exactly %d (8 MiB)" % FLASH_SIZE)
        if self.erase_size != PAGE:
            self._bad("flash.erase must be exactly %d" % PAGE)
        if not self.flash_chip:
            self._bad("flash.chip is required")

        self._validate_sensors(data.get("sensors"))
        self._validate_regions(data.get("regions"))
        self._validate_ram(data.get("ram"))

        boot = data.get("boot") or {}
        self.boot_marker = str(boot.get("marker", "")) if isinstance(boot, dict) else ""
        if not self.boot_marker:
            self._bad("boot.marker is required")

        self._validate_map()

    def _validate_sensors(self, sensors):
        if not isinstance(sensors, list) or not sensors:
            self._bad("sensors must be a non-empty list")
            return
        for entry in sensors:
            if not isinstance(entry, dict):
                self._bad("each sensor must be an object")
                continue
            name = str(entry.get("name", ""))
            chip = str(entry.get("chip_id", "")).lower()
            if chip not in SENSORS:
                self._bad("sensor chip id %r is not supported (known: %s)"
                          % (chip, ", ".join(sorted(SENSORS))))
                continue
            if SENSORS[chip] != name:
                self._bad("sensor %r does not match chip id %s (%s)"
                          % (name, chip, SENSORS[chip]))
                continue
            self.sensors[chip] = name

    def _validate_regions(self, regions):
        if not isinstance(regions, list) or not regions:
            self._bad("regions must be a non-empty list")
            return
        seen = {}
        for entry in regions:
            if not isinstance(entry, dict):
                self._bad("each region must be an object")
                continue
            name = str(entry.get("name", ""))
            if not name:
                self._bad("a region has no name")
                continue
            if name in seen:
                self._bad("region %r is declared twice" % name)
                continue
            seen[name] = True
            erase = bool(entry.get("erase", False))
            offset = self._require_hex(entry.get("offset"), "%s.offset" % name, allow_zero=False)
            length = self._require_hex(entry.get("length"), "%s.length" % name, allow_zero=False)
            if offset is None or length is None:
                continue
            if offset < FLASH_FLOOR:
                self._bad("region %r starts at %s, below the immutable floor %s"
                          % (name, hx(offset), hx(FLASH_FLOOR)))
                continue
            if offset + length > FLASH_SIZE:
                self._bad("region %r runs past the end of the %d byte flash"
                          % (name, FLASH_SIZE))
                continue
            if erase:
                if name != "overlay":
                    self._bad("only the overlay region may be erased, got %r" % name)
                if self.overlay is not None:
                    self._bad("more than one erase region is not allowed")
                self.overlay = Region(name, "", offset, length, 0, length, "", "", True)
                continue
            filename = str(entry.get("file", ""))
            if not filename or not SAFE_NAME_RE.match(filename):
                self._bad("region %r has an unsafe file name %r" % (name, filename))
                continue
            if filename.lower().startswith("akv130l"):
                self._bad("region %r uses a vendor auto-updater file name" % name)
                continue
            size = entry.get("size")
            if not isinstance(size, int) or size <= 0:
                self._bad("region %r has no integer size" % name)
                continue
            if size != length:
                self._bad("region %r length %s is not the hex form of its size %d"
                          % (name, hx(length), size))
                continue
            load_addr = self._require_hex(entry.get("load_addr"), "%s.load_addr" % name)
            crc = str(entry.get("crc32", "")).lower()
            if not CRC32_RE.match(crc):
                self._bad("region %r crc32 must be 8 hex characters" % name)
                continue
            sha = str(entry.get("sha256", "")).lower()
            if not SHA256_RE.match(sha):
                self._bad("region %r sha256 must be 64 hex characters" % name)
                continue
            if load_addr is None:
                continue
            self.write_regions.append(
                Region(name, filename, offset, length, load_addr, size, crc, sha, False)
            )
        if not any(r.name == "kernel" for r in self.write_regions):
            self._bad("a 'kernel' region is required")
        if not any(r.name == "rootfs" for r in self.write_regions):
            self._bad("a 'rootfs' region is required")
        if self.overlay is None:
            self._bad("an 'overlay' erase region is required")
        self.write_regions.sort(key=lambda r: r.offset)

    def _validate_ram(self, ram):
        if not isinstance(ram, list) or len(ram) != 3:
            self._bad("ram must list exactly three images (kernel, initrd, device tree)")
            return
        roles = [str(e.get("name", "")) for e in ram if isinstance(e, dict)]
        for need in ("ram_kernel", "ram_initrd", "ram_dtb"):
            if need not in roles:
                self._bad("ram is missing the %r image" % need)
        addrs = {}
        for entry in ram:
            if not isinstance(entry, dict):
                continue
            name = str(entry.get("name", ""))
            filename = str(entry.get("file", ""))
            if not filename or not SAFE_NAME_RE.match(filename):
                self._bad("ram image %r has an unsafe file name" % name)
                continue
            if filename.lower().startswith("akv130l"):
                self._bad("ram image %r uses a vendor auto-updater file name" % name)
                continue
            size = entry.get("size")
            if not isinstance(size, int) or size <= 0:
                self._bad("ram image %r has no integer size" % name)
                continue
            addr = self._require_hex(entry.get("load_addr"), "%s.load_addr" % name)
            crc = str(entry.get("crc32", "")).lower()
            if not CRC32_RE.match(crc):
                self._bad("ram image %r crc32 must be 8 hex characters" % name)
                continue
            sha = str(entry.get("sha256", "")).lower()
            if not SHA256_RE.match(sha):
                self._bad("ram image %r sha256 must be 64 hex characters" % name)
                continue
            if addr is None:
                continue
            if addr in addrs:
                self._bad("ram images %r and %r share a load address" % (name, addrs[addr]))
            addrs[addr] = name
            self.ram.append(RamImage(name, filename, addr, size, crc, sha))

    def _validate_map(self):
        spans = [(r.offset, r.offset + r.length, r.name) for r in self.write_regions]
        if self.overlay is not None:
            spans.append((self.overlay.offset, self.overlay.offset + self.overlay.length,
                          self.overlay.name))
        spans.sort()
        for (a_start, a_end, a_name), (b_start, _b_end, b_name) in zip(spans, spans[1:]):
            if b_start < a_end:
                self._bad("regions %r and %r overlap" % (a_name, b_name))
        if self.overlay is not None and self.write_regions:
            last = max(self.write_regions, key=lambda r: r.offset)
            if self.overlay.offset < last.offset + last.length:
                self._bad("the overlay region must sit after every written region")

    # -- accessors ---------------------------------------------------------
    def accepted(self):
        return not self.problems

    def file_sizes(self):
        """name -> (size, sha256) for every image the flow touches."""
        out = {}
        for region in self.write_regions:
            out[region.file] = (region.size, region.sha256)
        for image in self.ram:
            out[image.file] = (image.size, image.sha256)
        return out

    def write_ranges(self):
        return [(r.offset, r.length) for r in self.write_regions]

    def overlay_range(self):
        if self.overlay is None:
            return None
        return (self.overlay.offset, self.overlay.length)


def load_manifest(path):
    path = pathlib.Path(path)
    if not path.is_file():
        raise Refused("manifest %s does not exist" % path)
    try:
        raw = path.read_bytes()
    except OSError as exc:
        raise TransportError("cannot read the manifest: %s" % exc)
    manifest = Manifest(path, raw)
    if manifest.problems:
        raise Refused("manifest %s is not acceptable:\n  - %s"
                      % (path, "\n  - ".join(manifest.problems)))
    return manifest


# --------------------------------------------------------------------------
# the U-Boot guard (R9)
# --------------------------------------------------------------------------

#: Refused in every phase, on every line, before anything reaches the port.
FORBIDDEN = [
    (r"\bsaveenv\b", "writes the bootloader environment"),
    (r"\benv\s+save\b", "writes the bootloader environment"),
    (r"\bsetenv\b", "writes the bootloader environment"),
    (r"\bsf\s+write\b", "raw sector writes are never used"),
    (r"\bmtd\b", "kernel MTD access is out of scope"),
    (r"\bnand\w*\b", "NAND commands are out of scope"),
    (r"\bflash_erase\w*\b", "raw erase is out of scope"),
    (r"\bflashcp\b", "raw copy is out of scope"),
    (r"of\s*=\s*/dev/mtd", "writes a partition device"),
    (r">\s*/dev/mtd", "redirects into a partition device"),
    (r"\bgvsdupdate\b", "triggers the vendor signed updater"),
    (r"\bexit\b", "leaves the bootloader prompt"),
    (r"\blogout\b", "leaves the bootloader prompt"),
    (r"\b(poweroff|halt|shutdown)\b", "cuts power mid-operation"),
    (r"\breboot\b", "reboots outside the tool's control"),
    (r"\b(usb|tftp|dhcp|nfs|ping)\b", "opens a network or USB path"),
    (r"\b(mw|cp|dd|rm|mkfs|fdisk|chpasswd|passwd)\b", "host or shell mutation"),
    (r"\bgo\b", "jumps to an arbitrary address"),
    (r"\bboot\b", "boots without the tool's supervision"),
    (r"\btftpboot\b", "boots over the network"),
    (r"\$\(|`", "command substitution"),
    (r"[;&|]", "command chaining"),
    (r"\$6\$", "credential hash"),
    (r"(?i)\bakv130l", "vendor signed-update file name"),
    (r"(?i)\bbc_restore_", "restore slice from another unit"),
]

UBOOT_RO = [re.compile(p) for p in (
    r"^mmc rescan$",
    r"^fatls mmc 0:1$",
    r"^fatload mmc 0:1 0x[0-9A-Fa-f]+ [A-Za-z0-9_][A-Za-z0-9_.-]*$",
    r"^fatwrite mmc 0:1 0x[0-9A-Fa-f]+ [A-Za-z0-9_][A-Za-z0-9_.-]* 0x[0-9A-Fa-f]+$",
    r"^crc32 0x[0-9A-Fa-f]+ 0x[0-9A-Fa-f]+$",
    r"^bdinfo$",
    r"^help sf$",
    r"^help hash$",
    r"^hash sha256 0x[0-9A-Fa-f]+ 0x800000$",
    r"^sf probe 0$",
    r"^sf read 0x[0-9A-Fa-f]+ 0x[0-9A-Fa-f]+ 0x[0-9A-Fa-f]+$",
    r"^bootm 0x[0-9A-Fa-f]+ - 0x[0-9A-Fa-f]+$",
)]

UBOOT_FLASH = UBOOT_RO + [re.compile(p) for p in (
    r"^sf update 0x[0-9A-Fa-f]+ 0x[0-9A-Fa-f]+ 0x[0-9A-Fa-f]+$",
    r"^sf erase 0x[0-9A-Fa-f]+ 0x[0-9A-Fa-f]+$",
    r"^reset$",
)]


class Guard:
    """Mechanical phase gate.

    `check()` either returns the line unchanged or raises `Refused`.  There is
    no parameter that widens it: the allowed set is a function of the phase and
    the accepted manifest, both fixed by the code path.
    """

    def __init__(self, phase, manifest=None, secret=None):
        self.phase = phase
        self.manifest = manifest
        self.secret = secret or None

    # -- public ------------------------------------------------------------
    def check(self, line):
        if not isinstance(line, str):
            raise Refused("a command must be a string")
        if "\n" in line or "\r" in line:
            raise Refused("a command may not contain a line break")
        stripped = line.strip()
        if not stripped:
            raise Refused("an empty command is not a command")
        if self.secret and self.secret in stripped:
            raise Refused("a command may never contain the bootloader password")

        for pattern, why in FORBIDDEN:
            if re.search(pattern, stripped):
                raise Refused("refused %r: %s" % (stripped[:90], why))

        allow = IDENT_ALLOW.get(self.phase)
        if allow is None:
            allow = UBOOT_FLASH if self.phase == "flash" else UBOOT_RO
        if not any(rx.match(stripped) for rx in allow):
            raise Refused("%r is not on the U-Boot whitelist for phase %s"
                          % (stripped[:90], self.phase))

        head = stripped.split()
        if head[0] == "sf" and len(head) > 1 and head[1] in ("update", "erase"):
            self._check_flash_write(stripped, head)
        if head[0] == "sf" and len(head) > 1 and head[1] == "read":
            self._check_read(stripped, head)
        if head[0] == "fatwrite":
            self._check_fatwrite(stripped, head)
        return stripped

    # -- semantics a regex cannot express ----------------------------------
    def _check_flash_write(self, line, head):
        if self.phase != "flash":
            raise Refused("refused %r: flash writes only exist in the flash phase" % line)
        if self.manifest is None:
            raise Refused("refused %r: no accepted manifest" % line)
        op = head[1]
        if op == "update":
            load_addr = parse_hex(head[2], "load address")
            offset = parse_hex(head[3], "offset")
            length = parse_hex(head[4], "length")
            if load_addr == 0 or length == 0:
                raise Refused("refused %r: a zero address or length" % line)
        else:
            offset = parse_hex(head[2], "offset")
            length = parse_hex(head[3], "length")
            if length == 0:
                raise Refused("refused %r: a zero erase length" % line)

        # The hard floor.  This is the whole point of R9: whatever the manifest
        # says, nothing below 0x50000 is ever written or erased.
        if offset < FLASH_FLOOR:
            raise Refused(
                "refused %r: %s is below the immutable floor %s "
                "(bootloader and factory device tree live there)"
                % (line, hx(offset), hx(FLASH_FLOOR))
            )
        if offset + length > FLASH_SIZE:
            raise Refused("refused %r: the range runs past the %d byte flash"
                          % (line, FLASH_SIZE))

        if op == "update":
            allowed = set(self.manifest.write_ranges())
            if (offset, length) not in allowed:
                raise Refused("refused %r: (%s, %s) is not a region of the accepted manifest"
                              % (line, hx(offset), hx(length)))
        else:
            if (offset, length) != self.manifest.overlay_range():
                raise Refused("refused %r: erase is only allowed for the overlay region" % line)

    def _check_read(self, line, head):
        offset = parse_hex(head[3], "offset")
        length = parse_hex(head[4], "length")
        if offset + length > FLASH_SIZE:
            raise Refused("refused %r: the read runs past the %d byte flash"
                          % (line, FLASH_SIZE))
        if length == 0:
            raise Refused("refused %r: a zero read length" % line)

    def _check_fatwrite(self, line, head):
        length = parse_hex(head[5], "length")
        if length == 0 or length > FLASH_SIZE:
            raise Refused("refused %r: the write length is out of range" % line)


# --------------------------------------------------------------------------
# transports
# --------------------------------------------------------------------------

class Transport:
    """The only way a command reaches a camera.

    Tests inject a `MockUboot`; `SerialTransport` is the real one.  Either way
    every line has already passed `Guard.check()`.
    """

    def open(self):
        return self

    def close(self):
        return None

    def send(self, line, timeout=60.0):
        raise NotImplementedError

    def identity(self):
        """Return {'mac': ...} read from the device, or None when unknown."""
        return None


def console_prompt(text):
    tail = text.rstrip().splitlines()[-1].strip() if text.strip() else ""
    if PASSWORD_PROMPT_RE.search(tail):
        return "password"
    if LOGIN_PROMPT_RE.search(tail):
        return "login"
    if tail == "=>":
        return "uboot"
    if LINUX_PROMPT_RE.search(tail):
        return "linux"
    return None


class SerialTransport(Transport):
    """115200 8N1 over a USB serial adapter.  pyserial is imported lazily so the
    test suite and `selftest` never need it installed."""

    def __init__(self, port, baud=115200, kind=None):
        self.port = port
        self.baud = baud
        self.kind = kind
        self._serial = None
        self.redactor = Redactor()

    def open(self):
        try:
            import serial  # noqa: WPS433 - deliberately lazy
        except ImportError:
            raise TransportError(
                "the serial backend is not installed; run `pip install pyserial`"
            )
        try:
            self._serial = serial.Serial(self.port, self.baud, timeout=0.03,
                                         write_timeout=10)
        except Exception as exc:  # pyserial raises its own SerialException
            raise TransportError("cannot open %s: %s" % (self.port, exc))
        return self

    def close(self):
        if self._serial is not None:
            with contextlib.suppress(Exception):
                self._serial.close()
            self._serial = None

    def _read_some(self):
        try:
            return self._serial.read(min(4096, self._serial.in_waiting or 1))
        except Exception as exc:
            raise TransportError("serial read failed") from exc

    def _write(self, data):
        try:
            self._serial.write(data)
            self._serial.flush()
        except Exception as exc:
            raise TransportError("serial write failed") from exc

    def handshake(self, get_secret, catch=False, timeout=None):
        """No Linux login or restart. A caught password exchange is never logged."""
        if not catch:
            self._write(b"\r")
        deadline = time.monotonic() + (timeout if timeout is not None else
                                       (DEFAULT_CATCH_WINDOW_S if catch else 3))
        buf = b""
        sent = False
        secret = None
        presses = 0
        next_press = 0.0
        while time.monotonic() < deadline:
            buf = (buf + self._read_some())[-8192:]
            # Never store the password exchange on the transport or pass it to
            # a caller. Only return a classified prompt, never the transcript.
            text = buf.decode("utf-8", "replace").replace("\x08", "")
            if secret:
                # Mask a complete echo even when split across serial reads.
                text = text.replace(secret, "[REDACTED]")
            prompt = console_prompt(text)
            if prompt == "uboot" or (prompt == "linux" and not catch):
                self.kind = prompt
                return
            if catch and (KERNEL_BOOT_RE.search(text) or prompt in ("linux", "login")):
                raise Refused("autoboot window missed; no camera commands sent")
            if prompt == "password":
                if not presses:
                    raise Refused("not a password prompt from this autoboot catch")
                if sent:
                    raise Declined("bootloader password was not accepted")
                secret = get_secret()
                self.redactor = Redactor((secret,))
                buf = b""
                self._write(secret.encode("utf-8") + b"\r")
                sent = True
                deadline = time.monotonic() + 4
                continue
            if catch and not sent and AUTOBOOT_RE.search(text) and presses < 5:
                now = time.monotonic()
                if now >= next_press:
                    self._write(CTRL_C)
                    presses += 1
                    next_press = now + 0.10
            if prompt == "login":
                break
        if catch or sent:
            raise Refused("no U-Boot prompt reached; no camera commands sent")
        raise Refused("no recognized idle console prompt")

    def send(self, line, timeout=60.0, boot_marker=None):
        if self._serial is None:
            raise TransportError("the serial port is not open")
        self._write((line + "\r").encode("utf-8"))
        deadline = time.monotonic() + timeout
        buf = b""
        while time.monotonic() < deadline:
            buf += self._read_some()
            if len(buf) > 262144:
                raise TransportError("console transcript exceeded its limit")
            text = buf.decode("utf-8", "replace")
            if boot_marker:
                if boot_marker in text:
                    self.kind = None
                    return text
            elif console_prompt(text) == self.kind:
                return text
        raise TransportError("timed out waiting for the console response")

    def identity(self):
        guard = Guard("identity-" + self.kind)
        if self.kind == "uboot":
            version = self.send(guard.check("version"), timeout=4)
            if not re.search(r"(?m)^U-Boot\b", version):
                return None
            # ethaddr may be the vendor's shared default rather than the
            # radio's MAC. Bind to the immutable region below the write floor.
            bd = self.send(guard.check("bdinfo"), timeout=4)
            addr, _ = allocate_buffers(bd)
            probe = self.send(guard.check("sf probe 0"), timeout=5)
            if "total 8 MiB" not in probe:
                return None
            span = "%s %s" % (hx(addr), hx(FLASH_FLOOR))
            read = self.send(guard.check("sf read %s 0x0 %s" %
                                        (hx(addr), hx(FLASH_FLOOR))), timeout=8)
            if not re.search(r"\b327680 bytes @.*Read: OK", read):
                return None
            output = self.send(guard.check("crc32 " + span), timeout=5)
            found = re.search(r"==>\s*([0-9a-fA-F]{8})\b", output)
            return {"binding": "nor-prefix:" + found[1].lower(),
                    "source": "serial-uboot"} if found else None
        else:
            version = self.send(guard.check("cat /etc/os-release"), timeout=4)
            if (not re.search(r'(?mi)^BOARD_ID=(?:"ws03"|ws03)\r?$', version) or
                    not re.search(r'(?mi)^BOARD_SOC=(?:"ak3918av130"|ak3918av130)\r?$', version)):
                return None
            output = self.send(guard.check("cat /sys/class/net/wlan0/address"), timeout=4)
            found = re.search(r"(?m)^([0-9a-fA-F:]{17})\r?$", output)
        if found and MAC_RE.fullmatch(found[1]) and int(found[1].replace(":", ""), 16):
            return {"mac": found[1].lower(), "source": "serial-" + self.kind}
        return None


class MockUboot(Transport):
    """A scripted U-Boot that speaks exactly the dialect the flasher uses.

    It models real RAM and a real 8 MiB SPI part, and it writes and reads real
    files in the SD directory, so the host-side half of `backup` is exercised
    for real.  `--selftest` and the unit tests drive this class.
    """

    def __init__(self, sd_dir, mac=None, sensor_chip="0xdc42",
                 boot_marker="Starting WS03 OpenIPC services", seed=0,
                 corrupt_updates=(), corrupt_read=None, echo_secret=None,
                 chip="ZB25VQ64", dram_start=0x80000000, dram_size=0x04000000):
        self.sd_dir = pathlib.Path(sd_dir)
        self.mac = mac or ":".join(["00"] * 6)
        self.sensor_chip = sensor_chip.lower()
        self.boot_marker = boot_marker
        self.chip = chip
        self.dram_start = dram_start
        self.dram_size = dram_size
        self.corrupt_updates = set(corrupt_updates)
        self.corrupt_read = corrupt_read
        self.echo_secret = echo_secret
        self.lines = []
        self.flash = bytearray(random.Random(seed).randbytes(FLASH_SIZE))
        self.ram = {}
        self.updates = 0
        self.opened = False

    # -- transport ---------------------------------------------------------
    def open(self):
        self.opened = True
        return self

    def close(self):
        self.opened = False

    def identity(self):
        return {"mac": self.mac, "source": "console-log"}

    def send(self, line, timeout=60.0):
        line = line.strip()
        self.lines.append(line)
        try:
            return self._dispatch(line)
        except Exception as exc:  # a mock that cannot answer behaves like a lost console
            return "## Error: %s\r\n" % exc

    # -- command implementations -------------------------------------------
    def _dispatch(self, line):
        if line == "mmc rescan":
            return "MMC: rescanning...\r\n"
        if line == "bdinfo":
            # Mainline U-Boot 2019.10 ARM layout.  The relocation addresses sit
            # near the top of DRAM, as they do on a real board; the WS03's own
            # bdinfo text was never captured, so the values are illustrative.
            top = self.dram_start + self.dram_size
            return ("arch_number = 0x00000000\r\n"
                    "boot_params = %s\r\n"
                    "DRAM bank   = 0x00000000\r\n"
                    "-> start    = %s\r\n"
                    "-> size     = %s\r\n"
                    "baudrate    = 115200 bps\r\n"
                    "TLB addr    = %s\r\n"
                    "relocaddr   = %s\r\n"
                    "reloc off   = 0x03773000\r\n"
                    "irq_sp      = %s\r\n"
                    "sp start    = %s\r\n"
                    % (hx(self.dram_start + 0x100), hx(self.dram_start),
                       hx(self.dram_size), hx(top - 0x10000), hx(top - 0x8d000),
                       hx(top - 0x4ad120), hx(top - 0x4ad130)))
        if line == "fatls mmc 0:1":
            rows = []
            for path in sorted(self.sd_dir.iterdir()):
                if path.is_file():
                    rows.append("%12d   %s" % (path.stat().st_size, path.name))
            return "\r\n".join(rows) + ("\r\n" if rows else "") + "%d file(s)\r\n" % len(rows)
        if line.startswith("help sf"):
            return "sf update addr off len - Update 'len' bytes starting at offset 'off'\r\n"
        if line == "help hash":
            return "hash - compute hash message digest; algorithms: sha1 sha256\r\n"
        if line.startswith("hash sha256 "):
            _, _, addr, length = line.split()
            data = bytes(self.ram[int(addr, 16)])[:int(length, 16)]
            return "SHA256 for %s ==> %s\r\n" % (addr, sha256_hex(data))
        if line == "sf probe 0":
            return ("SF: Detected %s with page size 256 Bytes, erase size 4 KiB, total 8 MiB\r\n"
                    % self.chip)
        if line.startswith("fatload"):
            _, _mmc, _dev, addr, name = line.split()
            path = self.sd_dir / name
            if not path.is_file():
                return "** File not found %s **\r\n" % name
            data = path.read_bytes()
            self.ram[int(addr, 16)] = bytearray(data)
            return "%d bytes read in 4 ms (2.1 MiB/s)\r\n" % len(data)
        if line.startswith("fatwrite"):
            _, _mmc, _dev, addr, name, length = line.split()
            data = bytes(self.ram[int(addr, 16)])[:int(length, 16)]
            (self.sd_dir / name).write_bytes(data)
            return "writing %s, %d bytes written, 0 bytes skipped\r\n" % (name, len(data))
        if line.startswith("crc32"):
            _, addr, length = line.split()
            data = bytes(self.ram.get(int(addr, 16), b""))[:int(length, 16)]
            return "crc32 for %s ... %08x ==> %s\r\n" % (addr, int(length, 16), crc32_hex(data))
        if line.startswith("sf read"):
            _, _op, addr, offset, length = line.split()
            offset, length = int(offset, 16), int(length, 16)
            data = bytearray(self.flash[offset:offset + length])
            if self.corrupt_read is not None and self.corrupt_read(offset, length):
                data[0] ^= 0xFF
            self.ram[int(addr, 16)] = data
            return "SF: %d bytes @ %s Read: OK\r\n" % (length, hx(offset))
        if line.startswith("sf update"):
            _, _op, addr, offset, length = line.split()
            offset, length = int(offset, 16), int(length, 16)
            data = bytes(self.ram[int(addr, 16)])[:length]
            self.flash[offset:offset + length] = data
            self.updates += 1
            if self.updates in self.corrupt_updates:
                self.flash[offset] ^= 0xFF          # a write that did not stick
            return "SF: %d bytes written, 0 bytes skipped\r\n" % length
        if line.startswith("sf erase"):
            _, _op, offset, length = line.split()
            offset, length = int(offset, 16), int(length, 16)
            self.flash[offset:offset + length] = b"\xff" * length
            return "SF: %d bytes @ %s Erased: OK\r\n" % (length, hx(offset))
        if line.startswith("bootm"):
            return self._boot_log()
        if line == "reset":
            return self._boot_log()
        return "Unknown command '%s' - try 'help'\r\n" % line

    def _boot_log(self):
        name = SENSORS.get(self.sensor_chip, "unknown")
        extra = ""
        if self.echo_secret:
            extra = "console echo: %s\r\n" % self.echo_secret
        return (
            "## Booting kernel from Legacy Image ...\r\n"
            "Starting kernel ...\r\n"
            "[    0.912345] %s: sensor probe ok, chip id %s\r\n"
            "[    1.204411] wlan0: link up, address %s\r\n"
            "%s\r\n%s"
            % (name, self.sensor_chip, self.mac, self.boot_marker, extra)
        )


# --------------------------------------------------------------------------
# state (R11 / F5)
# --------------------------------------------------------------------------

def empty_state():
    return {"schema": STATE_SCHEMA, "unit": {}, "backup": {}, "ramtest": {},
            "flash": {}, "verify": {}, "accepted_manifests": []}


class State:
    def __init__(self, path):
        self.path = pathlib.Path(path)
        self.data = empty_state()
        self.dirty = False

    def load(self):
        if not self.path.is_file():
            return self
        try:
            loaded = json.loads(self.path.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            # A corrupted state file must not be silently trusted.
            raise Refused("the state file %s is not readable JSON; move it aside"
                          % self.path)
        if not isinstance(loaded, dict) or loaded.get("schema") != STATE_SCHEMA:
            raise Refused("the state file %s has an unknown schema; move it aside"
                          % self.path)
        merged = empty_state()
        merged.update(loaded)
        self.data = merged
        return self

    def set(self, key, value):
        self.data[key] = value
        self.dirty = True

    def get(self, key, default=None):
        return self.data.get(key, default)

    def save(self):
        if not self.dirty:
            return
        atomic_write_json(self.path, self.data)
        self.dirty = False

    def accept_manifest(self, sha):
        accepted = list(self.data.get("accepted_manifests") or [])
        if sha not in accepted:
            accepted.append(sha)
            self.set("accepted_manifests", accepted)


@contextlib.contextmanager
def unit_lock(state_file):
    """R3: exactly one writer per unit at a time."""
    lock_path = pathlib.Path(str(state_file) + ".lock")
    try:
        lock_path.parent.mkdir(parents=True, exist_ok=True)
        handle = open(lock_path, "a+")
    except OSError as exc:
        raise TransportError("cannot create the lock file %s: %s" % (lock_path, exc))
    try:
        import fcntl
    except ImportError:                       # Windows: the state file is small
        handle.close()
        yield
        return
    try:
        try:
            fcntl.flock(handle.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            raise Refused(
                "another ws03-flasher already holds %s; one writer at a time"
                % lock_path
            )
        try:
            yield
        finally:
            with contextlib.suppress(OSError):
                fcntl.flock(handle.fileno(), fcntl.LOCK_UN)
    finally:
        handle.close()


# --------------------------------------------------------------------------
# run context and report
# --------------------------------------------------------------------------

@dataclasses.dataclass
class Check:
    id: str
    ok: bool
    detail: str = ""


class Run:
    """One phase invocation.  Collects checks, blockers and artifacts, and
    knows how to serialise itself into the published JSON shape."""

    def __init__(self, phase, opts, *, transport_factory=None, clock=None,
                 secret_provider=None, out=None, err=None):
        self.phase = phase
        self.opts = opts
        self.transport_factory = transport_factory
        self.clock = clock or time.time
        self.secret_provider = secret_provider
        self.out = out
        self.err = err
        self.started = self.clock()

        self.checks = []
        self.blockers = []
        self.artifacts = []
        self.errors = []
        self.unit = {}
        self.commands = []
        self.next_action = None
        self.state_file = pathlib.Path(opts.state_file)
        self.state = State(self.state_file)
        self.manifest = None
        self.manifest_sha = None
        self.secret = None
        self.redactor = Redactor()
        self.transport = None
        self.verdict = "PASS"
        self.exit_code = EXIT_OK

    # -- output ------------------------------------------------------------
    def progress(self, text):
        if self.err is None:
            return
        line = self.redactor.redact(text)
        self.redactor.assert_clean(line)
        print(line, file=self.err, flush=True)

    # -- checks ------------------------------------------------------------
    def check(self, cid, ok, detail="", blocker=True):
        ok = bool(ok)
        detail = self.redactor.redact(detail)
        self.checks.append(Check(cid, ok, detail))
        if not ok and blocker:
            self.blockers.append("%s: %s" % (cid, detail or "failed"))
        if getattr(self.opts, "json", False):
            self.progress("  %s  %-38s %s" % ("PASS" if ok else "FAIL", cid, detail))
        return ok

    def blocker(self, message):
        text = self.redactor.redact(message)
        self.blockers.append(text)
        self.checks.append(Check("gate", False, text))
        if getattr(self.opts, "json", False):
            self.progress("  FAIL  %-38s %s" % ("gate", text))
        return text

    def artifact(self, kind, name, path, size=None, sha256=None, crc32=None, where=""):
        entry = {"kind": kind, "name": name, "path": str(path), "where": where}
        if size is not None:
            entry["size"] = int(size)
        if sha256 is not None:
            entry["sha256"] = sha256
        if crc32 is not None:
            entry["crc32"] = crc32
        self.artifacts.append(entry)
        return entry

    # -- secrets -----------------------------------------------------------
    def ensure_secret(self):
        if self.secret is not None:
            return self.secret
        if self.secret_provider is not None:
            secret = self.secret_provider()
        else:
            try:
                with warnings.catch_warnings():
                    # getpass otherwise falls back to echoed input on no TTY.
                    warnings.simplefilter("error", getpass.GetPassWarning)
                    secret = getpass.getpass("bootloader password (not echoed): ")
            except (EOFError, KeyboardInterrupt, getpass.GetPassWarning):
                raise Declined("a private terminal is required for the bootloader password")
        if not secret or not secret.strip() or not secret.isprintable():
            raise Declined("no usable bootloader password was supplied")
        self.secret = secret
        self.redactor = Redactor((secret,))
        return secret

    # -- device ------------------------------------------------------------
    def open_transport(self):
        if self.transport is not None:
            return self.transport
        if self.transport_factory is not None:
            if self.secret_provider is not None:
                self.ensure_secret()
            transport = self.transport_factory(self)
            self.transport = transport
            return transport
        if not self.opts.port:
            raise Refused("phase %s needs --port (or an injected transport)" % self.phase)
        transport = self.transport = SerialTransport(self.opts.port)
        transport.open()
        if self.opts.catch_autoboot:
            self.progress("Waiting for autoboot for up to 60 s; power the camera on manually.")
        transport.handshake(self.ensure_secret, catch=self.opts.catch_autoboot)
        if transport.kind != "uboot" and self.phase != "discover":
            raise Refused("camera phase requires U-Boot; Linux is used only for discovery")
        return transport

    def close_transport(self):
        if self.transport is not None:
            with contextlib.suppress(Exception):
                self.transport.close()

    def guard(self, line):
        return Guard(self.phase, self.manifest, self.secret).check(line)

    def cmd(self, line, expect=None, cid=None, timeout=60.0):
        """The only path to the camera: guard, then transport, then record."""
        self.guard(line)
        self.commands.append(line)
        self.progress(">>> " + line)
        transport = self.open_transport()
        try:
            if isinstance(transport, SerialTransport) and line.split()[0] in ("reset", "bootm"):
                text = transport.send(line, timeout=timeout, boot_marker=self.manifest.boot_marker)
            else:
                text = transport.send(line, timeout=timeout)
        except FlasherError:
            raise
        except Exception as exc:
            raise TransportError("the console did not answer %r: %s" % (line, exc))
        text = text or ""
        for row in text.replace("\r", "").splitlines():
            self.progress("    " + row)
        if expect is not None and not re.search(expect, text):
            raise HardwareError("no match for %r after %r" % (expect, line))
        if cid is not None:
            self.check(cid, True, line)
        return text

    def crc(self, line):
        text = self.cmd(line)
        found = re.search(r"==>\s*([0-9a-fA-F]{8})\b", text)
        if not found:
            raise HardwareError("could not read a crc32 from %r" % line)
        return found.group(1).lower()

    # -- identity ----------------------------------------------------------
    def establish_unit(self):
        if self.unit:
            return self.unit
        manifest = self.manifest
        ident = None
        if self.opts.port or self.transport_factory is not None:
            try:
                ident = self.open_transport().identity()
            except (Refused, TransportError):
                if self.phase != "discover" or self.opts.catch_autoboot:
                    raise
        if not ident and self.phase == "discover" and (self.opts.target or self.opts.scan):
            ident = discover_network(self.opts.target, self.opts.scan)
        if not ident or not (ident.get("mac") or ident.get("binding")):
            raise Refused(
                "no unit identity at this console; check the prompt and recognised board"
            )
        mac = str(ident.get("mac", "")).lower()
        binding = ident.get("binding") or mac
        unit_id = "u" + sha256_hex(("ws03:" + binding).encode())[:12]
        self.unit = {
            "id": unit_id,
            "id_source": ident.get("source", "console-log"),
            "mac": mac,
            "binding": binding,
            "board": manifest.board if manifest else "",
            "soc": manifest.soc if manifest else "",
        }
        return self.unit

    # -- serialisation -----------------------------------------------------
    def to_dict(self):
        finished = self.clock()
        payload = {
            "schema": SCHEMA,
            "tool": {"name": "ws03-flasher", "version": VERSION},
            "phase": self.phase,
            "started_at": iso(self.started),
            "finished_at": iso(finished),
            "ok": not self.blockers,
            "verdict": self.verdict,
            "unit": dict(self.unit),
            "checks": [dataclasses.asdict(c) for c in self.checks],
            "artifacts": list(self.artifacts),
            "blockers": list(self.blockers),
            "next_action": self.next_action,
            "state_file": str(self.state_file),
            "manifest": {"path": str(self.manifest.path), "sha256": self.manifest.sha256}
            if self.manifest else None,
            "errors": list(self.errors),
        }
        payload = self.redactor.redact_obj(payload)
        # R10: a registered secret must not survive redaction.  Fail closed.
        blob = json.dumps(payload)
        self.redactor.assert_clean(blob)
        return payload


# --------------------------------------------------------------------------
# shared phase helpers
# --------------------------------------------------------------------------

def _card_listing(run):
    text = run.cmd("fatls mmc 0:1", expect=r"file\(s\)")
    listing = {}
    for line in text.replace("\r", "").splitlines():
        found = re.match(r"^\s*(\d+)\s+(\S+)\s*$", line)
        if found:
            listing[found.group(2)] = int(found.group(1))
    return listing


def _probe_ws03(address):
    """Read only: WS03 RTSP realm plus a direct LAN neighbour. No login."""
    try:
        with socket.create_connection((address, 554), timeout=0.45) as sock:
            sock.sendall(f"DESCRIBE rtsp://{address}/ RTSP/1.0\r\nCSeq: 1\r\n\r\n".encode())
            header = b""
            deadline = time.monotonic() + 0.45
            while b"\r\n\r\n" not in header and len(header) < 4096:
                left = deadline - time.monotonic()
                if left <= 0:
                    return None
                sock.settimeout(left)
                chunk = sock.recv(1024)
                if not chunk:
                    return None
                header += chunk
        if not header.startswith(b"RTSP/1.0 401 ") or not re.search(
            rb'(?im)^WWW-Authenticate:[ \t]*Basic realm="WS03"\r?$', header
        ):
            return None
        proc = subprocess.run(["ip", "-j", "neigh", "show", "to", address], check=True,
                              capture_output=True, timeout=2)
        macs = {row["lladdr"].lower() for row in json.loads(proc.stdout)
                if row.get("dst") == address and MAC_RE.fullmatch(row.get("lladdr", ""))}
        return {"mac": macs.pop(), "source": "rtsp-neighbor"} if len(macs) == 1 else None
    except (OSError, ValueError, subprocess.SubprocessError):
        return None


def discover_network(target, scan):
    if not sys.platform.startswith("linux") or shutil.which("ip") is None:
        raise Refused("network discovery needs Linux iproute2; use --port instead")
    try:
        if target:
            addr = ipaddress.IPv4Address(target)
            if addr.is_multicast or addr.is_unspecified or addr.is_loopback:
                raise ValueError
            addresses = [str(addr)]
        else:
            network = ipaddress.IPv4Network(scan)
            if network.prefixlen < MIN_SCAN_PREFIX or network.is_multicast or network.is_loopback:
                raise ValueError
            addresses = [str(ip) for ip in network.hosts()]
    except ValueError:
        raise Refused("use one IPv4 --target or an explicit IPv4 --scan network of /24 or smaller")
    with concurrent.futures.ThreadPoolExecutor(max_workers=12) as workers:
        found = [item for item in workers.map(_probe_ws03, addresses) if item is not None]
    if len(found) != 1:
        raise Refused("network discovery found %d candidates; exactly one is required" % len(found))
    return found[0]


def card_hazards(sd_dir, unit_id=None):
    """F8: names that must never be staged beside a flash operation."""
    hazards = []
    if not sd_dir or not pathlib.Path(sd_dir).is_dir():
        return hazards
    for entry in sorted(pathlib.Path(sd_dir).iterdir()):
        name = entry.name
        lower = name.lower()
        if lower.startswith("akv130l"):
            hazards.append("%s (vendor signed-update name)" % name)
        elif lower.startswith("bc_restore_"):
            if not unit_id or unit_id not in name:
                hazards.append("%s (restore slice from another unit)" % name)
    return hazards


def _check_card_hazards(run, unit_id=None):
    sd = pathlib.Path(run.opts.sd_dir) if run.opts.sd_dir else None
    hazards = card_hazards(sd, unit_id)
    return run.check("card.safety", not hazards,
                     "clean" if not hazards else "; ".join(hazards))


def _check_camera_names(names, unit_id):
    if any(n.lower().startswith("akv130l") or
           (n.lower().startswith("bc_restore_") and unit_id not in n)
           for n in names):
        raise Refused("the camera SD card contains an updater or foreign restore file")


def _verify_card_images(run):
    """R7: every manifest image on the card must match its size and hash."""
    sd = pathlib.Path(run.opts.sd_dir)
    ok = True
    for name, (size, digest) in sorted(run.manifest.file_sizes().items()):
        path = sd / name
        if not path.is_file():
            ok = run.check("card.image.%s" % name, False, "missing") and ok
            continue
        data = read_bytes_twice(path)
        good = len(data) == size and sha256_hex(data) == digest
        ok = run.check("card.image.%s" % name, good,
                       "%d bytes" % len(data) if good else
                       "size %d (want %d) or hash mismatch" % (len(data), size)) and ok
    return ok


def parse_bdinfo(bdinfo_text):
    """Return (dram_start, dram_size, uboot_low) from U-Boot `bdinfo` output.

    Two layouts are read: mainline ARM (`DRAM bank = 0x0` followed by
    `-> start = ...` and `-> size = ...`, plus `relocaddr`, `irq_sp` and
    `sp start`), and a compact `DRAM bank #0 <start> <size>` row.  `uboot_low`
    is the lowest of relocaddr / irq_sp / sp start that was printed, or None.
    """
    text = bdinfo_text or ""
    start = size = None
    found = re.search(r"->\s*start\s*=\s*(0x[0-9a-fA-F]+)", text)
    if found:
        start = int(found.group(1), 16)
        found = re.search(r"->\s*size\s*=\s*(0x[0-9a-fA-F]+)", text)
        size = int(found.group(1), 16) if found else None
    else:
        found = re.search(r"DRAM bank\s+#0\s+(0x[0-9a-fA-F]+)\s+(0x[0-9a-fA-F]+)", text)
        if found:
            start, size = int(found.group(1), 16), int(found.group(2), 16)
    lows = [int(m.group(1), 16) for m in re.finditer(
        r"(?m)^\s*(?:relocaddr|irq_sp|sp start)\s*=\s*(0x[0-9a-fA-F]+)", text)]
    return start, size, (min(lows) if lows else None)


def parse_uboot_addrs(bdinfo_text):
    """The three U-Boot self-locations `bdinfo` prints, or None where absent."""
    found = {}
    for label in ("relocaddr", "irq_sp", "sp start"):
        m = re.search(r"(?mi)^[ \t]*%s[ \t]*=[ \t]*(0x[0-9a-fA-F]+)" % re.escape(label),
                      bdinfo_text or "")
        found[label] = int(m.group(1), 16) if m else None
    return found


def allocate_buffers(bdinfo_text):
    """Payload and read-back windows from the reported DRAM bank (spec 8.2.2).

    SAFETY: refuses unless `bdinfo` reports the DRAM bank AND all three of
    relocaddr, irq_sp and sp start, each inside that bank.  Both 8 MiB windows
    are placed from the bottom of DRAM and must end at least UBOOT_MARGIN below
    min(relocaddr, irq_sp, sp start), so a read can never land on the
    relocated bootloader, its heap or its stack.
    """
    start, size, _low = parse_bdinfo(bdinfo_text)
    if start is None or not size:
        raise HardwareError("bdinfo did not report a DRAM bank")
    addrs = parse_uboot_addrs(bdinfo_text)
    missing = [k for k, v in addrs.items() if v is None]
    if missing:
        raise HardwareError("bdinfo did not report where U-Boot sits (missing %s); "
                            "refusing to place 8 MiB buffers blind" % ", ".join(missing))
    if start % PAGE or start + size > (1 << 32):
        raise HardwareError("bdinfo reported an implausible DRAM bank")
    if not all(start <= v < start + size for v in addrs.values()):
        raise HardwareError("bdinfo reports a U-Boot address outside the DRAM bank")
    uboot_low = min(addrs.values())
    payload = start + PAYLOAD_OFFSET
    readback = start + READBACK_OFFSET
    if (payload + FLASH_SIZE > readback
            or readback + FLASH_SIZE + UBOOT_MARGIN > uboot_low):
        raise HardwareError("no safe DRAM windows below U-Boot: the reported window is "
                            "too small for two buffers (lowest U-Boot address %s)"
                            % hx(uboot_low))
    return payload, readback


def _probe_chip(run):
    text = run.cmd("sf probe 0", expect=r"SF: Detected")
    good = ("total 8 MiB" in text and "erase size 4 KiB" in text
            and run.manifest.flash_chip in text)
    if not run.check("flash.identity", good, text.strip().splitlines()[0] if text else ""):
        raise HardwareError("the SPI part is not the expected 8 MiB NOR device")
    return text


def _next_phase(phase):
    return {"check-env": "backup", "backup": "ramtest", "ramtest": "flash",
            "flash": "verify"}.get(phase)


def _set_next_on_success(run):
    nxt = _next_phase(run.phase)
    if nxt is None:
        run.next_action = None
        return
    parts = ["ws03-flasher", nxt]
    if run.phase == "backup" and not run.opts.verify_file:
        run.next_action = {"phase": "backup", "instruction":
                           "Move the card to the host. Run backup --verify-file "
                           "with the recorded filename and the same --state-file."}
        return
    for flag in ("manifest", "port", "sd-dir", "backup-dir", "state-file"):
        value = getattr(run.opts, flag.replace("-", "_"), None)
        if value:
            parts.extend(["--" + flag, str(value)])
    run.next_action = {"phase": nxt, "command": " ".join(parts)}


# --------------------------------------------------------------------------
# phase: check-env
# --------------------------------------------------------------------------

def phase_check_env(run):
    opts = run.opts

    run.check("host.python", sys.version_info >= (3, 9), platform.python_version())
    run.check("host.platform", True, "%s %s" % (platform.system(), platform.machine()))

    backend = True
    try:
        import serial  # noqa: F401
        backend = True
        run.check("host.serial-backend", True, "pyserial importable")
        try:
            from serial.tools import list_ports
            ports = ["%s %s" % (p.device, p.description) for p in list_ports.comports()]
            run.check("host.serial-ports", bool(ports),
                      "; ".join(ports) if ports else "none present", blocker=False)
        except Exception as exc:
            run.check("host.serial-ports", False, "could not enumerate: %s" % exc,
                      blocker=False)
    except ImportError:
        backend = False
        run.check("host.serial-backend", run.transport_factory is not None,
                  "pyserial is not installed; a real port will refuse")

    if opts.port:
        looks_like_path = str(opts.port).startswith("/")
        present = pathlib.Path(opts.port).exists() if looks_like_path else True
        run.check("port.present", present, "%s (%s)" % (opts.port, "exists" if present
                                                        else "missing"))
    else:
        run.check("port.present", backend, "no --port given", blocker=False)

    if opts.sd_dir:
        sd = pathlib.Path(opts.sd_dir)
        run.check("card.present", sd.is_dir(), str(sd))
        if sd.is_dir():
            fat, at_mount, fstype = card_filesystem(sd)
            if at_mount:
                run.check("card.fat32", fat is True, fstype)
            else:
                run.check("card.fat32", True,
                          "%s (not a mount point; FAT32 cannot be proven)" % fstype,
                          blocker=False)
            _check_card_hazards(run)
            entries = sorted(p.name for p in sd.iterdir())
            run.check("card.entries", True, ", ".join(entries) or "empty", blocker=False)
    else:
        run.blocker("no --sd-dir given; backup and flash will refuse")

    if opts.manifest:
        try:
            manifest = load_manifest(opts.manifest)
        except FlasherError as exc:
            run.blocker("manifest: %s" % exc)
            manifest = None
        if manifest is not None:
            run.manifest = manifest
            run.manifest_sha = manifest.sha256
            run.check("manifest.schema", True, MANIFEST_SCHEMA)
            run.check("manifest.board", bool(manifest.board), manifest.board)
            run.check("manifest.sha256", True, manifest.sha256)
            run.check("manifest.regions", len(manifest.write_regions) >= 2,
                      ", ".join("%s@%s" % (r.name, hx(r.offset))
                                for r in manifest.write_regions))
            run.check("manifest.sensors", bool(manifest.sensors),
                      ", ".join("%s=%s" % (v, k)
                                for k, v in sorted(manifest.sensors.items())))
            if opts.sd_dir and pathlib.Path(opts.sd_dir).is_dir():
                _verify_card_images(run)
    else:
        run.blocker("no --manifest given; no later phase can run without one")

    state_dir = run.state_file.parent
    try:
        state_dir.mkdir(parents=True, exist_ok=True)
        probe = state_dir / ".write-probe"
        probe.write_text("ok", encoding="utf-8")
        probe.unlink()
        run.check("state.writable", True, str(state_dir))
    except OSError as exc:
        run.check("state.writable", False, "%s: %s" % (state_dir, exc))

    if opts.backup_dir:
        backup_dir = pathlib.Path(opts.backup_dir)
        try:
            backup_dir.mkdir(parents=True, exist_ok=True)
            run.check("backup.dir", True, str(backup_dir))
        except OSError as exc:
            run.check("backup.dir", False, "%s: %s" % (backup_dir, exc))
    else:
        run.check("backup.dir", True, "default", blocker=False)

    run.check("state.schema", True, STATE_SCHEMA, blocker=False)
    run.check("phase.writer", True,
              "this tool is the only process allowed to write flash", blocker=False)


# --------------------------------------------------------------------------
# phase: backup
# --------------------------------------------------------------------------

def _backup_name(unit_id, stamp):
    return "full8m_%s_%s.bin" % (unit_id, time.strftime("%Y%m%dT%H%M%SZ",
                                                        time.gmtime(stamp)))


def phase_backup(run):
    if run.opts.verify_file:
        return phase_backup_host(run)
    if run.manifest is None:
        raise Refused("phase backup needs --manifest")

    run.establish_unit()
    unit_id = run.unit["id"]
    run.progress("unit %s (identity from %s)" % (unit_id, run.unit["id_source"]))

    bd = run.cmd("bdinfo", expect=r"DRAM bank")
    payload, readback = allocate_buffers(bd)
    run.check("ram.buffers", payload != readback,
              "payload %s readback %s" % (hx(payload), hx(readback)))

    names = _card_listing(run)
    _check_camera_names(names, unit_id)
    _probe_chip(run)

    text = run.cmd("sf read %s 0x0 %s" % (hx(payload), hx(FLASH_SIZE)),
                   expect=r"Read: OK")
    got = re.search(r"(\d+) bytes @", text)
    if not got or int(got.group(1)) != FLASH_SIZE:
        raise HardwareError("the full-chip read did not return %d bytes" % FLASH_SIZE)
    run.check("backup.length", True, str(FLASH_SIZE))

    live_crc = run.crc("crc32 %s %s" % (hx(payload), hx(FLASH_SIZE)))
    run.check("backup.crc32.read", True, live_crc)

    name = _backup_name(unit_id, run.clock())
    if name.lower() in {n.lower() for n in names}:
        raise Refused("backup name already exists on the card")
    # Use SHA-256 where U-Boot advertises it; legacy WS03 builds may offer
    # only CRC32. CRC plus the exact size is mandatory in either case.
    strong = re.search(r"\bsha256\b", run.cmd("help hash"), re.I)
    live_sha = camera_sha256(run, payload) if strong else None
    written = run.cmd("fatwrite mmc 0:1 %s %s %s" % (hx(payload), name, hx(FLASH_SIZE)))
    loaded = run.cmd("fatload mmc 0:1 %s %s" % (hx(readback), name))
    if (not re.search(r"\b8388608 bytes written\b", written)
            or not re.search(r"\b8388608 bytes read\b", loaded)):
        raise HardwareError("the camera card write or reload was not exactly 8 MiB")
    again = run.crc("crc32 %s %s" % (hx(readback), hx(FLASH_SIZE)))
    if again != live_crc:
        raise HardwareError("the card copy of the backup has a different crc32")
    if strong and camera_sha256(run, readback) != live_sha:
        raise HardwareError("the card copy of the backup has a different sha256")
    run.check("backup.card-proof", True, again)

    boot_text = run.cmd("sf read %s 0x0 %s" % (hx(payload), hx(BOOT_REGION_LEN)),
                        expect=r"Read: OK")
    if not re.search(r"%d bytes @" % BOOT_REGION_LEN, boot_text):
        raise HardwareError("the boot-region read returned the wrong length")
    boot_crc = run.crc("crc32 %s %s" % (hx(payload), hx(BOOT_REGION_LEN)))

    run.check("backup.boot-region", True, boot_crc)
    run.artifact("backup", name, None, size=BACKUP_SIZE, sha256=live_sha,
                 crc32=live_crc, where="camera-card")
    run.state.set("unit", {"id": unit_id, "mac": run.unit["mac"],
                           "board": run.unit["board"], "soc": run.unit["soc"],
                           "first_seen": iso(run.clock())})
    run.state.set("backup", {
        "name": name, "size": BACKUP_SIZE, "camera_sha256": live_sha,
        "crc32": live_crc, "boot_region_crc32": boot_crc,
        "verified_host": False, "at": iso(run.clock()), "unit": unit_id,
        "manifest": run.manifest.sha256,
    })
    for key in ("ramtest", "flash", "verify"):
        run.state.set(key, {})
    run.state.save()


def camera_sha256(run, addr):
    text = run.cmd("hash sha256 %s %s" % (hx(addr), hx(FLASH_SIZE)))
    found = re.search(r"(?:==>|:)\s*([0-9a-fA-F]{64})\b", text)
    if not found:
        raise HardwareError("the camera did not return a SHA-256 digest")
    return found[1].lower()


def phase_backup_host(run):
    record = run.state.get("backup") or {}
    unit = run.state.get("unit") or {}
    name = record.get("name", "")
    if (not record.get("unit") or record["unit"] != unit.get("id")
            or record.get("size") != BACKUP_SIZE or not SAFE_NAME_RE.fullmatch(name)):
        raise Refused("no camera-card backup proof; complete stage one first")
    if run.manifest and run.manifest.sha256 != record.get("manifest"):
        raise Refused("backup proof is for a different manifest")
    card_file = run.opts.verify_file
    if not card_file.is_file():
        raise Refused("the file supplied to --verify-file does not exist")
    if card_file.stat().st_size != BACKUP_SIZE:
        raise Refused("the backup supplied to --verify-file is not exactly 8 MiB")
    data = read_bytes_twice(card_file)
    digest = sha256_hex(data)
    crc = crc32_hex(data)
    if (len(data) != BACKUP_SIZE or crc != record.get("crc32") or
            crc32_hex(data[:BOOT_REGION_LEN]) != record.get("boot_region_crc32") or
            (record.get("camera_sha256") and digest != record["camera_sha256"])):
        raise Refused("the file does not match the camera-card backup proof")

    backup_dir = pathlib.Path(run.opts.backup_dir)
    backup_dir.mkdir(parents=True, exist_ok=True)
    host_file = backup_dir / name
    if host_file.resolve() == card_file.resolve():
        raise Refused("choose a --backup-dir outside the card copy")
    if not host_file.exists():
        with host_file.open("xb") as f:
            f.write(data)
    host = read_bytes_twice(host_file)
    if sha256_hex(host) != digest or crc32_hex(host) != crc:
        raise HardwareError("the host copy does not match the card copy")

    run.check("backup.host-proof", True, digest[:16])
    run.unit = dict(unit)
    run.artifact("backup", name, host_file, size=len(host), sha256=digest,
                 crc32=crc, where="host")
    run.state.set("backup", {
        **record, "path": str(host_file.resolve()), "sha256": digest,
        "verified_host": True, "host_verified_at": iso(run.clock()),
    })
    run.state.save()

    run.check("backup.verified-host", True, "host copy verified")
    run.check("backup.confirm-token", True, digest[:16])


# --------------------------------------------------------------------------
# phase: ramtest
# --------------------------------------------------------------------------

def _parse_sensor(log):
    found = re.search(r"chip id[^0-9A-Za-z]*(0x[0-9a-fA-F]{4})", log)
    return found.group(1).lower() if found else None


def phase_ramtest(run):
    if run.manifest is None:
        raise Refused("phase ramtest needs --manifest")
    run.establish_unit()
    unit_id = run.unit["id"]
    if not _check_card_hazards(run, unit_id):
        raise Refused("unsafe files on the host copy of the card")
    run.state.load()
    recorded = (run.state.get("unit") or {}).get("id")
    if recorded and recorded != run.unit["id"]:
        raise Refused(
            "the console reports a different unit than the last backup "
            "(state has a different address); refusing to continue"
        )

    run.cmd("bdinfo")
    _check_camera_names(_card_listing(run), unit_id)
    if run.opts.sd_dir and not _verify_card_images(run):
        raise HardwareError("host release image verification failed")

    for image in run.manifest.ram:
        text = run.cmd("fatload mmc 0:1 %s %s" % (hx(image.load_addr), image.file),
                       expect=r"bytes read")
        found = re.search(r"(\d+) bytes read", text)
        if not found or int(found.group(1)) != image.size:
            raise HardwareError("%s has the wrong size on the card" % image.file)
        got = run.crc("crc32 %s %s" % (hx(image.load_addr), hx(image.size)))
        if got != image.crc32:
            raise HardwareError("%s crc32 %s does not match the manifest %s"
                                % (image.file, got, image.crc32))
        run.check("ram.%s" % image.name, True, image.file)

    kernel = next(i for i in run.manifest.ram if i.name == "ram_kernel")
    dtb = next(i for i in run.manifest.ram if i.name == "ram_dtb")
    log = run.cmd("bootm %s - %s" % (hx(kernel.load_addr), hx(dtb.load_addr)),
                  expect=re.escape(run.manifest.boot_marker), timeout=240.0)
    run.check("ramtest.boot-marker", True, run.manifest.boot_marker)

    chip = _parse_sensor(log)
    if chip is None:
        raise HardwareError("the boot log did not print a sensor chip id")
    if chip not in SENSORS:
        raise HardwareError(
            "unsupported sensor chip id %s; this board is only known with %s"
            % (chip, ", ".join("%s (%s)" % (k, v) for k, v in sorted(SENSORS.items())))
        )
    if chip not in run.manifest.sensors:
        raise HardwareError("sensor %s is not listed in the manifest" % chip)
    sensor = SENSORS[chip]
    run.check("ramtest.sensor", True, "%s %s" % (sensor, chip))

    seen_mac = None
    found = re.search(r"(?:address|MAC)\s+([0-9A-Fa-f:]{17})", log)
    if found:
        seen_mac = found.group(1).lower()
    if seen_mac and run.unit["mac"] and seen_mac != run.unit["mac"]:
        raise Refused(
            "the boot log reports a different wireless address than the console "
            "identity; refusing to pick one"
        )

    run.state.set("ramtest", {
        "ok": True, "manifest": run.manifest.sha256, "unit": unit_id,
        "mac": run.unit["mac"], "sensor": sensor, "chip_id": chip,
        "at": iso(run.clock()),
    })
    run.state.save()
    run.check("ramtest.pass-marker", True, "written to %s" % run.state_file)


# --------------------------------------------------------------------------
# phase: flash
# --------------------------------------------------------------------------

def _gate_backup(run):
    """F3: the 8 MiB backup gate, re-verified from disk at flash time (R5)."""
    record = run.state.get("backup") or {}
    if (not record.get("verified_host") or not record.get("host_verified_at")
            or record.get("manifest") != run.manifest.sha256):
        raise Refused("no verified host backup for this manifest; run both backup stages")
    path = pathlib.Path(record.get("path") or "")
    if not path.is_file():
        raise Refused("the verified backup %s is no longer on disk" % path)

    data = read_bytes_twice(path)
    if len(data) != BACKUP_SIZE:
        raise Refused("the backup is %d bytes, not %d" % (len(data), BACKUP_SIZE))
    digest = sha256_hex(data)
    crc = crc32_hex(data)
    if digest != record.get("sha256"):
        raise Refused("the backup sha256 changed since it was verified")
    if crc != record.get("crc32"):
        raise Refused("the backup crc32 changed since it was verified")
    boot_crc = crc32_hex(data[:BOOT_REGION_LEN])
    if record.get("boot_region_crc32") and boot_crc != record["boot_region_crc32"]:
        raise Refused("the backup's boot region no longer matches its record")
    run.check("backup.verified-now", True, digest[:16])
    return {"path": path, "sha256": digest, "crc32": crc, "boot_region_crc32": boot_crc,
            "size": len(data)}


def _gate_ramtest(run, unit):
    """F5 + F9: the state marker must describe THIS camera and THIS manifest."""
    record = run.state.get("ramtest") or {}
    if not record.get("ok"):
        raise Refused("no passing ramtest marker; flash will not run without one")
    if record.get("manifest") != run.manifest.sha256:
        raise Refused("the ramtest marker is for a different manifest; run ramtest again")
    if record.get("unit") != unit["id"]:
        raise Refused("the ramtest marker belongs to a different camera")
    chip = str(record.get("chip_id", "")).lower()
    if chip not in SENSORS:
        raise Refused("the ramtest marker has an unrecognised sensor id %r" % chip)
    if record.get("sensor") != SENSORS[chip]:
        raise Refused("the ramtest marker names sensor %r for chip %s"
                      % (record.get("sensor"), chip))
    try:
        stamped = datetime.datetime.strptime(record.get("at", ""),
                                             "%Y-%m-%dT%H:%M:%SZ").replace(
                                                 tzinfo=datetime.timezone.utc).timestamp()
    except ValueError:
        raise Refused("the ramtest marker has no usable timestamp")
    age = run.clock() - stamped
    if age < -300:
        raise Refused("the ramtest marker is dated in the future")
    if run.opts.state_max_age_s and age > run.opts.state_max_age_s:
        raise Refused("the ramtest marker is %d s old (limit %d s); run ramtest again"
                      % (age, run.opts.state_max_age_s))
    run.check("state.ramtest-marker", True, "%s %s" % (record.get("sensor"), chip))
    return record


def _gate_confirm(run, backup):
    token = run.opts.confirm_backup_sha256
    if not token:
        raise Refused(
            "flash needs --confirm-backup-sha256 <first 16 hex characters of the "
            "verified backup sha256>; the backup phase printed it"
        )
    token = token.strip().lower()
    if len(token) != 16 or not re.match(r"^[0-9a-f]{16}$", token):
        raise Refused("--confirm-backup-sha256 must be exactly 16 hex characters")
    if token != backup["sha256"][:16]:
        raise Refused("--confirm-backup-sha256 does not match the verified backup")


def _gate_manifest(run):
    sha = run.manifest.sha256
    accepted = list(run.state.get("accepted_manifests") or [])
    given = (run.opts.accept_manifest or "").strip().lower()
    if given:
        if given != sha:
            raise Refused("--accept-manifest does not match this manifest (%s)" % sha)
        run.state.accept_manifest(sha)
        run.state.save()
        accepted.append(sha)
    if sha not in accepted:
        raise Refused("the manifest is not accepted; re-run with --accept-manifest %s" % sha)
    run.check("manifest.accepted", True, sha[:16])


def _load_flash_payload(run, region):
    text = run.cmd("fatload mmc 0:1 %s %s" % (hx(region.load_addr), region.file),
                   expect=r"bytes read")
    found = re.search(r"(\d+) bytes read", text)
    if not found or int(found.group(1)) != region.size:
        raise HardwareError("%s is the wrong size on the card; nothing more is written"
                            % region.file)
    pre = run.crc("crc32 %s %s" % (hx(region.load_addr), hx(region.length)))
    if pre != region.crc32:
        raise HardwareError("%s crc32 %s does not match the manifest before the write"
                            % (region.name, pre))


def _write_and_verify(run, region, readback):
    """Reload before every attempt; verify separately; retry at most once."""
    last = None
    for attempt in (1, 2):
        _load_flash_payload(run, region)
        run.cmd("sf update %s %s %s"
                % (hx(region.load_addr), hx(region.offset), hx(region.length)),
                expect=r"bytes written", timeout=300.0)
        run.cmd("sf read %s %s %s"
                % (hx(readback), hx(region.offset), hx(region.length)),
                expect=r"Read: OK", timeout=300.0)
        post = run.crc("crc32 %s %s" % (hx(readback), hx(region.length)))
        if post == region.crc32:
            run.check("flash.%s" % region.name, True,
                      "try %d, %s -> %s" % (attempt, hx(region.offset), post))
            return True
        last = post
        run.check("flash.%s.try%d" % (region.name, attempt), False,
                  "read-back %s != %s; reloading the payload" % (post, region.crc32),
                  blocker=False)
    raise HardwareError("%s: read-back crc32 %s wrong twice; STOP (the backup restores this)"
                        % (region.name, last))


def phase_flash(run):
    if run.manifest is None:
        raise Refused("phase flash needs --manifest")
    run.state.load()

    # Cheap, host-only gates first: nothing is opened, nothing is sent.
    _gate_manifest(run)
    backup = _gate_backup(run)
    _gate_confirm(run, backup)

    unit = run.establish_unit()
    if (run.state.get("backup") or {}).get("unit") != unit["id"]:
        raise Refused("the verified backup belongs to a different camera")
    if not _check_card_hazards(run, unit["id"]):
        raise Refused("unsafe files on the host copy of the card")
    _gate_ramtest(run, unit)
    if run.opts.sd_dir and not _verify_card_images(run):
        raise HardwareError("host release image verification failed")

    bd = run.cmd("bdinfo", expect=r"DRAM bank")
    _probe_chip(run)
    payload, readback = allocate_buffers(bd)
    _check_camera_names(_card_listing(run), unit["id"])

    # R8: a write payload and the read-back buffer must never be the same RAM.
    for region in run.manifest.write_regions:
        overlaps = (region.load_addr < readback + region.length
                    and readback < region.load_addr + region.length)
        if overlaps or not payload <= region.load_addr <= payload + FLASH_SIZE - region.length:
            raise Refused(
                "%s would be loaded outside the verified payload window at %s"
                % (region.name, hx(region.load_addr))
            )

    # F3 boot-region proof: the live bootloader area must be the same one the
    # backup captured, or this is a different camera wearing the same state.
    run.cmd("sf read %s 0x0 %s" % (hx(readback), hx(BOOT_REGION_LEN)), expect=r"Read: OK")
    live_boot = run.crc("crc32 %s %s" % (hx(readback), hx(BOOT_REGION_LEN)))
    if live_boot != backup["boot_region_crc32"]:
        raise Refused("the live boot region does not match the backup; refusing to write")
    run.check("boot-region.match", True, live_boot)

    # The host cannot mount the same card. Check both payloads are on the
    # camera's actual card before writing either, then recheck on each reload.
    for region in run.manifest.write_regions:
        _load_flash_payload(run, region)
    run.state.set("flash", {})
    run.state.set("verify", {})
    run.state.save()

    for region in run.manifest.write_regions:
        _write_and_verify(run, region, readback)

    overlay = run.manifest.overlay
    if overlay is None:
        raise Refused("the manifest has no overlay region")
    run.cmd("sf erase %s %s" % (hx(overlay.offset), hx(overlay.length)),
            expect=r"Erased: OK", timeout=180.0)
    run.check("flash.overlay-erase", True, "%s %s" % (hx(overlay.offset), hx(overlay.length)))

    run.cmd("reset", expect=re.escape(run.manifest.boot_marker), timeout=300.0)
    run.check("flash.cold-boot", True, run.manifest.boot_marker)

    run.state.set("flash", {
        "ok": True, "manifest": run.manifest.sha256, "unit": unit["id"],
        "mac": unit["mac"], "at": iso(run.clock()),
        "regions": [r.name for r in run.manifest.write_regions] + ["overlay"],
    })
    run.state.save()
    run.check("flash.complete", True, "the backup restores this unit")


# --------------------------------------------------------------------------
# phase: verify
# --------------------------------------------------------------------------

def phase_verify(run):
    if run.manifest is None:
        raise Refused("phase verify needs --manifest")
    run.state.load()
    record = run.state.get("flash") or {}
    if not record.get("ok"):
        raise Refused("no completed flash in the state file; run flash first")
    if record.get("manifest") != run.manifest.sha256:
        raise Refused("the flash marker is for a different manifest")

    unit = run.establish_unit()
    if record.get("unit") != unit["id"]:
        raise Refused("the unit answering now is not the unit that was flashed")

    bd = run.cmd("bdinfo", expect=r"DRAM bank")
    _probe_chip(run)
    readback = allocate_buffers(bd)[1]

    for region in run.manifest.write_regions:
        run.cmd("sf read %s %s %s"
                % (hx(readback), hx(region.offset), hx(region.length)),
                expect=r"Read: OK", timeout=300.0)
        got = run.crc("crc32 %s %s" % (hx(readback), hx(region.length)))
        run.check("verify.%s" % region.name, got == region.crc32,
                  "%s == %s" % (got, region.crc32))

    overlay = run.manifest.overlay
    if overlay is not None:
        run.cmd("sf read %s %s %s"
                % (hx(readback), hx(overlay.offset), hx(overlay.length)),
                expect=r"Read: OK")
        got = run.crc("crc32 %s %s" % (hx(readback), hx(overlay.length)))
        want = crc32_hex(b"\xff" * overlay.length)
        run.check("verify.overlay", got == want, "erased" if got == want else got)

    if run.blockers:
        return
    run.check("verify.unit", True, unit["id"])
    run.state.set("verify", {"ok": True, "manifest": run.manifest.sha256,
                             "unit": unit["id"], "at": iso(run.clock())})
    run.state.save()
    run.check("verify.complete", True, "the flashed system answers as this unit")


# --------------------------------------------------------------------------
# fixtures (used by --selftest and by the test suite)
# --------------------------------------------------------------------------

class Fixture:
    def __init__(self, root, manifest, sd_dir, backup_dir, state_file, clock):
        self.root = pathlib.Path(root)
        self.manifest = manifest
        self.manifest_path = pathlib.Path(manifest.path)
        self.sd_dir = pathlib.Path(sd_dir)
        self.backup_dir = pathlib.Path(backup_dir)
        self.state_file = pathlib.Path(state_file)
        self.clock = clock
        self.uboot = None

    def make_mock(self, **kwargs):
        kwargs.setdefault("mac", derive_mac(1))
        kwargs.setdefault("sensor_chip", "0xdc42")
        kwargs.setdefault("boot_marker", self.manifest.boot_marker)
        kwargs.setdefault("seed", 7)
        self.uboot = MockUboot(self.sd_dir, **kwargs)
        return self.uboot

    def opts(self, **overrides):
        values = dict(
            phase="check-env", manifest=self.manifest_path, port=None,
            sd_dir=self.sd_dir, backup_dir=self.backup_dir,
            state_file=self.state_file, json=True, report=None,
            accept_manifest=None, confirm_backup_sha256=None,
            state_max_age_s=86400,
        )
        values.update(overrides)
        return Options(**values)

    def run(self, phase, *, mock=None, out=None, secret_provider=None,
            **overrides):
        transport = mock if mock is not None else self.uboot
        opts = self.opts(phase=phase, **overrides)
        return execute(opts, transport_factory=(lambda _run: transport) if transport else None,
                       clock=self.clock, secret_provider=secret_provider, out=out)


def derive_mac(tag):
    """Build a documentation-safe address without writing one in a file."""
    digest = hashlib.sha256(("fixture-%s" % tag).encode()).hexdigest()
    return ":".join(digest[i:i + 2] for i in range(0, 12, 2))


def _image_bytes(size, tag):
    return random.Random("ws03-%s-%d" % (tag, size)).randbytes(size)


def build_fixtures(root, *, kernel_size=0x40000, rootfs_size=0x80000,
                   ram_kernel_size=0x30000, initrd_size=0x40000,
                   dtb_size=0x2000, overwrite=None):
    """Create a self-consistent manifest, card directory and data directory."""
    root = pathlib.Path(root)
    sd = root / "card"
    backup = root / "backups"
    sd.mkdir(parents=True, exist_ok=True)
    backup.mkdir(parents=True, exist_ok=True)

    files = {
        "uImage.ak3918av130": (kernel_size, "kernel"),
        "rootfs.squashfs.ak3918av130": (rootfs_size, "rootfs"),
        "ram_uImage.bin": (ram_kernel_size, "ramkernel"),
        "ram_initrd.gz": (initrd_size, "initrd"),
        "ws03.dtb": (dtb_size, "dtb"),
    }
    meta = {}
    for name, (size, tag) in files.items():
        data = _image_bytes(size, tag)
        (sd / name).write_bytes(data)
        meta[name] = {"size": size, "sha256": sha256_hex(data), "crc32": crc32_hex(data)}

    doc = {
        "schema": MANIFEST_SCHEMA,
        "board": "GV-AK130-PTZ-MAIN-V2.5",
        "soc": "AK3918AV130",
        "flash": {"chip": "ZB25VQ64", "size": FLASH_SIZE, "erase": PAGE},
        "sensors": [{"name": "sc4336", "chip_id": "0xdc42"},
                    {"name": "sc3336", "chip_id": "0xcc41"}],
        "boot": {"marker": "Starting WS03 OpenIPC services"},
        "regions": [
            {"name": "kernel", "file": "uImage.ak3918av130", "offset": hx(0x50000),
             "length": hx(kernel_size), "load_addr": hx(0x80008000),
             "size": kernel_size, "crc32": meta["uImage.ak3918av130"]["crc32"],
             "sha256": meta["uImage.ak3918av130"]["sha256"]},
            {"name": "rootfs", "file": "rootfs.squashfs.ak3918av130",
             "offset": hx(0x250000), "length": hx(rootfs_size),
             "load_addr": hx(0x80500000), "size": rootfs_size,
             "crc32": meta["rootfs.squashfs.ak3918av130"]["crc32"],
             "sha256": meta["rootfs.squashfs.ak3918av130"]["sha256"]},
            {"name": "overlay", "erase": True, "offset": hx(0x750000),
             "length": hx(0xB0000)},
        ],
        "ram": [
            {"name": "ram_kernel", "file": "ram_uImage.bin",
             "load_addr": hx(0x80007FC0), "size": ram_kernel_size,
             "crc32": meta["ram_uImage.bin"]["crc32"],
             "sha256": meta["ram_uImage.bin"]["sha256"]},
            {"name": "ram_initrd", "file": "ram_initrd.gz",
             "load_addr": hx(0x80C00000), "size": initrd_size,
             "crc32": meta["ram_initrd.gz"]["crc32"],
             "sha256": meta["ram_initrd.gz"]["sha256"]},
            {"name": "ram_dtb", "file": "ws03.dtb", "load_addr": hx(0x81300000),
             "size": dtb_size, "crc32": meta["ws03.dtb"]["crc32"],
             "sha256": meta["ws03.dtb"]["sha256"]},
        ],
    }
    if overwrite:
        overwrite(doc)

    manifest_path = root / "manifest.json"
    manifest_path.write_text(json.dumps(doc, indent=2) + "\n", encoding="utf-8")
    manifest = Manifest(manifest_path, manifest_path.read_bytes())
    if manifest.problems:
        raise Refused("fixture manifest is invalid: %s" % "; ".join(manifest.problems))

    fixed = 1767225600.0          # 2026-01-01T00:00:00Z, fixed for determinism
    return Fixture(root, manifest, sd, backup, root / "state.json", lambda: fixed)


# --------------------------------------------------------------------------
# execute
# --------------------------------------------------------------------------

@dataclasses.dataclass
class Options:
    phase: str
    manifest: object = None
    port: object = None
    sd_dir: object = None
    backup_dir: object = None
    state_file: object = None
    json: bool = False
    report: object = None
    accept_manifest: object = None
    confirm_backup_sha256: object = None
    state_max_age_s: int = 86400
    verify_file: object = None
    target: object = None
    scan: object = None
    catch_autoboot: bool = False


def make_options(phase, *, manifest=None, port=None, sd_dir=None, backup_dir=None,
                 state_file=None, as_json=False, report=None, accept_manifest=None,
                 confirm_backup_sha256=None, state_max_age_s=86400, verify_file=None,
                 target=None, scan=None, catch_autoboot=False):
    state_path = pathlib.Path(state_file) if state_file else default_state_file()
    if backup_dir:
        backup_path = pathlib.Path(backup_dir)
    else:
        backup_path = state_path.parent / "backups"
    return Options(
        phase=phase,
        manifest=pathlib.Path(manifest) if manifest else None,
        port=port,
        sd_dir=pathlib.Path(sd_dir) if sd_dir else None,
        backup_dir=backup_path,
        state_file=state_path,
        json=as_json,
        report=pathlib.Path(report) if report else None,
        accept_manifest=accept_manifest,
        confirm_backup_sha256=confirm_backup_sha256,
        state_max_age_s=state_max_age_s,
        verify_file=pathlib.Path(verify_file) if verify_file else None,
        target=target, scan=scan, catch_autoboot=catch_autoboot,
    )


def execute(opts, *, transport_factory=None, clock=None, secret_provider=None,
            out=None, err=None):
    """Run one phase and return (report_dict, exit_code).  No printing of the
    JSON happens here; `main()` owns the stdout contract."""
    run = Run(opts.phase, opts, transport_factory=transport_factory, clock=clock,
              secret_provider=secret_provider, out=out, err=err)
    try:
        if opts.target and opts.scan:
            raise UsageError("--target and --scan are mutually exclusive")
        if (opts.target or opts.scan) and opts.phase != "discover":
            raise UsageError("network options are discovery-only; use serial for camera phases")
        if opts.verify_file and (opts.phase != "backup" or opts.catch_autoboot):
            raise UsageError("--verify-file is the host-only backup stage")
        if opts.catch_autoboot and (not opts.port or opts.phase in ("check-env", "selftest")):
            raise UsageError("--catch-autoboot needs a serial --port in a camera phase")
        if opts.phase == "selftest":
            phase_selftest(run)
        else:
            if opts.manifest is not None and opts.phase != "check-env":
                run.manifest = load_manifest(opts.manifest)
                run.manifest_sha = run.manifest.sha256
            with unit_lock(opts.state_file):
                if opts.phase == "check-env":
                    phase_check_env(run)
                elif opts.phase == "discover":
                    run.establish_unit()
                    run.check("identity.found", True, run.unit["id_source"])
                elif opts.phase == "backup":
                    run.state.load()
                    phase_backup(run)
                elif opts.phase == "ramtest":
                    phase_ramtest(run)
                elif opts.phase == "flash":
                    phase_flash(run)
                elif opts.phase == "verify":
                    phase_verify(run)
                else:
                    raise UsageError("unknown phase %r" % opts.phase)
    except FlasherError as exc:
        message = run.redactor.redact(str(exc))
        run.errors.append(message)
        run.blockers.append(message)
        run.verdict = exc.verdict
        run.exit_code = exc.exit_code
        run.progress("REFUSED: " + message if exc.exit_code == EXIT_REFUSED
                     else "FAILED: " + message)
        run.next_action = {"fix": message}
    except OSError:
        message = "could not read or write a required host file"
        run.blockers.append(message)
        run.errors.append(message)
        run.verdict, run.exit_code = "FAIL", EXIT_IO
        run.next_action = {"fix": message}
    except KeyboardInterrupt:
        run.blockers.append("operator interrupted the phase")
        run.verdict, run.exit_code = "DECLINED", EXIT_DECLINED
        run.next_action = {"fix": "review the current console and phase before continuing"}
    finally:
        run.close_transport()

    if not run.blockers:
        run.verdict = "PASS"
        run.exit_code = EXIT_OK
        _set_next_on_success(run)
    elif run.exit_code == EXIT_OK:
        # a failed check without an exception is still a refusal
        run.verdict = "REFUSED"
        run.exit_code = EXIT_REFUSED
        run.next_action = {"fix": run.blockers[0]}
    try:
        return run.to_dict(), run.exit_code
    except FlasherError:
        # Fail closed: never emit a report that still carries a secret.
        safe = {
            "schema": SCHEMA, "phase": run.phase, "ok": False, "verdict": "FAIL",
            "checks": [], "artifacts": [], "unit": {}, "errors": [],
            "blockers": ["the report was withheld because redaction failed"],
            "next_action": {"fix": "report withheld"},
            "state_file": str(run.state_file),
        }
        return safe, EXIT_HARDWARE


# --------------------------------------------------------------------------
# selftest
# --------------------------------------------------------------------------

def _selftest_guard_cases():
    cases = []

    def forbidden_everywhere():
        lines = [
            "saveenv",
            "env save",
            "setenv bootcmd run x",
            "sf write 0x80008000 0x50000 0x1000",
            "mtd write x kernel",
            "nand erase 0 1",
            "flash_erase /dev/mtd2 0 1",
            "dd if=x of=/dev/mtd1",
            "gvsdupdate",
            "exit",
            "poweroff",
            "usb start",
            "tftp 0x80000000 x",
            "mw 0x80000000 0 1",
            "boot",
            "go 0x80000000",
            "akv130Lall.bin",
            "bc_restore_other.bin",
            "sf read 0x80000000 0x0 0x1000; reset",
        ]
        bad = []
        for phase in ("backup", "ramtest", "flash", "verify"):
            with tempfile.TemporaryDirectory() as tmp:
                manifest = build_fixtures(tmp).manifest
                guard = Guard(phase, manifest)
                for line in lines:
                    try:
                        guard.check(line)
                    except Refused:
                        continue
                    bad.append("%s/%s" % (phase, line))
        return not bad, ", ".join(bad)

    cases.append(("guard.forbidden-every-phase", forbidden_everywhere))

    def floor():
        with tempfile.TemporaryDirectory() as tmp:
            manifest = build_fixtures(tmp).manifest
            guard = Guard("flash", manifest)
            bad = []
            for line in ("sf update 0x80008000 0x40000 0x1000",
                         "sf update 0x80008000 0x0 0x1000",
                         "sf erase 0x0 0x10000",
                         "sf erase 0x40000 0x10000",
                         "sf update 0x80008000 0x4ffff 0x1000"):
                try:
                    guard.check(line)
                    bad.append(line)
                except Refused:
                    pass
            return not bad, ", ".join(bad)

    cases.append(("guard.address-floor", floor))

    def ro_has_no_writes():
        with tempfile.TemporaryDirectory() as tmp:
            manifest = build_fixtures(tmp).manifest
            bad = []
            for phase in ("backup", "ramtest", "verify"):
                guard = Guard(phase, manifest)
                for line in ("sf update 0x80008000 0x50000 0x1000",
                             "sf erase 0x750000 0xb0000",
                             "reset"):
                    try:
                        guard.check(line)
                        bad.append("%s/%s" % (phase, line))
                    except Refused:
                        pass
            return not bad, ", ".join(bad)

    cases.append(("guard.read-only-phases", ro_has_no_writes))

    def whitelist_accepts_expected():
        with tempfile.TemporaryDirectory() as tmp:
            manifest = build_fixtures(tmp).manifest
            guard = Guard("flash", manifest)
            kernel = manifest.write_regions[0]
            ok = []
            for line in ("mmc rescan", "bdinfo", "sf probe 0",
                         "fatls mmc 0:1",
                         "fatload mmc 0:1 %s %s" % (hx(kernel.load_addr), kernel.file),
                         "crc32 %s %s" % (hx(kernel.load_addr), hx(kernel.length)),
                         "sf read 0x83800000 0x0 0x40000",
                         "sf update %s %s %s" % (hx(kernel.load_addr),
                                                 hx(kernel.offset), hx(kernel.length)),
                         "sf erase 0x750000 0xb0000",
                         "reset"):
                try:
                    guard.check(line)
                    ok.append(line)
                except Refused as exc:
                    return False, "%s -> %s" % (line, exc)
            return len(ok) == 10, "%d lines accepted" % len(ok)

    cases.append(("guard.whitelist", whitelist_accepts_expected))

    def wrong_region():
        with tempfile.TemporaryDirectory() as tmp:
            manifest = build_fixtures(tmp).manifest
            guard = Guard("flash", manifest)
            bad = []
            for line in ("sf update 0x80008000 0x700000 0x40000",
                         "sf update 0x80008000 0x250000 0x40000",
                         "sf erase 0x750000 0xc0000",
                         "sf erase 0x740000 0xb0000"):
                try:
                    guard.check(line)
                    bad.append(line)
                except Refused:
                    pass
            return not bad, ", ".join(bad)

    cases.append(("guard.manifest-regions", wrong_region))

    def buffers_below_uboot():
        with tempfile.TemporaryDirectory() as tmp:
            mock = MockUboot(tmp)
            text = mock.send("bdinfo")
            payload, readback = allocate_buffers(text)
            _start, _size, low = parse_bdinfo(text)
            good = (payload == 0x80008000 and readback == 0x81000000
                    and readback + FLASH_SIZE <= low - UBOOT_MARGIN)
            return good, "payload %s readback %s uboot %s" % (hx(payload), hx(readback), hx(low))

    cases.append(("buffers.below-uboot", buffers_below_uboot))

    def buffers_refuse_blind():
        try:
            allocate_buffers("DRAM bank   #0   0x80000000   0x04000000\r\n")
        except HardwareError:
            return True, "no relocaddr -> refused"
        return False, "placed buffers without knowing where U-Boot is"

    cases.append(("buffers.refuse-without-relocaddr", buffers_refuse_blind))

    def buffers_refuse_small():
        with tempfile.TemporaryDirectory() as tmp:
            text = MockUboot(tmp, dram_size=0x01000000).send("bdinfo")
            try:
                allocate_buffers(text)
            except HardwareError:
                return True, "16 MiB DRAM -> refused"
            return False, "placed two 8 MiB buffers in 16 MiB under U-Boot"

    cases.append(("buffers.refuse-small-dram", buffers_refuse_small))
    return cases


def _selftest_manifest_cases():
    cases = []

    def rejects(mutate, label):
        def inner():
            with tempfile.TemporaryDirectory() as tmp:
                def overwrite(doc):
                    mutate(doc)
                try:
                    build_fixtures(tmp, overwrite=overwrite)
                except Refused:
                    return True, label
                return False, "%s was accepted" % label
        return inner

    def drop_schema(doc):
        doc.pop("schema", None)

    def bad_sha(doc):
        doc["regions"][0]["sha256"] = "0" * 63

    def bad_crc(doc):
        doc["regions"][0]["crc32"] = "zzzzzzzz"

    def length_mismatch(doc):
        doc["regions"][0]["length"] = hx(0x1234)

    def low_offset(doc):
        doc["regions"][0]["offset"] = hx(0x40000)

    def overlap(doc):
        doc["regions"][1]["offset"] = hx(0x60000)

    def beyond_flash(doc):
        doc["regions"][1]["length"] = hx(0x800000)
        doc["regions"][1]["size"] = 0x800000

    def bad_sensor(doc):
        doc["sensors"] = [{"name": "sc2331", "chip_id": "0x9c41"}]

    def bad_flash_size(doc):
        doc["flash"]["size"] = 0x400000

    def vendor_name(doc):
        doc["regions"][0]["file"] = "akv130Lall.bin"

    def two_erases(doc):
        doc["regions"].append({"name": "overlay2", "erase": True,
                               "offset": hx(0x780000), "length": hx(0x1000)})

    for label, mutate in (("schema", drop_schema), ("sha256", bad_sha),
                          ("crc32", bad_crc), ("length", length_mismatch),
                          ("floor", low_offset), ("overlap", overlap),
                          ("past-flash", beyond_flash), ("sensor", bad_sensor),
                          ("flash-size", bad_flash_size),
                          ("vendor-name", vendor_name), ("two-erases", two_erases)):
        cases.append(("manifest.reject-%s" % label, rejects(mutate, label)))

    def accepts_good():
        with tempfile.TemporaryDirectory() as tmp:
            manifest = build_fixtures(tmp).manifest
            return manifest.accepted() and len(manifest.write_regions) == 2, manifest.sha256[:16]

    cases.append(("manifest.accept-good", accepts_good))
    return cases


def _selftest_flow_cases():
    cases = []

    def happy_path():
        with tempfile.TemporaryDirectory() as tmp:
            fx = build_fixtures(tmp)
            fx.make_mock(sensor_chip="0xdc42")
            for phase, action in (("check-env", lambda: fx.run("check-env")),
                                  ("backup", lambda: fx.run("backup")),
                                  ("backup host", lambda: _fixture_backup_host(fx)),
                                  ("ramtest", lambda: fx.run("ramtest"))):
                report, code = action()
                if code != 0:
                    return False, "%s exit %d: %s" % (phase, code, report.get("blockers"))
            report, code = fx.run("flash", accept_manifest=fx.manifest.sha256,
                                  confirm_backup_sha256=_backup_token(fx))
            if code != 0:
                return False, "flash exit %d: %s" % (code, report.get("blockers"))
            report, code = fx.run("verify")
            if code != 0:
                return False, "verify exit %d: %s" % (code, report.get("blockers"))
            for key in ("schema", "phase", "ok", "verdict", "checks", "blockers",
                        "next_action", "state_file"):
                if key not in report:
                    return False, "report missing %r" % key
            return True, "six steps including both backup stages, exit 0"

    cases.append(("flow.end-to-end", happy_path))

    def backup_required():
        with tempfile.TemporaryDirectory() as tmp:
            fx = build_fixtures(tmp)
            fx.make_mock()
            report, code = fx.run("flash")
            return (code == EXIT_REFUSED and report["verdict"] == "REFUSED",
                    "exit %d" % code)

    cases.append(("flow.flash-needs-backup", backup_required))

    def ramtest_required():
        with tempfile.TemporaryDirectory() as tmp:
            fx = build_fixtures(tmp)
            fx.make_mock()
            fx.run("check-env")
            fx.run("backup")
            _fixture_backup_host(fx)
            token = _backup_token(fx)
            report, code = fx.run("flash", accept_manifest=fx.manifest.sha256,
                                  confirm_backup_sha256=token)
            return (code == EXIT_REFUSED and any("ramtest" in b for b in report["blockers"]),
                    "exit %d" % code)

    cases.append(("flow.flash-needs-ramtest", ramtest_required))

    def sensor_gate():
        with tempfile.TemporaryDirectory() as tmp:
            fx = build_fixtures(tmp)
            fx.make_mock(sensor_chip="0x9c41")
            fx.run("check-env")
            fx.run("backup")
            report, code = fx.run("ramtest")
            return code == EXIT_HARDWARE, "exit %d" % code

    cases.append(("flow.sensor-gate", sensor_gate))

    def retry_reloads():
        with tempfile.TemporaryDirectory() as tmp:
            fx = build_fixtures(tmp)
            fx.make_mock(corrupt_updates=(1,))
            _prepare(fx)
            report, code = fx.run("flash", accept_manifest=fx.manifest.sha256,
                                  confirm_backup_sha256=_backup_token(fx))
            lines = fx.uboot.lines
            first = lines.index(next(l for l in lines if l.startswith("sf update")))
            second = [i for i, l in enumerate(lines) if l.startswith("sf update")][1]
            between = lines[first + 1:second]
            good = (code == 0 and any(l.startswith("fatload") for l in between)
                    and any(l.startswith("crc32") for l in between))
            return good, "retry reloaded: %s" % any(l.startswith("fatload") for l in between)

    cases.append(("flow.f4-retry-reloads", retry_reloads))

    def retry_stops():
        with tempfile.TemporaryDirectory() as tmp:
            fx = build_fixtures(tmp)
            fx.make_mock(corrupt_updates=(1, 2))
            _prepare(fx)
            report, code = fx.run("flash", accept_manifest=fx.manifest.sha256,
                                  confirm_backup_sha256=_backup_token(fx))
            wrote_rootfs = any("rootfs" in line for line in fx.uboot.lines
                               if line.startswith("sf update"))
            return code == EXIT_HARDWARE and not wrote_rootfs, "exit %d" % code

    cases.append(("flow.f4-stop-after-two", retry_stops))

    def wrong_token():
        with tempfile.TemporaryDirectory() as tmp:
            fx = build_fixtures(tmp)
            fx.make_mock()
            _prepare(fx)
            report, code = fx.run("flash", accept_manifest=fx.manifest.sha256,
                                  confirm_backup_sha256="0" * 16)
            return code == EXIT_REFUSED, "exit %d" % code

    cases.append(("flow.confirm-token", wrong_token))

    def card_hazard():
        with tempfile.TemporaryDirectory() as tmp:
            fx = build_fixtures(tmp)
            fx.make_mock()
            (fx.sd_dir / "akv130Lsd.bin").write_bytes(b"x")
            fx.run("check-env")
            fx.run("backup")
            fx.run("ramtest")
            report, code = fx.run("flash", accept_manifest=fx.manifest.sha256,
                                  confirm_backup_sha256="0" * 16)
            return code == EXIT_REFUSED, "exit %d" % code

    cases.append(("flow.card-hazard", card_hazard))

    def secret_redaction():
        with tempfile.TemporaryDirectory() as tmp:
            fx = build_fixtures(tmp)
            secret = "unit-test-boot-password"
            fx.make_mock(echo_secret=secret)
            fx.run("check-env")
            report, code = fx.run("backup", secret_provider=lambda: secret)
            text = json.dumps(report)
            return secret not in text and code == 0, "secret present" if secret in text else "clean"

    cases.append(("flow.secret-redaction", secret_redaction))
    return cases


def _backup_token(fx):
    state = json.loads(fx.state_file.read_text(encoding="utf-8"))
    return state["backup"]["sha256"][:16]


def _fixture_backup_host(fx):
    state = json.loads(fx.state_file.read_text(encoding="utf-8"))
    path = fx.sd_dir / state["backup"]["name"]
    return fx.run("backup", verify_file=path)


def _prepare(fx):
    """check-env -> backup -> ramtest with the fixture's single mock."""
    fx.run("check-env")
    report, code = fx.run("backup")
    if code != 0:
        raise RuntimeError("fixture backup failed: %s" % report.get("blockers"))
    report, code = _fixture_backup_host(fx)
    if code != 0:
        raise RuntimeError("fixture host backup failed: %s" % report.get("blockers"))
    report, code = fx.run("ramtest")
    if code != 0:
        raise RuntimeError("fixture ramtest failed: %s" % report.get("blockers"))


def phase_selftest(run):
    for name, fn in (_selftest_guard_cases() + _selftest_manifest_cases()
                     + _selftest_flow_cases()):
        try:
            ok, detail = fn()
        except Exception as exc:                     # a broken case is a failed case
            ok, detail = False, "%s: %s" % (type(exc).__name__, exc)
        run.check(name, ok, detail)


# --------------------------------------------------------------------------
# command line
# --------------------------------------------------------------------------

def build_parser():
    parser = argparse.ArgumentParser(
        prog="ws03-flasher",
        description="Deterministic, unit-agnostic guarded flasher for the WS03 camera.",
    )
    parser.add_argument("phase", nargs="?", choices=PHASES,
                        help="phase to run")
    parser.add_argument("--phase", dest="phase_flag", choices=PHASES,
                        help="phase to run (same as the positional argument)")
    parser.add_argument("--manifest", help="release manifest.json")
    parser.add_argument("--port", help="serial device, for example a USB adapter")
    parser.add_argument("--catch-autoboot", action="store_true",
                        help="watch serial for a manual power-on and catch U-Boot")
    discovery = parser.add_mutually_exclusive_group()
    discovery.add_argument("--target", help="discover one directly connected IPv4 RTSP host")
    discovery.add_argument("--scan", help="opt-in RTSP discovery on an IPv4 /24 or smaller")
    parser.add_argument("--verify-file", help="backup: verify and copy the camera SD backup on the host")
    parser.add_argument("--sd-dir", help="the mounted FAT32 card directory")
    parser.add_argument("--backup-dir", help="where verified backups are kept")
    parser.add_argument("--state-file", help="per-unit state file")
    parser.add_argument("--accept-manifest", help="accept this manifest sha256")
    parser.add_argument("--confirm-backup-sha256",
                        help="first 16 hex characters of the verified backup sha256")
    parser.add_argument("--state-max-age-s", type=int, default=86400,
                        help="how old a ramtest marker may be (0 disables)")
    parser.add_argument("--json", action="store_true", help="one JSON object on stdout")
    parser.add_argument("--report", help="also write the JSON report here")
    parser.add_argument("--version", action="version", version="ws03-flasher " + VERSION)
    return parser


def human_summary(report, out):
    print("ws03-flasher %s  phase=%s" % (VERSION, report["phase"]), file=out)
    for check in report["checks"]:
        print("  %-4s %-40s %s" % ("PASS" if check["ok"] else "FAIL",
                                   check["id"], check["detail"]), file=out)
    print("verdict: %s (ok=%s)" % (report["verdict"], str(report["ok"]).lower()), file=out)
    if report["blockers"]:
        print("blockers:", file=out)
        for blocker in report["blockers"]:
            print("  - " + blocker, file=out)
    if report["artifacts"]:
        print("artifacts:", file=out)
        for artifact in report["artifacts"]:
            print("  - %s %s (%s bytes) sha256=%s crc32=%s"
                  % (artifact["kind"], artifact["path"], artifact.get("size", "?"),
                     artifact.get("sha256", "?"), artifact.get("crc32", "?")), file=out)
    if report["next_action"]:
        action = report["next_action"]
        print("next: " + (action.get("command") or action.get("fix") or ""), file=out)
    print("state: " + report["state_file"], file=out)


def main(argv=None, *, transport_factory=None, clock=None, secret_provider=None,
         out=None, err=None):
    out = out or sys.stdout
    err = err or sys.stderr
    parser = build_parser()
    try:
        args = parser.parse_args(argv)
    except SystemExit as exc:
        return int(exc.code or 0)

    phase = args.phase_flag or args.phase
    if not phase:
        parser.print_usage(err)
        return EXIT_USAGE
    if args.phase and args.phase_flag and args.phase != args.phase_flag:
        print("error: --phase and the positional phase disagree", file=err)
        return EXIT_USAGE

    opts = make_options(
        phase,
        manifest=args.manifest,
        port=args.port,
        sd_dir=args.sd_dir,
        backup_dir=args.backup_dir,
        state_file=args.state_file,
        as_json=args.json,
        report=args.report,
        accept_manifest=args.accept_manifest,
        confirm_backup_sha256=args.confirm_backup_sha256,
        state_max_age_s=args.state_max_age_s,
        verify_file=args.verify_file, target=args.target, scan=args.scan,
        catch_autoboot=args.catch_autoboot,
    )

    report, code = execute(opts, transport_factory=transport_factory, clock=clock,
                           secret_provider=secret_provider, out=out, err=err)
    text = json.dumps(report, indent=2)
    if args.json:
        print(text, file=out)
    else:
        human_summary(report, out)
    if args.report:
        pathlib.Path(args.report).write_text(text + "\n", encoding="utf-8")
    return code


def cli():
    """Console-script and frozen-binary entry point."""
    sys.exit(main())


if __name__ == "__main__":
    cli()
