#!/usr/bin/env python3
"""Generate ports/ps3/sound_table.h from sound_symbols.txt + sound_formats.json.

    The sound program's data's pieces (data_formats.sound_pieces +
    data_formats.z80_code, minus the code) + the pieces' units (the widths
    of each piece's values, as the C loader's text parser lays them out) +
    the names map (sound_symbols.txt, as assets/sound/data/names.txt holds
    it), as C tables the sound extractor (sound_extract.c) slices the sound
    region by. The loader does NOT use these tables - it reads sound.bin +
    names.bin. Regenerate (never hand-edit):
        python3 ports/ps3/gen_sound_table.py
    The script validates its piece list against the host's own
    assets/sound/data/layout.json (addresses, names, sizes, kept-ness),
    validates every typed piece's simulated text parse against the raw
    sound region (the parsed bytes must equal the region's slice - the
    loader's text path builds exactly those bytes), validates every MIDI
    piece's decoded bytes against the region's slice (the host MIDI files
    decode back to the driver's stream - see sound_extract.h), and
    round-trips the generated header, refusing to leave a file that does
    not match the sources.

    Why units: the loader keeps each piece's values in the host's order
    (assets.c host_order), so on the big-endian PS3 a multi-byte value's
    bytes are reversed in memory; the units say which bytes belong to
    which value, so the loader can do the same reversal from the binary
    (and data_byte_at can map a byte back). The units are NOT derivable
    from the raw bytes - a typed piece's widths come from its text
    layout - so the generator computes them by simulating the C loader's
    text parser (gen_program_table's typed_values / hex_values, the same
    simulation the program generator uses) over the host's text files, and
    the extractor carries them in the binary. The MIDI pieces need no
    units: their bytes are the driver's stream, read as bytes (the text
    path's read_binary sets no units for them either).
    The code ('kept' pieces: the Z80 code, and the sound_z80_code pieces
    the loader skips as code) is left out, as the host does; the jump
    tables are data (the driver reads them before it jumps).
"""
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent.parent
sys.path.insert(0, str(Path(__file__).resolve().parent))
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(ROOT / "tools" / "core"))
sys.path.insert(0, str(ROOT))
import gen_program_table as gen  # noqa: E402  (the text-parse simulation)
import data_formats  # noqa: E402
import orunners_rom  # noqa: E402
from formats import sound_music, sound_names  # noqa: E402

SYMBOLS = ROOT / "sound_symbols.txt"
LAYOUT = ROOT / "assets" / "sound" / "data" / "layout.json"
NAMES_TXT = ROOT / "assets" / "sound" / "data" / "names.txt"
DATA_DIR = ROOT / "assets" / "sound" / "data"
OUT = ROOT / "ports" / "ps3" / "sound_table.h"

REGION_SIZE = 0x80000
NAME_SIZE = 64          # the longest name in names.txt is 32 chars
PIECE_NAME_SIZE = 64    # the longest piece name is 38 chars
NO_UNITS = 0xFFFFFFFF

MIDI_FORMATS = ("sound_sequence", "sound_effect")


def load_pieces(region):
    """[(address, name, size, is_kept)] the host export cuts, from
    sound_symbols.txt (data_formats.sound_pieces) + the Z80 code
    (data_formats.z80_code) - export()'s cut logic, replicated."""
    places = data_formats.sound_pieces(SYMBOLS, REGION_SIZE)
    code = data_formats.z80_code(region, SYMBOLS)
    cuts = dict(places)
    if 0 not in cuts:
        cuts[0] = "data_000000"
    kept_starts = {start for start, _ in code}
    for start, finish in code:
        cuts[start] = f"code_{start:06X}"
        cuts.setdefault(finish, f"data_{finish:06X}")
    inside_kept = {address for address in cuts for start, finish in code if start < address < finish}
    ordered = sorted((address, name) for address, name in cuts.items()
                     if 0 <= address < REGION_SIZE and address not in inside_kept)
    out = []
    for index, (address, name) in enumerate(ordered):
        end = ordered[index + 1][0] if index + 1 < len(ordered) else REGION_SIZE
        out.append((address, name, end - address, address in kept_starts))
    return out


