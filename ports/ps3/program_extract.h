/* The Shape B program-data extractor (step 2, piece 4).
 *
 *    Builds the program region from rom/ (interleave32, 2 MB:
 *    epr-15620 + epr-15621 x4 over 0x000000-0x0FFFFF, then mpr-15538 +
 *    mpr-15539 at 0x100000; tools/orunners_rom.py build_program) and
 *    writes the PS3-native program data under assets/data/:
 *      program.bin      header {uint32 piece_count, uint32
 *                       total_data_bytes} + per piece {char name[64],
 *                       uint32 address, uint32 size, uint32 units_off}
 *                       (units_off: the offset of the piece's units in
 *                       the units blob, or 0xFFFFFFFF when the piece has
 *                       no units; the pieces are in address order,
 *                       non-overlapping, all inside the 2 MB region) +
 *                       total_data_bytes of raw piece bytes, in piece
 *                       order (verbatim region bytes - the loader's text
 *                       path builds exactly these bytes, so the slices
 *                       are the pieces) + the units blob (each piece's
 *                       units, as long as the piece, in piece order: one
 *                       byte per data byte, 0, or (width << 4) | place
 *                       for a byte of a multi-byte value, as the loader's
 *                       put() builds them, BEFORE host_order's 24-bit
 *                       fixup, which the loader applies itself).
 *      names.bin        header {uint32 name_count} + per name {char
 *                       name[64], uint32 address} (sorted by name).
 *                       All multi-byte fields are little-endian, so the
 *                       file the PS3 writes is the file the host test
 *                       reads (and the loader reads it back the same way
 *                       on either endianness); the raw piece bytes are
 *                       verbatim region bytes, so they carry no byte
 *                       order, and the units say which bytes belong to
 *                       which value, so the loader can lay them out in
 *                       the host's order.
 *    The pieces + the units + the names are program_table.h (generated
 *    from symbols.txt + src/ram.h + the host's text files: its
 *    PROGRAM_PIECE_COUNT, PROGRAM_DATA_BYTES, PROGRAM_UNITS_SIZE and
 *    PROGRAM_NAME_COUNT are the sizes used here); the loader does NOT
 *    use that table (it reads the binaries). names.bin is written
 *    first, program.bin last: program.bin is the marker
 *    rom_program_present() looks for, so its presence means the names
 *    are there too. The code ('kept' pieces) is no asset: the C
 *    replaces it, so the table holds no code piece and the binaries
 *    hold no code bytes.
 */
#ifndef PS3_PROGRAM_EXTRACT_H
#define PS3_PROGRAM_EXTRACT_H

/* Extract the program data from rom_dir into assets_dir (data/).
   Returns 1 when names.bin + program.bin are written, 0 otherwise. */
int program_extract(const char *rom_dir, const char *assets_dir);

#endif
