#!/usr/bin/env python3
"""Generate ports/ps3/program_table.h from symbols.txt + src/ram.h.

    The program data's pieces (data_formats.pieces(symbols.txt) +
    extract_assets.rom_tables(src/ram.h), minus the inner/crossing places
    the host folds into their tables) + the pieces' units (the widths of
    each piece's values, as the C loader's text parser lays them out) + the
    names map (symbols.txt, as assets/data/names.txt holds it), as C tables
    the program extractor (program_extract.c) slices the program region by.
    The loader does NOT use these tables - it reads program.bin +
    names.bin. Regenerate (never hand-edit):
        python3 ports/ps3/gen_program_table.py
    The script validates its piece list against the host's own
    assets/data/layout.json (addresses, names, sizes, kept-ness), validates
    every piece's simulated text parse against the raw program region
    (the parsed bytes must equal the region's slice - the loader's text
    path builds exactly those bytes), and round-trips the generated
    header, refusing to leave a file that does not match the sources.

    Why units: the loader keeps each piece's values in the host's order
    (assets.c host_order), so on the big-endian PS3 a multi-byte value's
    bytes are reversed in memory; the units say which bytes belong to
    which value, so the loader can do the same reversal from the binary
    (and data_byte_at can map a byte back). The units are NOT derivable
    from the raw bytes - a typed piece's widths come from its text
    layout - so the generator computes them by simulating the C loader's
    text parser (typed_values / hex_values in runtime/src/assets.c) over
    the host's text files, and the extractor carries them in the binary.
    The simulation is a faithful port: same tokeniser (next_token),
    same writers (put), same layouts/records/fixed/split rules, same
    24-bit fixup host_order applies afterwards. The loader test
    (test_program_loader.c) compares the binary load against the text
    load piece by piece, data + units + names, so any drift fails there.
"""
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent.parent
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(ROOT / "tools" / "core"))
sys.path.insert(0, str(ROOT))
import data_formats  # noqa: E402
import extract_assets  # noqa: E402
import orunners_rom  # noqa: E402
from formats import common, typed  # noqa: E402

SYMBOLS = ROOT / "symbols.txt"
RAM_H = ROOT / "src" / "ram.h"
CROSSINGS = ROOT / "read_crossings.txt"
LAYOUT = ROOT / "assets" / "data" / "layout.json"
NAMES_TXT = ROOT / "assets" / "data" / "names.txt"
DATA_DIR = ROOT / "assets" / "data"
MANIFEST = ROOT / "assets.json"
OUT = ROOT / "ports" / "ps3" / "program_table.h"

REGION_SIZE = 0x200000
NAME_SIZE = 64          # the longest name in names.txt is 51 chars
PIECE_NAME_SIZE = 64    # the longest piece name is 44 chars
MAX_COLUMNS = 256
MAX_KINDS = 64
NO_UNITS = 0xFFFFFFFF

FONT_FORMATS = ("program_text_font", "program_one_bit_font")


class SimError(Exception):
    pass


def unit(width, place):
    return (width << 4) | place


# ---- C strto* (base 0 / base 16), prefix parsing, as the loader uses them ----

def _prefix_number(text, base):
    """The value of the longest numeric prefix of 'text' (C strtol/strtoul):
    base 0 takes 0x.. hex, 0.. octal, else decimal; base 16 takes hex."""
    s, neg = text, False
    if s[:1] in ("-", "+"):
        neg, s = s[0] == "-", s[1:]
    if base == 0:
        if s[:2] in ("0x", "0X") and len(s) > 2 and s[2] in "0123456789abcdefABCDEF":
            digits = re.match(r"[0-9A-Fa-f]+", s[2:]).group(0)
            value = int(digits, 16)
        elif s[:1] == "0":
            digits = re.match(r"[0-7]*", s).group(0)
            value = int(digits, 8) if digits else 0
        else:
            digits = re.match(r"[0-9]*", s).group(0)
            value = int(digits, 10) if digits else 0
    else:
        if s[:2] in ("0x", "0X"):
            s = s[2:]
        digits = re.match(r"[0-9A-Fa-f]*", s).group(0)
        value = int(digits, 16) if digits else 0
    return -value if neg else value


