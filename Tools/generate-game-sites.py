"""Generates Source/game_sites_table.h: the game.exe bytes every renderer
feature depends on, verified per feature at startup (game_sites.h).

Every address literal in the game-facing sources is a site. A code or
read-only data site carries the reference exe's bytes at that address. A
writable global (initialised or not) carries one code instruction operand that
references it, so the check proves the build still uses that global. A global
with no such reference is listed as unverifiable and does not gate.

Usage: python Tools/generate-game-sites.py <reference game.exe>
The reference is the supported image (its sites are byte-identical in the
stock GOG copy; that is checked by Tests/game_sites_regression.cpp).
"""
import pathlib
import re
import struct
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]
IMAGE_BASE = 0x400000
# Feature group of each game-facing source. Order is the GameSiteGroup enum.
GROUPS = ["bridge", "cursor_coordinates", "res_mapping", "res_cache", "ui_layers", "harness", "hud_native", "visual_native", "widescreen", "focus", "world_projection", "camera_pan"]
FILES = {
    "engine_bridge.cpp": "bridge", "world_map_preview_bridge.inl": "bridge", "camp_inventory.cpp": "bridge", "unit_blood.h": "bridge", "unit_percepts.h": "bridge",
    "stock_shadow_suppression.h": "bridge", "addon_discovery.cpp": "bridge",
    "proxy.cpp": "cursor_coordinates", "res_mapping.cpp": "res_mapping",
    "res_cache_release.cpp": "res_cache", "owned_ui_layers.cpp": "ui_layers",
    "test_harness.cpp": "harness", "game_focus.cpp": "focus", "hud_native_sites.h": "hud_native",
    "visual_native_sites.h": "visual_native", "widescreen.cpp": "widescreen",
    "camera_pan_sites.h": "camera_pan",
}
CODE_BYTES = 6
DATA_BYTES = 4


# Which literals are game addresses: absolute addresses in the image range,
# literals named as addresses (an identifier saying rva/va/site/entry/call/
# patch/slot/iat/return/address/hook/branch on the line or on the array they
# initialise), offsets added to the game image base, and offsets passed right
# after the game image pointer. Flags, sizes and counts are not.
ADDRESS_NAME = re.compile(r"(?i)(rva|_va\b|va\b|site|entry|entries|call|patch|slot|iat|return|address|hook|branch)")
IMAGE_OFFSET = re.compile(r"(?:\b(?:image|base|game|game_image|image_|g_visual_game_image|range_image)"
                          r"(?:\.data\(\))?\s*\+\s*|\b(?:image_?|game|g_visual_game_image)\s*,\s*"
                          r"|\bloaded_address\(\s*\w+\s*,\s*|\b(?:entry_error\(\s*s\s*,\s*|matches\(\s*|row\(\s*))$")
# An array initialiser: name[...] = {  /  name = {{  /  name{{ (not a code block).
DECLARATION = re.compile(r"(\w+)\s*(?:\[[^\]]*\])?\s*(?:=\s*\{\{?|\{\{)")


def collect_sites(image_size):
    pattern = re.compile(r"0x([0-9a-fA-F]{5,8})")
    found = {}  # (group, rva) -> first source reference
    for name, group in FILES.items():
        path = ROOT / "Source" / name
        array_named = False
        for number, line in enumerate(path.read_text(encoding="utf-8", errors="replace").splitlines(), 1):
            code = line.split("//", 1)[0]
            declaration = DECLARATION.search(code)
            if declaration and code.rstrip().endswith(("{", "{{", ",")) and "}" not in code[declaration.end():]:
                array_named = bool(ADDRESS_NAME.search(declaration.group(1)))
            named_line = bool(ADDRESS_NAME.search(re.sub(r"0x[0-9a-fA-F]+", "", code)))
            for match in pattern.finditer(code):
                value = int(match.group(1), 16)
                absolute = IMAGE_BASE + 0x1000 <= value < IMAGE_BASE + image_size
                rva = value - IMAGE_BASE if absolute else value
                if not 0x1000 <= rva < image_size:
                    continue
                before = code[:match.start()]
                offset = bool(IMAGE_OFFSET.search(before))
                if not (absolute or named_line or array_named or offset):
                    continue
                # A literal compared or masked against (bounds, flags) is a value, not an address.
                if not offset and re.search(r"(?:[<>]=?|[!=]=|[&|^~])\s*$", before):
                    continue
                found.setdefault((group, rva), f"{name}:{number}")
            if "};" in code:
                array_named = False
    return found