def load_names():
    """{name: address} of sound_symbols.txt, as names.txt holds it;
    validated against names.txt exactly."""
    names = sound_names._names()["place"]
    text = {}
    for line in NAMES_TXT.read_text(encoding="ascii").splitlines():
        if not line.strip() or line.startswith("#"):
            continue
        name, address = line.split()
        text[name] = int(address, 16)
    if names != text:
        sys.exit("sound_symbols.txt's names do not match assets/sound/data/names.txt")
    if max(len(name) for name in names) >= NAME_SIZE:
        sys.exit("a name is too long for names.bin's fixed field")
    return names


def simulate_piece(entry, region, names, sections_cache, by_address):
    """(data, units) of a data piece, by simulating the C loader's text
    parse over the host's text files; data None for the MIDI pieces (their
    bytes are the region's slice - validated by the MIDI decode, not by
    this simulation)."""
    address, name, size, _kept = entry
    piece = by_address[address]
    if piece["name"] != name or piece["size"] != size:
        sys.exit(f"layout.json disagrees with the computed piece {name} at {address:06X}")
    if piece["format"] in MIDI_FORMATS:
        return None, None
    writer = gen.Writer(size, name)
    if "fill" in piece:
        value, _count = piece["fill"].split()
        writer.out = bytearray([int(value, 16)]) * size
        writer.at = size
        return bytes(writer.out), None
    if "section" not in piece:
        sys.exit(f"{name}: a file of its own in a format this generator does not simulate ({piece['format']})")
    path = DATA_DIR / piece["file"]
    if path not in sections_cache:
        sections_cache[path] = data_formats.read_sections(path)
    sections = sections_cache[path]
    if piece["section"] not in sections:
        sys.exit(f"{piece['file']}: no section {piece['section']}")
    body = "\n".join(sections[piece["section"]]) + "\n"
    if piece["format"] == "words":
        gen.hex_values(writer, body, 2, 0)
    elif piece["format"] == "bytes":
        gen.hex_values(writer, body, 1, 0)
    elif piece["format"] == "fill":
        gen.hex_values(writer, body, 1, 1)
    else:
        gen.typed_values(writer, body, names)
    if writer.at != size:
        sys.exit(f"{name}: the simulation holds {writer.at} bytes, not {size}")
    return bytes(writer.out), (bytes(writer.units) if writer.units is not None else None)


def check_midi(entry, region, by_address):
    """A MIDI piece's host .mid file, decoded by the host's own inverse
    (sound_music), must equal the region's slice: the raw bytes ARE the
    driver's stream, so the extractor needs no MIDI generation."""
    address, name, size, _kept = entry
    piece = by_address[address]
    mid = (DATA_DIR / piece["file"]).read_bytes()
    if piece["format"] == "sound_sequence":
        decoded = sound_music.sequence_from_mid(mid)
    else:
        decoded = sound_music.effect_from_mid(mid)
    if decoded != region[address:address + size]:
        sys.exit(f"{name}: the host MIDI file does not decode to the sound region's slice")


def c_string(name):
    return '"' + name.replace("\\", "\\\\").replace('"', '\\"') + '"'