def strtoll0(text):
    return _prefix_number(text, 0)


def strtoul16(text):
    return _prefix_number(text, 16)


# ---- next_token (assets.c): the next token of the line at pos, or None ----

HEX_DIGITS = set("0123456789abcdefABCDEF")


def next_token(line, pos):
    """(token, new_pos) or (None, pos): skips blanks; '#' starts a comment
    unless a hex digit follows it (a colour, #RRGGBB); a quoted string is
    one token, with its quotes."""
    n = len(line)
    i = pos
    while i < n and line[i] in " \t\r":
        i += 1
    if i >= n or line[i] == "\n" or (line[i] == "#" and not (i + 1 < n and line[i + 1] in HEX_DIGITS)):
        return None, i
    if line[i] == '"':
        j = i + 1
        while j < n and line[j] != "\n" and line[j] != '"':
            if line[j] == "\\" and j + 1 < n and line[j + 1] != "\n":
                j += 1
            j += 1
        if j < n and line[j] == '"':
            j += 1
        token = line[i:j]
        while j < n and line[j] not in " \t\r\n":
            j += 1
        return token, j
    j = i
    while j < n and line[j] not in " \t\r\n":
        j += 1
    return line[i:j], j


# ---- the writer (assets.c put): bytes out + the units they belong to ----

class Writer:
    """The bytes of one piece as the loader lays them out, and their units
    (None until the first value wider than a byte, as the loader's)."""

    def __init__(self, size, piece):
        self.out = bytearray(size)
        self.size = size
        self.at = 0
        self.units = None
        self.piece = piece

    def put(self, value, nbytes):
        if self.at + nbytes > self.size:
            raise SimError(f"{self.piece}: holds more than its {self.size} bytes")
        if nbytes > 1 and self.units is None:
            self.units = bytearray(self.size)
        for index in range(nbytes):
            if nbytes > 1:
                self.units[self.at] = unit(nbytes, index)
            self.out[self.at] = (value >> (8 * index)) & 0xFF
            self.at += 1


# ---- the typed values (assets.c typed_value / text_value / color_value) ----

def type_bytes(kind):
    if "32" in kind:
        return 4
    if "24" in kind:
        return 3
    if "16" in kind:
        return 2
    return 1


def address_of_name(token, names):
    plus = token.find("+")
    if plus >= 0:
        name, offset = token[:plus], strtoul16(token[plus + 1:])
    else:
        name, offset = token, 0
    if name not in names:
        raise SimError(f"unknown name {token!r}")
    return names[name] + offset


def text_value(into, token):
    if len(token) < 2 or token[0] != '"' or token[-1] != '"':
        raise SimError(f"{into.piece}: a text without its quotes: {token!r}")
    at = 1
    while at < len(token) - 1:
        if token[at] == "\\" and token[at + 1] == "x":
            byte = int(token[at + 2:at + 4], 16)
            at += 4
        elif token[at] == "\\":
            byte = ord(token[at + 1])
            at += 2
        else:
            byte = ord(token[at])
            at += 1
        into.put(byte, 1)
    into.put(0, 1)


def color_value(into, token, alternate):
    if token[0] != "#" or len(token) < 7 or (len(token) > 7 and token[7:] != "+"):
        raise SimError(f"{into.piece}: {token!r} where a colour goes")
    red = int(token[1:3], 16) >> 3
    green = int(token[3:5], 16) >> 3
    blue = int(token[5:7], 16) >> 3
    if alternate:
        value = (red & 1) << 12 | (green & 1) << 13 | (blue & 1) << 14 | (red >> 1) | (green >> 1) << 4 | (blue >> 1) << 8
    else:
        value = red | green << 5 | blue << 10
    if len(token) > 7 and token[7] == "+":
        value |= 0x8000
    into.put(value, 2)


