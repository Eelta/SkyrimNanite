"""Offline check of SkyrimNanite's engine sites against Address Library tables and executables.

Reads only files. Never starts the game, never needs a GPU.

    python -I scripts/runtime_audit.py --addrlib DIR [--addrlib DIR ...] [--exe SkyrimSE.exe ...] [--json out.json]

Match CommonLib's exact table filename and header to the executable version.
An executable can also be read directly from a ZIP containing one SkyrimSE.exe.

  entry    the first instructions can be copied by SafePrologueLength (as SafeHook.h does)
  prologue the exact bytes the plugin requires before installing a guard
  call5    a direct call to the expected function where its ID is known
  window   a byte pattern occurs exactly once in the guard's search window
  release  the unique DetachAll release pattern is followed by the expected call
  vtable   the slot points to the expected executable function
  data     the singleton address belongs to the image
  function a getter address belongs to an executable section

The presence of .bind is informational. Always report mismatches individually.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import re
import struct
import sys
import zipfile
from dataclasses import dataclass, field
from pathlib import Path

# ---------------------------------------------------------------------------
# Address Library
# ---------------------------------------------------------------------------


@dataclass
class Table:
    path: Path
    format: int
    version: tuple[int, int, int, int]
    name: str
    offsets: dict[int, int]
    sha256: str = ""

    def rva(self, ident: int) -> int:
        return self.offsets.get(ident, 0)

    @property
    def version_string(self) -> str:
        return ".".join(str(v) for v in self.version)

    @property
    def canonical_name(self) -> str:
        prefix = "version" if self.version[1] == 5 else "versionlib"
        return f"{prefix}-{self.version_string.replace('.', '-')}.bin"


def _decode_v2(b: bytes, pos: int) -> tuple[tuple[int, ...], str, dict[int, int]]:
    def rd(fmt):
        nonlocal pos
        v = struct.unpack_from(fmt, b, pos)
        pos += struct.calcsize(fmt)
        return v[0] if len(v) == 1 else v

    version = rd("<4i")
    name_len = rd("<i")
    if not 0 < name_len <= len(b) - pos - 8:
        raise ValueError("invalid image name length")
    name = b[pos:pos + name_len].decode("ascii", "replace")
    pos += name_len
    psize = rd("<i")
    count = rd("<i")
    if psize != 8 or not 0 < count <= len(b) - pos:
        raise ValueError("invalid pointer size or address count")
    out: dict[int, int] = {}
    pid = poff = 0
    for _ in range(count):
        t = rd("<B")
        lo, hi = t & 0xF, t >> 4
        if lo == 0: i = rd("<Q")
        elif lo == 1: i = pid + 1
        elif lo == 2: i = pid + rd("<B")
        elif lo == 3: i = pid - rd("<B")
        elif lo == 4: i = pid + rd("<H")
        elif lo == 5: i = pid - rd("<H")
        elif lo == 6: i = rd("<H")
        elif lo == 7: i = rd("<I")
        else: raise ValueError(f"bad id encoding {lo}")
        tp = poff // psize if hi & 8 else poff
        h = hi & 7
        if h == 0: o = rd("<Q")
        elif h == 1: o = tp + 1
        elif h == 2: o = tp + rd("<B")
        elif h == 3: o = tp - rd("<B")
        elif h == 4: o = tp + rd("<H")
        elif h == 5: o = tp - rd("<H")
        elif h == 6: o = rd("<H")
        else: o = rd("<I")
        if hi & 8:
            o *= psize
        out[i] = o
        pid, poff = i, o
    return version, name, out


def _decode_v5(b: bytes, pos: int) -> tuple[tuple[int, ...], str, dict[int, int]]:
    version = struct.unpack_from("<4I", b, pos)
    pos += 16
    name = b[pos:pos + 64].split(b"\0", 1)[0].decode("ascii", "replace")
    pos += 64
    psize, data_format, count = struct.unpack_from("<3i", b, pos)
    pos += 12
    if psize != 8 or data_format != 0 or count <= 0:
        raise ValueError("unsupported format 5 header")
    if len(b) < pos + 4 * count:
        raise ValueError("format 5 table is truncated")
    dense = struct.unpack_from(f"<{count}I", b, pos)
    return version, name, {i: o for i, o in enumerate(dense) if o}


def load_table(path: Path) -> Table:
    b = Path(path).read_bytes()
    fmt = struct.unpack_from("<i", b, 0)[0]
    if fmt in (1, 2):
        version, name, offsets = _decode_v2(b, 4)
    elif fmt == 5:
        version, name, offsets = _decode_v5(b, 4)
    else:
        raise ValueError(f"{path.name}: unsupported address library format {fmt}")
    return Table(Path(path), fmt, tuple(int(v) for v in version), name, offsets, hashlib.sha256(b).hexdigest().upper())


# ---------------------------------------------------------------------------
# What the plugin touches. (SE ID, AE ID); None where a runtime has no such site.
# Keep in step with SkyrimHookLayer.cpp, TerrainHandoff.cpp and TerrainNodeGuards.h.
# ---------------------------------------------------------------------------

AE_UPDATE_OBJECTS_NULL_BRANCH = bytes([
    0x48, 0x8B, 0x40, 0x28, 0x48, 0x85, 0xC0, 0x74, 0x12, 0x45, 0x84, 0xED, 0x74, 0x0D,
    0x48, 0x8B, 0x40, 0x08, 0x83, 0xA0, 0xF4, 0x00, 0x00, 0x00, 0xFE, 0xEB, 0x0B,
    0x48, 0x8B, 0x40, 0x08, 0x83, 0x88, 0xF4, 0x00, 0x00, 0x00, 0x01])
AE_DETACH_ALL_RELEASE = bytes([0x48, 0x8B, 0x4B, 0x28, 0x48, 0x85, 0xC9, 0x74, 0x09, 0x48, 0x89, 0x6B, 0x28])
SE_DETACH_ALL_RELEASE = bytes([0x48, 0x8B, 0x53, 0x28, 0x48, 0x85, 0xD2, 0x74, 0x17, 0x48, 0x89, 0x6B, 0x28])


@dataclass
class Site:
    name: str
    kind: str
    se: int | None
    ae: int | None
    offset: tuple[int, int] = (0, 0)  # (SE, AE) displacement inside the function
    expect: bytes | tuple[bytes | None, bytes | None] | None = None
    slot: int = 0
    window: tuple[int, int] = (0, 0)
    ae1799: int | None = None      # replacement AE ID from 1.7.99 (format 5 tables)
    ae1799_expect: bytes | None = None
    targets: tuple[int | None, int | None] = (None, None)  # SE, AE expected target IDs
    note: str = ""

    def ident(self, version: tuple[int, ...]) -> int | None:
        if version[1] == 5:
            return self.se
        if self.ae1799 is not None and (version[1], version[2]) >= (7, 99):
            return self.ae1799
        return self.ae

    def expected(self, version: tuple[int, ...]) -> bytes | None:
        if self.ae1799_expect is not None and (version[1], version[2]) >= (7, 99):
            return self.ae1799_expect
        if isinstance(self.expect, tuple):
            return self.expect[0] if version[1] == 5 else self.expect[1]
        return self.expect

    def displacement(self, version: tuple[int, ...]) -> int:
        return self.offset[0] if version[1] == 5 else self.offset[1]

    def target_id(self, version: tuple[int, ...]) -> int | None:
        return self.targets[0] if version[1] == 5 else self.targets[1]


INVENTORY: list[Site] = [
    # Frame boundary and world draw.
    Site("Renderer::Begin", "entry", 75460, 77245),
    Site("Renderer::End", "entry", 75461, 77246),
    Site("Renderer::End present call", "call5", 75461, 77246, offset=(9, 9), targets=(None, 109135),
         note="fallback when the entry detour is refused"),
    Site("SetupAndDrawPass", "entry", 100854, 107644),
    Site("ShadowMasks", "entry", 100422, 107140),
    Site("Main::RenderWorld deferred call", "call5", 99938, 106583, offset=(0x319, 0x308), targets=(99942, 106587),
         note="Community Shaders' blended-decals call; hooked for native lighting, ground shadows, early 3D World Map, or dormant CS beside ENB"),
    Site("Main::RenderWorld anchor call", "call5", 99938, 106583, offset=(0x8E, 0x84), targets=(None, 106609),
         note="identifies the owner of the render-world start call"),
    # Object LOD null-block guards.
    Site("BGSObjectBlock::Attach", "entry", 30741, 31581),
    Site("BGSObjectBlock::Prepare", "entry", 30746, 31587),
    Site("BGSObjectBlock::Detach", "entry", 30739, 31577),
    Site("BGSQueuedObjectInitialLoad::Finish", "prologue", 31100, 31908,
         expect=(bytes([0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0x41, 0x08]),
                 bytes([0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0x51, 0x18]))),
    Site("BGSTerrainNode::UpdateObjects null branch", "window", 31050, 31837,
         window=(0x29B, 0x344), expect=AE_UPDATE_OBJECTS_NULL_BRANCH),
    Site("BGSTerrainNode::UpdateActiveGridObjectSubsegments", "prologue", 31060, 31847,
         expect=(bytes([0x48, 0x89, 0x4C, 0x24, 0x08, 0x55, 0x56, 0x41, 0x54, 0x48, 0x83, 0xEC, 0x70]),
                 bytes([0x48, 0x89, 0x4C, 0x24, 0x08, 0x55, 0x56, 0x57, 0x48, 0x83, 0xEC, 0x70])),
         ae1799=523589,
         ae1799_expect=bytes([0x48, 0x89, 0x4C, 0x24, 0x08, 0x53, 0x55, 0x56, 0x57, 0x41, 0x54,
                              0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x58])),
    Site("BGSTerrainNode::DetachAll", "prologue", 31052, 31839,
         expect=bytes([0x40, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x48, 0xC7, 0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF])),
    Site("BGSTerrainNode::DetachAll release", "release", 31052, 31839, targets=(None, 31633),
         window=(0x265, 0x1FB), expect=(SE_DETACH_ALL_RELEASE, AE_DETACH_ALL_RELEASE)),
    Site("BGSTerrainNode::EnterMapMode", "prologue", 31062, 31853,
         expect=bytes([0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x30])),
    Site("BGSTerrainNode::ExitMapMode", "prologue", 31063, 31854,
         expect=bytes([0x40, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x8B, 0x41, 0x40, 0x48])),
    Site("BGSTerrainNode::SetVisible", "prologue", 31065, 31857,
         expect=bytes([0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x20])),
    # Virtual tables (CommonLib VTABLE_* IDs).
    Site("BSShaderAccumulator vtable slot 0x2A", "vtable", 304459, 254680, slot=0x2A, targets=(99936, 106581)),
    Site("BSShadowDirectionalLight vtable slot 0x0A", "vtable", 305885, 255466, slot=0x0A, targets=(101495, 108489)),
    Site("BSShadowFrustumLight vtable slot 0x0A", "vtable", 305929, 255531, slot=0x0A, targets=(101613, 108616)),
    Site("BSShadowParabolicLight vtable slot 0x0A", "vtable", 305934, 255534, slot=0x0A, targets=(101624, 108627)),
    Site("BSTriShape vtable slot 0x34", "vtable", 286165, 237195, slot=0x34, targets=(69542, 70926)),
    Site("BGSQueuedObjectInitialLoad vtable slot 2", "vtable", 255519, 204782, slot=2, targets=(31100, 31908)),
    # Singletons and functions reached through CommonLib.
    Site("TES singleton", "data", 516923, 403450),
    Site("PlayerCharacter singleton", "data", 517014, 403521),
    Site("BSShaderManager::State singleton", "data", 513211, 390951),
    Site("RendererShadowState singleton", "data", 524773, 388819),
    Site("UI singleton", "data", 514178, 400327),
    Site("TESWaterSystem singleton", "data", 514290, 400450),
    Site("Main singleton", "data", 516943, 403449),
    Site("TESDataHandler singleton", "data", 514141, 400269),
    Site("Sky::GetSingleton", "function", 13789, 13878),
    Site("PlayerCamera singleton", "data", 514642, 400802),
    Site("ImageSpaceManager singleton", "data", 527731, 414660),
    Site("Calendar singleton", "data", 514287, 400447),
    Site("BSGraphics::State singleton", "data", 524998, 411479),
    Site("BSGraphics::Renderer singleton", "data", 524907, 411393),
    Site("ScriptEventSourceHolder::GetSingleton", "function", 14108, 14298),
    Site("INISettingCollection singleton", "data", 524557, 411155),
    Site("INIPrefSettingCollection singleton", "data", 523673, 410219),
    Site("BSInputDeviceManager singleton", "data", 516574, 402776),
]


def coverage(table: Table) -> list[dict]:
    rows = []
    for site in INVENTORY:
        ident = site.ident(table.version)
        rva = table.rva(ident) if ident is not None else 0
        target = site.target_id(table.version)
        ok = (ident is None or bool(rva)) and (target is None or bool(table.rva(target)))
        rows.append({"site": site.name, "id": ident, "rva": rva, "expected_id": target, "ok": ok})
    return rows


# ---------------------------------------------------------------------------
# Executable
# ---------------------------------------------------------------------------


@dataclass
class Section:
    name: str
    rva: int
    vsize: int
    raw: int
    rsize: int
    flags: int

    @property
    def executable(self) -> bool:
        return bool(self.flags & 0x20000000)


@dataclass
class Image:
    path: Path
    data: bytes
    image_base: int
    sections: list[Section]
    file_version: tuple[int, int, int, int] | None
    sha256: str = ""
    notes: list[str] = field(default_factory=list)

    def section(self, rva: int) -> Section | None:
        for s in self.sections:
            if s.rva <= rva < s.rva + (s.vsize or s.rsize):
                return s
        return None

    def read(self, rva: int, n: int) -> bytes | None:
        s = self.section(rva)
        if s is None:
            return None
        off = rva - s.rva
        if off + n > min(s.rsize, s.vsize or s.rsize) or s.raw + off + n > len(self.data):
            return None
        return self.data[s.raw + off:s.raw + off + n]

    def executable(self, rva: int) -> bool:
        s = self.section(rva)
        return s is not None and s.executable


def _string_version(data: bytes) -> tuple[int, int, int, int] | None:
    # CommonLib (REL::GetFileVersion) and SKSE read the "ProductVersion" string. SE 1.5.97 keeps
    # 1.0.0.0 in VS_FIXEDFILEINFO and the real version only in the string table.
    key = "ProductVersion\0".encode("utf-16-le")
    at = data.find(key)
    if at < 0:
        return None
    at += len(key)
    while at + 1 < len(data) and data[at:at + 2] == b"\0\0":
        at += 2
    end = data.find(b"\0\0", at)
    while end >= 0 and (end - at) % 2:
        end = data.find(b"\0\0", end + 1)
    text = data[at:end].decode("utf-16-le", "replace")
    m = re.match(r"\s*(\d+)[.,]\s*(\d+)[.,]\s*(\d+)(?:[.,]\s*(\d+))?", text)
    return tuple(int(g or 0) for g in m.groups()) if m else None


def _file_version(data: bytes) -> tuple[int, int, int, int] | None:
    if (v := _string_version(data)) is not None:
        return v
    # VS_FIXEDFILEINFO follows the UTF-16 key "VS_VERSION_INFO". Other resources can carry the same signature.
    key = "VS_VERSION_INFO".encode("utf-16-le")
    at = data.find(key)
    while at >= 0:
        sig = data.find(struct.pack("<I", 0xFEEF04BD), at, at + 64)
        if sig >= 0:
            ms, ls = struct.unpack_from("<II", data, sig + 8)
            return (ms >> 16, ms & 0xFFFF, ls >> 16, ls & 0xFFFF)
        at = data.find(key, at + 1)
    return None


def load_image(path: Path) -> Image:
    path = Path(path)
    if path.suffix.lower() == ".zip":
        with zipfile.ZipFile(path) as archive:
            entries = [e for e in archive.infolist() if not e.is_dir()
                       and Path(e.filename).name.lower() == "skyrimse.exe"]
            if len(entries) != 1 or entries[0].file_size > 128 * 1024 * 1024:
                raise ValueError(f"{path}: expected one SkyrimSE.exe up to 128 MiB")
            data = archive.read(entries[0])
    else:
        data = path.read_bytes()
    if data[:2] != b"MZ":
        raise ValueError(f"{path}: not a PE file")
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    if data[pe:pe + 4] != b"PE\0\0":
        raise ValueError(f"{path}: bad PE signature")
    machine, nsec = struct.unpack_from("<HH", data, pe + 4)
    if machine != 0x8664:
        raise ValueError(f"{path}: expected x64")
    opt_size, = struct.unpack_from("<H", data, pe + 20)
    opt = pe + 24
    if struct.unpack_from("<H", data, opt)[0] != 0x20B:
        raise ValueError(f"{path}: not PE32+")
    image_base, = struct.unpack_from("<Q", data, opt + 24)
    sections = []
    for i in range(nsec):
        o = opt + opt_size + 40 * i
        name = data[o:o + 8].rstrip(b"\0").decode("ascii", "replace")
        vsize, rva, rsize, raw = struct.unpack_from("<IIII", data, o + 8)
        flags, = struct.unpack_from("<I", data, o + 36)
        sections.append(Section(name, rva, vsize, raw, rsize, flags))
    resource = next((s for s in sections if s.name == ".rsrc"), None)
    version = _file_version(data[resource.raw:resource.raw + resource.rsize] if resource else data)
    img = Image(path, data, image_base, sections, version, hashlib.sha256(data).hexdigest().upper())
    if any(s.name == ".bind" for s in sections):
        img.notes.append(".bind section present")
    return img


# Port of snan::skse::guards::SafePrologueLength (TerrainNodeGuards.h). Keep the two in step.
def safe_prologue_length(code: bytes) -> int:
    size = len(code)

    def modrm_len(at: int) -> int:
        if at >= size:
            return 0
        mod, rm = code[at] >> 6, code[at] & 7
        if mod == 0 and rm == 5:
            return 0
        n = 1
        if mod != 3 and rm == 4:
            if at + 1 >= size:
                return 0
            if mod == 0 and (code[at + 1] & 7) == 5:
                return 0
            n += 1
        return n + (1 if mod == 1 else 4 if mod == 2 else 0)

    at = 0
    while at < 5:
        if at >= size:
            return 0
        i = at
        rex_w = False
        if code[i] == 0x66:
            i += 1
            if i >= size:
                return 0
        if code[i] & 0xF0 == 0x40:
            rex_w = bool(code[i] & 0x08)
            i += 1
            if i >= size:
                return 0
        op = code[i]
        if 0x50 <= op <= 0x57 or op == 0x90:
            n = 1
        elif op == 0x6A:
            n = 2
        elif 0xB8 <= op <= 0xBF:
            n = 1 + (8 if rex_w else 4)
        elif op == 0x0F and i + 1 < size and code[i + 1] in (0xB6, 0xB7):
            m = modrm_len(i + 2)
            if not m:
                return 0
            n = 2 + m
        elif op in (0x89, 0x8B, 0x8D, 0x31, 0x33, 0x30, 0x32, 0x84, 0x85, 0x01, 0x03, 0x29, 0x2B):
            m = modrm_len(i + 1)
            if not m:
                return 0
            n = 1 + m
        elif op in (0x83, 0x81):
            m = modrm_len(i + 1)
            if not m:
                return 0
            n = 1 + m + (1 if op == 0x83 else 4)
        elif op == 0xC7:
            m = modrm_len(i + 1)
            if not m:
                return 0
            n = 1 + m + 4
        else:
            return 0
        at = i + n
    return at if at <= size else 0


def find_unique(haystack: bytes, needle: bytes) -> int | None:
    first = haystack.find(needle)
    if first < 0 or haystack.find(needle, first + 1) >= 0:
        return None
    return first


def check_target(row: dict, target: int, table: Table, img: Image, reverse: dict[int, int]) -> dict:
    slot = row["kind"] == "vtable"
    key = "target" if slot else "callee"
    row[key] = hex(target)
    row[key + "_id"] = reverse.get(target)
    expected = row["expected_id"]
    if expected is not None:
        expected_rva = table.rva(expected)
        if not expected_rva:
            return {**row, "status": "missing-target-id"}
        row["expected_rva"] = hex(expected_rva)
        # Multiple IDs can share an RVA. Compare addresses, not an arbitrary reverse lookup.
        if expected_rva != target:
            return {**row, "status": "wrong-slot" if slot else "wrong-callee"}
    if not img.executable(target):
        return {**row, "status": "bad-slot" if slot else "bad-callee"}
    return {**row, "status": "ok"}


def check_site(site: Site, table: Table, img: Image, reverse: dict[int, int]) -> dict:
    version = table.version
    ident = site.ident(version)
    row = {"site": site.name, "kind": site.kind, "id": ident, "expected_id": site.target_id(version)}
    if site.note:
        row["note"] = site.note
    if ident is None:
        return {**row, "status": "n/a"}
    base = table.rva(ident)
    if not base:
        return {**row, "status": "missing-id"}
    rva = base + site.displacement(version)
    row["rva"] = f"0x{rva:X}"
    if not img.section(rva):
        return {**row, "status": "outside-image"}
    if site.kind in ("vtable", "data"):
        if img.executable(rva):
            return {**row, "status": "expected-data"}
    elif not img.executable(rva):
        return {**row, "status": "expected-code"}
    if site.kind in ("data", "function"):
        return {**row, "status": "ok"}
    if site.kind == "vtable":
        raw = img.read(base + 8 * site.slot, 8)
        if raw is None:
            return {**row, "status": "unreadable"}
        target = struct.unpack("<Q", raw)[0] - img.image_base
        return check_target(row, target, table, img, reverse)
    if site.kind in ("window", "release"):
        lo = site.window[0] if version[1] == 5 else site.window[1]
        code = img.read(base, lo)
        expect = site.expected(version)
        if code is None or expect is None:
            return {**row, "status": "unreadable"}
        at = find_unique(code, expect)
        if at is None:
            return {**row, "status": "pattern-missing", "count": code.count(expect)}
        row["match"] = f"+0x{at:X}"
        if site.kind == "window":
            return {**row, "status": "ok"}
        at += len(expect)
        if version[1] == 5:
            # SE loads the manager and adds the pool offset before the call (FindSeDetachAllReleaseSite).
            if code[at:at + 3] != b"\x48\x8B\x0D" or code[at + 7:at + 14] != b"\x48\x81\xC1\xD0\0\0\0":
                return {**row, "status": "bad-release-sequence"}
            slot = base + at + 7 + struct.unpack_from("<i", code, at + 3)[0]
            if not img.section(slot) or img.executable(slot):
                return {**row, "status": "bad-manager-slot"}
            at += 14
        if at + 5 > len(code):
            return {**row, "status": "truncated-release-call"}
        rva = base + at
        row["call_rva"] = hex(rva)
    code = img.read(rva, 5 if site.kind in ("call5", "release") else 32)
    if code is None:
        return {**row, "status": "unreadable"}
    row["bytes"] = code[:16].hex(" ").upper()
    if site.kind == "entry":
        n = safe_prologue_length(code)
        row["prologue_len"] = n
        return {**row, "status": "ok" if n >= 5 else "unsafe-prologue"}
    if site.kind == "prologue":
        expect = site.expected(version)
        if expect is None:
            n = safe_prologue_length(code)
            return {**row, "status": "ok" if n >= 5 else "unsafe-prologue"}
        return {**row, "status": "ok" if code.startswith(expect) else "prologue-mismatch"}
    if site.kind in ("call5", "release"):
        if code[0] != 0xE8:
            return {**row, "status": "not-a-call"}
        target = rva + 5 + struct.unpack_from("<i", code, 1)[0]
        return check_target(row, target, table, img, reverse)
    return {**row, "status": f"unknown-kind {site.kind}"}


def audit_image(img: Image, tables: list[Table]) -> dict:
    out: dict = {"path": str(img.path), "sha256": img.sha256, "notes": img.notes,
                 "file_version": ".".join(map(str, img.file_version)) if img.file_version else None}
    match = [t for t in tables if t.version == img.file_version and t.path.name.lower() == t.canonical_name]
    if not match:
        out["status"] = "no-table"
        return out
    if len({t.sha256 for t in match}) != 1:
        out["status"] = "conflicting-tables"
        return out
    table = match[0]
    out["table"] = str(table.path)
    out["table_sha256"] = table.sha256
    reverse = {v: k for k, v in table.offsets.items()}
    rows = [check_site(s, table, img, reverse) for s in INVENTORY]
    out["sites"] = rows
    out["failures"] = [r["site"] for r in rows if r["status"] not in ("ok", "n/a")]
    out["status"] = "mismatch" if out["failures"] else "ok"
    return out


# Match CommonLib's exact four fields. In particular, 1170-0-1.bin has the same
# header version as 1170-0.bin but different addresses and sorts before it.
VERSIONLIB = re.compile(r"version(?:lib)?-(?:\d+-){3}\d+\.bin", re.I)


def find_tables(dirs: list[Path]) -> list[Table]:
    tables = {}
    for d in dirs:
        paths = [d] if d.is_file() else sorted(d.rglob("version*.bin"))
        matches = [p for p in paths if VERSIONLIB.fullmatch(p.name)]
        if not matches:
            raise ValueError(f"{d}: no matching Address Library filenames")
        for p in matches:
            table = load_table(p)
            if p.name.lower() != table.canonical_name or table.name.lower() != "skyrimse.exe":
                raise ValueError(f"{p}: filename or image does not match table header ({table.canonical_name}, {table.name})")
            old = tables.get(table.version)
            if old and old.sha256 != table.sha256:
                raise ValueError(f"conflicting tables for {table.version_string}: {old.path} and {p}")
            tables[table.version] = table
    return list(tables.values())


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--addrlib", action="append", required=True, type=Path, help="Address Library file or folder (recursive)")
    ap.add_argument("--exe", action="append", default=[], type=Path, help="SkyrimSE.exe or ZIP containing one SkyrimSE.exe")
    ap.add_argument("--json", type=Path, help="write the full report here")
    args = ap.parse_args(argv)

    try:
        tables = find_tables(args.addrlib)
    except (OSError, ValueError, struct.error) as error:
        ap.error(str(error))
    report = {"tables": [], "images": []}
    for t in tables:
        rows = coverage(t)
        missing = [r["site"] for r in rows if not r["ok"]]
        report["tables"].append({"file": t.path.name, "path": str(t.path), "format": t.format, "version": t.version_string,
                                 "entries": len(t.offsets), "sha256": t.sha256, "missing": missing,
                                 "sites": rows})
        print(f"{t.path.name:32} format {t.format} header {t.version_string:12} entries {len(t.offsets):7} "
              f"inventory {len(rows) - len(missing)}/{len(rows)}" + (f"  MISSING: {', '.join(missing)}" if missing else ""))
    for p in args.exe:
        try:
            img = load_image(p)
        except (OSError, ValueError, struct.error, zipfile.BadZipFile) as error:
            ap.error(str(error))
        res = audit_image(img, tables)
        report["images"].append(res)
        rows = res.get("sites", [])
        passed = sum(r["status"] == "ok" for r in rows)
        print(f"{p}: version {res['file_version']} status {res['status']} checks {passed}/{len(rows)}")
        for r in res.get("sites", []):
            if r["status"] not in ("ok", "n/a"):
                print(f"   {r['status']:18} {r['site']} {r.get('rva', '')} {r.get('bytes', '')}"
                      f" expected_id={r['expected_id']} actual_id={r.get('callee_id', r.get('target_id'))}")
            elif r["kind"] in ("call5", "window", "release"):
                print(f"   ok                 {r['site']} {r.get('rva', '')} callee_id={r.get('callee_id')} {r.get('match', '')}")
    if args.json:
        args.json.write_text(json.dumps(report, indent=1))
    if args.exe:
        return int(any(r["status"] != "ok" for r in report["images"]))
    return int(any(r["missing"] for r in report["tables"]))


if __name__ == "__main__":
    sys.exit(main())
