#!/usr/bin/env python3
"""Locate the ShadowCascadeExtension patch sites in a SkyrimSE.exe.

Prints every instruction that touches BSShadowDirectionalLight's split-distance arrays,
plus the three ShadowSceneNode constructor sites, as offsets from their function. Compare
the output with the tables in src/EngineFixes/ShadowCascadeExtension.cpp when a new game
version ships.

    python tools/find-shadow-cascade-sites.py <SkyrimSE.exe> <versionlib-or-version .bin>

The executable's code must be readable on disk. Steam builds up to 1.6.1170 encrypt it and
need an unpacked copy; 1.7.x does not. Exits 1 when a site is missing or ambiguous.
"""

import struct
import sys

# (label, SE id, AE id)
UPDATE_CAMERA = ("BSShadowDirectionalLight::UpdateCamera", 101499, 108496)
SETUP_TECHNIQUE = ("BSUtilityShader::SetupTechnique", 100976, 107759)
VL_WRITER = ("Volumetric lighting constant writer", 100310, 107027)
SCENE_NODE_CTOR = ("ShadowSceneNode::ctor", 99686, 106320)
DIR_LIGHT_CTOR = (101491, 108485)
NUM_SPLITS_VALUE = (513757, 391727)

# Expected number of accesses per function to startSplitDistances (0x598) and
# endSplitDistances (0x5A4, 0x5A8).
EXPECTED_ACCESSES = {
    UPDATE_CAMERA: {0x598: 2, 0x5A4: 4},
    SETUP_TECHNIQUE: {0x598: 1, 0x5A4: 1},
    VL_WRITER: {0x5A4: 1, 0x5A8: 1},
}
VANILLA_ALLOC_SIZE = 0x5B8


def load_address_library(path):
    """Returns (is_ae, {id: rva}) for address library formats 1 (SE), 2 (AE) and 5 (AE 1.7.99+)."""
    with open(path, "rb") as f:
        data = f.read()
    fmt = struct.unpack_from("<i", data, 0)[0]
    if fmt == 5:
        count = struct.unpack_from("<I", data, 0x5C)[0]
        offsets = struct.unpack_from(f"<{count}I", data, 0x60)
        return True, {i: o for i, o in enumerate(offsets) if o}

    pos = 20
    name_length = struct.unpack_from("<i", data, pos)[0]
    pos += 4 + name_length
    pointer_size, count = struct.unpack_from("<ii", data, pos)
    pos += 8

    def read(code):
        nonlocal pos
        value = struct.unpack_from("<" + code, data, pos)[0]
        pos += struct.calcsize("<" + code)
        return value

    def decode(kind, previous):
        if kind == 0:
            return read("Q")
        if kind == 1:
            return previous + 1
        if kind == 2:
            return previous + read("B")
        if kind == 3:
            return previous - read("B")
        if kind == 4:
            return previous + read("H")
        if kind == 5:
            return previous - read("H")
        if kind == 6:
            return read("H")
        return read("I")

    ids = {}
    previous_id = previous_offset = 0
    for _ in range(count):
        kind = read("B")
        low, high = kind & 0xF, kind >> 4
        current_id = decode(low, previous_id)
        scaled = bool(high & 8)
        offset = decode(high & 7, previous_offset // pointer_size if scaled else previous_offset)
        if scaled:
            offset *= pointer_size
        ids[current_id] = offset
        previous_id, previous_offset = current_id, offset
    return fmt != 1, ids


class Image:
    def __init__(self, path):
        with open(path, "rb") as f:
            self.data = f.read()
        pe = struct.unpack_from("<I", self.data, 0x3C)[0]
        section_count = struct.unpack_from("<H", self.data, pe + 6)[0]
        section = pe + 24 + struct.unpack_from("<H", self.data, pe + 20)[0]
        self.sections = []
        for _ in range(section_count):
            virtual_size, rva, raw_size, raw = struct.unpack_from("<IIII", self.data, section + 8)
            self.sections.append((rva, max(virtual_size, raw_size), raw))
            section += 40

    def read(self, rva, size):
        for start, length, raw in self.sections:
            if start <= rva < start + length:
                return self.data[raw + rva - start : raw + rva - start + size]
        raise ValueError(f"RVA {rva:#x} is outside the image")


def find_split_accesses(code, displacement):
    """Yields (offset, length, value_offset) of MOVSS xmm,[..+disp32] / [..+disp32],xmm using this displacement."""
    needle = struct.pack("<I", displacement)
    pos = code.find(needle)
    while pos >= 0:
        for has_sib in (False, True):
            modrm = pos - 2 if has_sib else pos - 1
            if modrm < 3 or code[modrm] >> 6 != 2 or ((code[modrm] & 7) == 4) != has_sib:
                continue
            if code[modrm - 2] != 0x0F or code[modrm - 1] not in (0x10, 0x11):
                continue
            start = modrm - 3
            if 0x40 <= code[start] <= 0x4F:
                start -= 1
            if start >= 0 and code[start] == 0xF3:
                yield start, pos + 4 - start, pos - start
        pos = code.find(needle, pos + 1)


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        return 2
    image = Image(sys.argv[1])
    is_ae, ids = load_address_library(sys.argv[2])
    column = 2 if is_ae else 1
    by_address = sorted(set(ids.values()))

    def function(entry):
        rva = ids[entry[column]]
        end = next(address for address in by_address if address > rva)
        return rva, image.read(rva, end - rva)

    ok = True
    for entry, expected in EXPECTED_ACCESSES.items():
        rva, code = function(entry)
        print(f"{entry[0]} (id {entry[column]}, rva {rva:#x})")
        for displacement, expected_count in expected.items():
            sites = list(find_split_accesses(code, displacement))
            if len(sites) != expected_count:
                ok = False
                print(f"  {displacement:#x}: expected {expected_count} accesses, found {len(sites)}")
            for offset, length, value_offset in sites:
                print(f"  +{offset:#06x}  {code[offset:offset + length].hex(' ')}  value at +{value_offset}  ({displacement:#x})")

    rva, code = function(SCENE_NODE_CTOR)
    print(f"{SCENE_NODE_CTOR[0]} (id {SCENE_NODE_CTOR[column]}, rva {rva:#x})")

    def report(label, offsets):
        nonlocal ok
        if len(offsets) != 1:
            ok = False
        print(f"  {label}: {', '.join(f'+{offset:#x}' for offset in offsets) or 'not found'}")

    allocation = b"\xBA" + struct.pack("<I", VANILLA_ALLOC_SIZE)
    report("allocation size (MOV EDX,0x5B8)", [i for i in range(len(code)) if code.startswith(allocation, i)])

    num_splits = ids[NUM_SPLITS_VALUE[column - 1]]
    report("iNumSplits read (MOV EBP,[rip+..])",
        [i for i in range(len(code) - 6)
            if code[i] == 0x8B and code[i + 1] == 0x2D and rva + i + 6 + struct.unpack_from("<i", code, i + 2)[0] == num_splits])

    dir_light_ctor = ids[DIR_LIGHT_CTOR[column - 1]]
    report("BSShadowDirectionalLight::ctor call",
        [i for i in range(len(code) - 5)
            if code[i] == 0xE8 and rva + i + 5 + struct.unpack_from("<i", code, i + 1)[0] == dir_light_ctor])

    print("OK" if ok else "MISMATCH: do not add this version to the patch tables without checking the code")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