def typed_value(into, token, kind, names):
    nbytes = type_bytes(kind)
    if kind == "text":
        return text_value(into, token)
    if kind.startswith("rgb555"):
        return color_value(into, token, kind == "rgb555alt")
    if token[0].isdigit() or token[0] in "-+":
        value = strtoll0(token)
    else:
        value = address_of_name(token, names)
    is_signed = kind[0] == "s"
    low = -(1 << (nbytes * 8 - 1))
    high = (1 << (nbytes * 8 - 1)) if is_signed else (1 << (nbytes * 8))
    if not low <= value < high:
        raise SimError(f"{into.piece}: a value too large for its type: {token!r}")
    if kind[0] == "b":
        for index in range(nbytes):
            into.put((value >> (8 * index)) & 0xFF, 1)
        return
    into.put(value, nbytes)


# ---- the layouts and records (assets.c read_column / read_shape / typed_record) ----

def read_column(into, text, names):
    """(type, split, fixed, value_bytes): name:type, name:type:N (split),
    either with =VALUE (fixed)."""
    equals = text.find("=")
    colon = text.find(":")
    if colon < 0:
        raise SimError(f"{into.piece}: a column without its type: {text!r}")
    head = text[:equals] if equals >= 0 else text
    second = head.find(":", colon + 1)
    split = -1
    if second >= 0:
        split = int(re.match(r"[0-9]*", head[second + 1:]).group(0) or "0")
    kind = head[colon + 1:second if second >= 0 else len(head)]
    fixed, value = False, None
    if equals >= 0:
        fixed = True
        if kind == "text":
            raise SimError(f"{into.piece}: a fixed text column")
        aside = Writer(4, into.piece)
        typed_value(aside, text[equals + 1:], kind, names)
        value = bytes(aside.out[:aside.at])
    return {"type": kind, "split": split, "fixed": fixed, "value": value}


def read_shape(into, line, pos, names):
    """(size, [columns]) of a layout/record line, from pos (after its name)."""
    token, pos = next_token(line, pos)
    if token is None:
        raise SimError(f"{into.piece}: a layout without its size")
    size = strtoll0(token)
    columns = []
    while len(columns) < MAX_COLUMNS:
        token, pos = next_token(line, pos)
        if token is None:
            break
        columns.append(read_column(into, token, names))
    if not columns:
        raise SimError(f"{into.piece}: a layout without its columns")
    return size, columns


def column_value(into, token, column, names):
    if column["split"] >= 0:
        colon = token.find(":")
        if colon < 0:
            raise SimError(f"{into.piece}: {token!r} where HIGH:LOW goes")
        number = (strtoul16(token[:colon]) << column["split"]) | strtoul16(token[colon + 1:])
        typed_value(into, str(number), column["type"], names)
    else:
        typed_value(into, token, column["type"], names)


def typed_record(into, line, pos, shape, first, names):
    """A record of 'shape' from the rest of the line at pos (first: the
    token already read, for the first column)."""
    start = into.at
    have_first = first is not None
    token = first
    column = 0
    while column < len(shape["columns"]):
        current = shape["columns"][column]
        if current["fixed"]:
            width = type_bytes(current["type"])
            if current["type"][0] == "b":
                for index in range(width):
                    into.put(current["value"][index], 1)
            else:
                value = 0
                for index in range(width):
                    value |= current["value"][index] << (8 * index)
                into.put(value, width)
            column += 1
            continue
        if not have_first:
            token, pos = next_token(line, pos)
            if token is None:
                break
        have_first = False
        column_value(into, token, current, names)
        column += 1
    if column != len(shape["columns"]):
        raise SimError(f"{into.piece}: a record that is not as its layout says")
    token, _ = next_token(line, pos)
    if token is not None:
        raise SimError(f"{into.piece}: a record that is not as its layout says")
    if shape["size"] and into.at - start != shape["size"]:
        raise SimError(f"{into.piece}: a record that is not as its layout says")