def main():
    exe = pathlib.Path(sys.argv[1]).read_bytes()
    pe = struct.unpack_from("<I", exe, 0x3C)[0]
    count = struct.unpack_from("<H", exe, pe + 6)[0]
    optional = struct.unpack_from("<H", exe, pe + 20)[0]
    image_size = struct.unpack_from("<I", exe, pe + 24 + 56)[0]
    sections = []
    for index in range(count):
        entry = pe + 24 + optional + index * 40
        name = exe[entry:entry + 8].rstrip(b"\0").decode()
        vsize, va, raw_size, raw = struct.unpack_from("<IIII", exe, entry + 8)
        characteristics = struct.unpack_from("<I", exe, entry + 36)[0]
        sections.append((name, va, vsize, raw, raw_size, characteristics))
    text = next(s for s in sections if s[0] == ".text")

    def section_of(rva):
        for section in sections:
            if section[1] <= rva < section[1] + max(section[2], section[4]):
                return section
        return None

    found = collect_sites(image_size)

    sites, unverifiable = [], []
    text_bytes = exe[text[3]:text[3] + text[4]]
    for (group, rva), where in sorted(found.items(), key=lambda item: (GROUPS.index(item[0][0]), item[0][1])):
        section = section_of(rva)
        if not section:
            continue
        name, va, vsize, raw, raw_size, characteristics = section
        writable = bool(characteristics & 0x80000000)
        if not writable and rva - va < raw_size:
            length = CODE_BYTES if characteristics & 0x20 else DATA_BYTES
            length = min(length, raw_size - (rva - va))
            offset = raw + rva - va
            sites.append((group, rva, offset, exe[offset:offset + length], where))
            continue
        # A writable global: one code operand that addresses it.
        needle = struct.pack("<I", IMAGE_BASE + rva)
        at = text_bytes.find(needle)
        if at < 0:
            unverifiable.append((group, rva, where))
            continue
        offset = text[3] + at
        sites.append((group, rva, offset, exe[offset:offset + 4], where))

    out = ["// Generated by Tools/generate-game-sites.py; do not edit.",
           "// Reference image layout and every game.exe site the renderer reads or patches.",
           "#pragma once", "", "#include <cstdint>", "", "namespace owned {", "",
           f"constexpr std::uint32_t kGameSiteImageSize = 0x{image_size:08x};",
           "constexpr GameSiteSection kGameSiteSections[] = {"]
    for name, va, vsize, raw, raw_size, _ in sections:
        out.append(f"    {{0x{va:08x}, 0x{raw:08x}, 0x{raw_size:08x}}},  // {name}")
    out += ["};", "", "constexpr GameSite kGameSites[] = {"]
    for group, rva, offset, data, where in sites:
        values = ",".join(f"0x{b:02x}" for b in data)
        out.append(f"    {{0x{rva:06x}, 0x{offset:06x}, {len(data)}, GameSiteGroup::{group}, {{{values}}}}},  // {where}")
    out += ["};", ""]
    out.append(f"// {len(unverifiable)} writable globals have no code operand naming them and do not gate:")
    for group, rva, where in unverifiable:
        out.append(f"//   {group} 0x{rva:06x} {where}")
    out += ["", "} // namespace owned", ""]
    target = ROOT / "Source" / "game_sites_table.h"
    target.write_bytes("\r\n".join(out).encode("ascii"))
    print(f"{len(sites)} sites, {len(unverifiable)} unverifiable -> {target}")


if __name__ == "__main__":
    main()