def main():
    rom = orunners_rom.load_set(ROOT / "rom")
    region = orunners_rom.build_sound(rom)
    pieces = load_pieces(region)
    layout = json.loads(LAYOUT.read_text(encoding="ascii"))
    if layout.get("base") != "000000":
        sys.exit("layout.json's base is not 000000")
    theirs = [(int(piece["address"], 16), piece["name"], piece["size"], piece["format"] == "kept")
              for piece in layout["pieces"]]
    if pieces != theirs:
        for mine, want in zip(pieces, theirs):
            if mine != want:
                sys.exit(f"piece list disagrees with layout.json at {mine} (host: {want})")
        sys.exit(f"piece list disagrees with layout.json ({len(pieces)} vs {len(theirs)} pieces)")
    names = load_names()
    data_pieces = [piece for piece in pieces if not piece[3]]
    # the sound_z80_code pieces are code too (the loader's is_code skips
    # any format ending in _code): no data piece, no bytes in the binary.
    code_formats = {piece["name"] for piece in layout["pieces"] if piece["format"].endswith("_code")}
    data_pieces = [piece for piece in data_pieces
                   if piece[1] not in code_formats]
    if max(len(piece[1]) for piece in data_pieces) >= PIECE_NAME_SIZE:
        sys.exit("a piece name is too long for sound.bin's fixed field")

    # The units blob + the per-piece table: every typed piece's simulated
    # bytes must equal the region's slice, and every MIDI piece's host
    # .mid must decode to the region's slice (the loader's text path
    # builds exactly those bytes - verified against the C loader).
    sections_cache = {}
    by_address = {int(piece["address"], 16): piece for piece in layout["pieces"]}
    blob = bytearray()
    table = []
    checked = 0
    midi_checked = 0
    for address, name, size, _kept in data_pieces:
        data, units = simulate_piece((address, name, size, _kept), region, names, sections_cache, by_address)
        if data is not None:
            if data != region[address:address + size]:
                first = next(i for i, (a, b) in enumerate(zip(data, region[address:address + size])) if a != b)
                sys.exit(f"{name}: the simulation differs from the sound region at +{first:#x}")
            checked += 1
        else:
            check_midi((address, name, size, _kept), region, by_address)
            midi_checked += 1
        if units is None:
            units_off = NO_UNITS
        else:
            units_off = len(blob)
            blob += units
        table.append((name, address, size, units_off))
    lines = []
    lines.append("/* The sound program's data's pieces (sound_symbols.txt) + the")
    lines.append(" *    pieces' units (the widths of each piece's values, as the C")
    lines.append(" *    loader's text parser lays them out) + the names map")
    lines.append(" *    (sound_symbols.txt, as assets/sound/data/names.txt holds it), generated")
    lines.append(" *    - do not hand-edit.")
    lines.append(" *    Generated by ports/ps3/gen_sound_table.py from sound_symbols.txt")
    lines.append(f" *    ({len(data_pieces)} data pieces, {sum(s for _, _, s, _ in table)} bytes)")
    lines.append(" *    + sound_formats.json's pieces, validated against")
    lines.append(" *    assets/sound/data/layout.json (addresses, names, sizes, kept-ness)")
    lines.append(" *    and against the sound region (every simulated piece's")
    lines.append(" *    bytes equal the region's slice; every MIDI piece's host")
    lines.append(" *    .mid file decodes to the region's slice).")
    lines.append(" *    The extractor (sound_extract.c) slices the sound region")
    lines.append(" *    by this table and writes sound.bin + names.bin; the loader")
    lines.append(" *    does NOT use it (it reads the binaries).")
    lines.append(" *    A piece's units are its units array (one byte per data byte:")
    lines.append(" *    0, or (width << 4) | place for a byte of a multi-byte value),")
    lines.append(" *    as the loader's put() builds them - BEFORE host_order's")
    lines.append(" *    24-bit fixup, which the loader applies itself. sound_units")
    lines.append(" *    holds every piece's units back to back, in piece order;")
    lines.append(" *    units_off is the offset there, or SOUND_NO_UNITS when the")
    lines.append(" *    piece has none (all its values are bytes, or the piece is")
    lines.append(" *    a MIDI sequence: the driver's stream, read as bytes). A")
    lines.append(" *    piece's units are as long as the piece.")
    lines.append(" */")
    lines.append("#ifndef SOUND_TABLE_H")
    lines.append("#define SOUND_TABLE_H")
    lines.append("")
    lines.append("#include <stdint.h>")
    lines.append("")
    lines.append(f"#define SOUND_REGION_SIZE 0x{REGION_SIZE:X}u")
    lines.append(f"#define SOUND_PIECE_COUNT {len(table)}u")
    lines.append(f"#define SOUND_DATA_BYTES {sum(s for _, _, s, _ in table)}u")
    lines.append(f"#define SOUND_UNITS_SIZE {len(blob)}u")
    lines.append(f"#define SOUND_NAME_COUNT {len(names)}u")
    lines.append(f"#define SOUND_NAME_SIZE {NAME_SIZE}u")
    lines.append(f"#define SOUND_PIECE_NAME_SIZE {PIECE_NAME_SIZE}u")
    lines.append("#define SOUND_NO_UNITS 0xFFFFFFFFu")
    lines.append("")
    lines.append("typedef struct")
    lines.append("{")
    lines.append("\tconst char *name;")
    lines.append("\tuint32_t address;")
    lines.append("\tuint32_t size;")
    lines.append("\tuint32_t units_off;")
    lines.append("} sound_piece_entry;")
    lines.append("")
    lines.append("static const sound_piece_entry sound_pieces[SOUND_PIECE_COUNT] =")
    lines.append("{")
    for name, address, size, units_off in table:
        off = "SOUND_NO_UNITS" if units_off == NO_UNITS else f"0x{units_off:06X}u"
        lines.append(f"\t{{ {c_string(name)}, 0x{address:06X}u, {size}u, {off} }},")
    lines.append("};")
    lines.append("")
    lines.append("/* The units, back to back in piece order (a piece's are as long as")
    lines.append(" *    the piece). One string literal per line, 64 bytes a line. */")
    lines.append("static const char sound_units_blob[] =")
    for at in range(0, len(blob), 64):
        lines.append("\t\"" + "".join(f"\\x{byte:02x}" for byte in blob[at:at + 64]) + "\"")
    lines.append("\t;")
    lines.append("")
    lines.append("typedef struct")
    lines.append("{")
    lines.append("\tconst char *name;")
    lines.append("\tuint32_t address;")
    lines.append("} sound_name_entry;")
    lines.append("")
    lines.append("static const sound_name_entry sound_names[SOUND_NAME_COUNT] =")
    lines.append("{")
    for name in sorted(names):
        lines.append(f"\t{{ {c_string(name)}, 0x{names[name]:06X}u }},")
    lines.append("};")
    lines.append("")
    lines.append("#endif")
    OUT.write_text("\n".join(lines) + "\n", encoding="ascii")

    # Round-trip: parse the header back and require it to match the sources.
    text = OUT.read_text(encoding="ascii")
    back_table = []
    for name, address, size, off in re.findall(
            r"\{\s*\"([^\"]+)\",\s*0x([0-9A-F]+)u,\s*(\d+)u,\s*(0x[0-9A-F]+u|SOUND_NO_UNITS)\s*\},", text):
        back_table.append((name, int(address, 16), int(size),
                           NO_UNITS if off == "SOUND_NO_UNITS" else int(off[:-1], 16)))
    if back_table != table:
        sys.exit("round-trip FAILED: the generated pieces do not match the computed pieces")
    back_blob = bytearray()
    for chunk in re.findall(r'"((?:\\x[0-9a-f]{2})+)"', text):
        back_blob += bytes(int(chunk[i + 2:i + 4], 16) for i in range(0, len(chunk), 4))
    if bytes(back_blob) != bytes(blob):
        sys.exit("round-trip FAILED: the generated units blob does not match the computed blob")
    back_names = [(name, int(address, 16)) for name, address in re.findall(
        r"\{\s*\"([^\"]+)\",\s*0x([0-9A-F]+)u\s*\},", text)]
    if len(back_names) != len(names) or back_names != sorted(names.items()):
        sys.exit("round-trip FAILED: the generated names do not match sound_symbols.txt")
    print(f"wrote {OUT.relative_to(ROOT)}: {len(table)} data pieces, "
          f"{sum(s for _, _, s, _ in table)} bytes, {len(blob)} units bytes, "
          f"{len(names)} names, {checked} pieces simulated byte-identical to the region, "
          f"{midi_checked} MIDI pieces decoded byte-identical to the region; "
          "round-trip verified")


if __name__ == "__main__":
    main()