def typed_values(into, body, names):
    """The typed format (assets.c typed_values): layout/record lines, then
    values or records; 'bytes' lines; [n] first-element markers."""
    current = None
    kinds = []
    have_layout = False
    for line in body.split("\n"):
        pos = 0
        token, pos = next_token(line, pos)
        if token is None:
            continue
        if token in ("layout", "record"):
            record = token[0] == "r"
            name, pos = next_token(line, pos)
            if name is None:
                raise SimError(f"{into.piece}: a layout without its name")
            peek, _ = next_token(line, pos)
            if not record and peek is None:
                current = {"size": 0, "columns": [{"type": name, "split": -1, "fixed": False, "value": None}],
                           "count": -1}
                have_layout = True
                continue
            if record and len(kinds) == MAX_KINDS:
                raise SimError(f"{into.piece}: too many record kinds")
            size, columns = read_shape(into, line, pos, names)
            shape = {"size": size, "columns": columns, "count": len(columns)}
            if record:
                shape["keyword"] = name
                kinds.append(shape)
            else:
                current = shape
                have_layout = True
            continue
        if token == "bytes":
            while True:
                token, pos = next_token(line, pos)
                if token is None:
                    break
                into.put(strtoul16(token), 1)
            continue
        matched = None
        for kind in kinds:
            if kind["keyword"] == token:
                matched = kind
                break
        if matched is not None:
            typed_record(into, line, pos, matched, None, names)
            continue
        if not have_layout:
            raise SimError(f"{into.piece}: values before its layout")
        if token[0] == "[":
            token, pos = next_token(line, pos)
            if token is None:
                continue
        if current["count"] < 0:
            while True:
                typed_value(into, token, current["columns"][0]["type"], names)
                token, pos = next_token(line, pos)
                if token is None:
                    break
            continue
        typed_record(into, line, pos, current, token, names)


def hex_values(into, body, nbytes, keyword):
    """The words/bytes/fill formats (assets.c hex_values)."""
    for line in body.split("\n"):
        pos = 0
        if keyword:
            token, pos = next_token(line, pos)
            if token is None:
                continue
            if token == "fill":
                value, pos = next_token(line, pos)
                count, pos = next_token(line, pos)
                if value is None or count is None:
                    raise SimError(f"{into.piece}: a fill line without its value")
                for _ in range(int(count, 10)):
                    into.put(strtoul16(value), 1)
                continue
            if token != "bytes":
                raise SimError(f"{into.piece}: a line this format does not take")
        while True:
            token, pos = next_token(line, pos)
            if token is None:
                break
            into.put(strtoul16(token), nbytes)


def host_order_fixup(units, size):
    """host_order's 24-bit fixup (assets.c): a 24-bit value and the byte
    after it are one 32-bit word. Applied here only to compare the
    simulation against the loader's dump; the binary carries the
    pre-fixup units and the loader applies it."""
    if units is None:
        return None
    units = bytearray(units)
    for at in range(0, size - 3):
        if units[at] == unit(3, 0) and units[at + 3] == 0:
            for index in range(4):
                units[at + index] = unit(4, index)
    return bytes(units)


# ---- the pieces ----

def load_pieces(program):
    """[(address, name, size, is_kept)] the host export cuts, from
    symbols.txt + src/ram.h (data_formats.pieces + rom_tables, minus the
    inner places), with the code + mirrors as kept cuts (v60_code +
    assets.json's mirrors) - export()'s cut logic, replicated."""
    places = data_formats.pieces(SYMBOLS, 0, REGION_SIZE) + extract_assets.rom_tables(0, REGION_SIZE)
    crossings = [(int(address, 16), name) for address, name in
                 (line.split() for line in CROSSINGS.read_text(encoding="ascii").splitlines()
                  if line and not line.startswith("#"))]
    inner = typed.inner_places(places, crossings)
    places = [place for place in places if place not in inner]
    manifest = json.loads(MANIFEST.read_text(encoding="utf-8"))
    mirrors = [tuple(int(value, 0) for value in pair)
               for asset in manifest["assets"] if asset["type"] == "program_data"
               for pair in asset.get("mirrors", [])]
    code = data_formats.v60_code(program, SYMBOLS, 0, REGION_SIZE)
    kept = sorted(code + mirrors)
    cuts = dict(places)
    if 0 not in cuts:
        cuts[0] = "data_000000"
    kept_starts = {start for start, _ in kept}
    for start, finish in kept:
        cuts[start] = f"code_{start:06X}"
        cuts.setdefault(finish, f"data_{finish:06X}")
    inside_kept = {address for address in cuts for start, finish in kept if start < address < finish}
    ordered = sorted((address, name) for address, name in cuts.items()
                     if 0 <= address < REGION_SIZE and address not in inside_kept)
    out = []
    for index, (address, name) in enumerate(ordered):
        end = ordered[index + 1][0] if index + 1 < len(ordered) else REGION_SIZE
        out.append((address, name, end - address, address in kept_starts))
    return out


def load_names():
    """{name: address} of symbols.txt, as names.txt holds it; validated
    against names.txt exactly."""
    names = common._names()["name"]
    text = {}
    for line in NAMES_TXT.read_text(encoding="ascii").splitlines():
        if not line.strip() or line.startswith("#"):
            continue
        name, address = line.split()
        text[name] = int(address, 16)
    if names != text:
        sys.exit("symbols.txt's names do not match assets/data/names.txt")
    if max(len(name) for name in names) >= NAME_SIZE:
        sys.exit("a name is too long for names.bin's fixed field")
    return names


def simulate_piece(entry, region, names, sections_cache, by_address):
    """(data, units) of a data piece, by simulating the C loader's text
    parse over the host's text files; data None for the fonts (their PNGs
    decode to the raw bytes - the loader test checks that, not this)."""
    address, name, size, _kept = entry
    piece = by_address[address]
    if piece["name"] != name or piece["size"] != size:
        sys.exit(f"layout.json disagrees with the computed piece {name} at {address:06X}")
    writer = Writer(size, name)
    if "fill" in piece:
        value, _count = piece["fill"].split()
        writer.out = bytearray([int(value, 16)]) * size
        writer.at = size
        return bytes(writer.out), None
    if piece["format"] in FONT_FORMATS:
        return None, None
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
        hex_values(writer, body, 2, 0)
    elif piece["format"] == "bytes":
        hex_values(writer, body, 1, 0)
    elif piece["format"] == "fill":
        hex_values(writer, body, 1, 1)
    else:
        typed_values(writer, body, names)
    if writer.at != size:
        sys.exit(f"{name}: the simulation holds {writer.at} bytes, not {size}")
    return bytes(writer.out), (bytes(writer.units) if writer.units is not None else None)


def c_string(name):
    return '"' + name.replace("\\", "\\\\").replace('"', '\\"') + '"'


def main():
    rom = orunners_rom.load_set(ROOT / "rom")
    program = orunners_rom.build_program(rom)
    pieces = load_pieces(program)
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
    if max(len(piece[1]) for piece in data_pieces) >= PIECE_NAME_SIZE:
        sys.exit("a piece name is too long for program.bin's fixed field")

    # The units blob + the per-piece table: the simulation's parsed bytes
    # must equal the region's slice, piece by piece (the loader's text
    # path builds exactly those bytes - verified against the C loader).
    sections_cache = {}
    by_address = {int(piece["address"], 16): piece for piece in layout["pieces"]}
    blob = bytearray()
    table = []
    checked = 0
    for address, name, size, _kept in data_pieces:
        data, units = simulate_piece((address, name, size, _kept), program, names, sections_cache, by_address)
        if data is not None:
            if data != program[address:address + size]:
                first = next(i for i, (a, b) in enumerate(zip(data, program[address:address + size])) if a != b)
                sys.exit(f"{name}: the simulation differs from the program region at +{first:#x}")
            checked += 1
        if units is None:
            units_off = NO_UNITS
        else:
            units_off = len(blob)
            blob += units
        table.append((name, address, size, units_off))
    lines = []
    lines.append("/* The program data's pieces (symbols.txt + src/ram.h) + the")
    lines.append(" *    pieces' units (the widths of each piece's values, as the C")
    lines.append(" *    loader's text parser lays them out) + the names map")
    lines.append(" *    (symbols.txt, as assets/data/names.txt holds it), generated")
    lines.append(" *    - do not hand-edit.")
    lines.append(" *    Generated by ports/ps3/gen_program_table.py from symbols.txt")
    lines.append(f" *    ({len(data_pieces)} data pieces, {sum(s for _, _, s, _ in table)} bytes)")
    lines.append(f" *    + src/ram.h + data_formats.json's pieces, validated against")
    lines.append(" *    assets/data/layout.json (addresses, names, sizes, kept-ness)")
    lines.append(" *    and against the program region (every simulated piece's")
    lines.append(" *    bytes equal the region's slice).")
    lines.append(" *    The extractor (program_extract.c) slices the program region")
    lines.append(" *    by this table and writes program.bin + names.bin; the loader")
    lines.append(" *    does NOT use it (it reads the binaries).")
    lines.append(" *    A piece's units are its units array (one byte per data byte:")
    lines.append(" *    0, or (width << 4) | place for a byte of a multi-byte value),")
    lines.append(" *    as the loader's put() builds them - BEFORE host_order's")
    lines.append(" *    24-bit fixup, which the loader applies itself. program_units")
    lines.append(" *    holds every piece's units back to back, in piece order;")
    lines.append(" *    units_off is the offset there, or PROGRAM_NO_UNITS when the")
    lines.append(" *    piece has none (all its values are bytes). A piece's units")
    lines.append(" *    are as long as the piece.")
    lines.append(" */")
    lines.append("#ifndef PROGRAM_TABLE_H")
    lines.append("#define PROGRAM_TABLE_H")
    lines.append("")
    lines.append("#include <stdint.h>")
    lines.append("")
    lines.append(f"#define PROGRAM_REGION_SIZE 0x{REGION_SIZE:X}u")
    lines.append(f"#define PROGRAM_PIECE_COUNT {len(table)}u")
    lines.append(f"#define PROGRAM_DATA_BYTES {sum(s for _, _, s, _ in table)}u")
    lines.append(f"#define PROGRAM_UNITS_SIZE {len(blob)}u")
    lines.append(f"#define PROGRAM_NAME_COUNT {len(names)}u")
    lines.append(f"#define PROGRAM_NAME_SIZE {NAME_SIZE}u")
    lines.append(f"#define PROGRAM_PIECE_NAME_SIZE {PIECE_NAME_SIZE}u")
    lines.append("#define PROGRAM_NO_UNITS 0xFFFFFFFFu")
    lines.append("")
    lines.append("typedef struct")
    lines.append("{")
    lines.append("\tconst char *name;")
    lines.append("\tuint32_t address;")
    lines.append("\tuint32_t size;")
    lines.append("\tuint32_t units_off;")
    lines.append("} program_piece_entry;")
    lines.append("")
    lines.append("static const program_piece_entry program_pieces[PROGRAM_PIECE_COUNT] =")
    lines.append("{")
    for name, address, size, units_off in table:
        off = "PROGRAM_NO_UNITS" if units_off == NO_UNITS else f"0x{units_off:06X}u"
        lines.append(f"\t{{ {c_string(name)}, 0x{address:06X}u, {size}u, {off} }},")
    lines.append("};")
    lines.append("")
    lines.append("/* The units, back to back in piece order (a piece's are as long as")
    lines.append(" *    the piece). One string literal per line, 64 bytes a line. */")
    lines.append("static const char program_units_blob[] =")
    for at in range(0, len(blob), 64):
        lines.append("\t\"" + "".join(f"\\x{byte:02x}" for byte in blob[at:at + 64]) + "\"")
    lines.append("\t;")
    lines.append("")
    lines.append("typedef struct")
    lines.append("{")
    lines.append("\tconst char *name;")
    lines.append("\tuint32_t address;")
    lines.append("} program_name_entry;")
    lines.append("")
    lines.append("static const program_name_entry program_names[PROGRAM_NAME_COUNT] =")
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
            r"\{\s*\"([^\"]+)\",\s*0x([0-9A-F]+)u,\s*(\d+)u,\s*(0x[0-9A-F]+u|PROGRAM_NO_UNITS)\s*\},", text):
        back_table.append((name, int(address, 16), int(size),
                           NO_UNITS if off == "PROGRAM_NO_UNITS" else int(off[:-1], 16)))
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
        sys.exit("round-trip FAILED: the generated names do not match symbols.txt")
    print(f"wrote {OUT.relative_to(ROOT)}: {len(table)} data pieces, "
          f"{sum(s for _, _, s, _ in table)} bytes, {len(blob)} units bytes, "
          f"{len(names)} names, {checked} pieces simulated byte-identical to the region; "
          "round-trip verified")


if __name__ == "__main__":
    main()
