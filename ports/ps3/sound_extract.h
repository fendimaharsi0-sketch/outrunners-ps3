/* The Shape B sound-data extractor (step 2, piece 5).
 *
 *    Builds the sound region from rom/ (epr-15550.ic31 as-is, 512 KB;
 *    tools/orunners_rom.py build_sound) and writes the PS3-native sound
 *    data under assets/sound/data/:
 *      sound.bin        header {uint32 piece_count, uint32
 *                       total_data_bytes} + per piece {char name[64],
 *                       uint32 address, uint32 size, uint32 units_off}
 *                       (units_off: the offset of the piece's units in
 *                       the units blob, or 0xFFFFFFFF when the piece has
 *                       no units; the pieces are in address order,
 *                       non-overlapping, all inside the 512 KB region) +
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
 *    The pieces + the units + the names are sound_table.h (generated
 *    from sound_symbols.txt + sound_formats.json's pieces: its
 *    SOUND_PIECE_COUNT, SOUND_DATA_BYTES, SOUND_UNITS_SIZE and
 *    SOUND_NAME_COUNT are the sizes used here); the loader does NOT
 *    use that table (it reads the binaries). names.bin is written
 *    first, sound.bin last: sound.bin is the marker
 *    rom_sound_present() looks for, so its presence means the names
 *    are there too. The code ('kept' pieces, and the sound_z80_code
 *    pieces the loader skips as code) is no asset: the C replaces it,
 *    so the table holds no code piece and the binaries hold no code
 *    bytes. The jump tables are data (the driver reads them before it
 *    jumps), so they are in the table.
 *
 *    The MIDI: there is none in Shape B, and none is generated. The
 *    host writes the songs, effects, voices and controls as Standard
 *    MIDI Files, and the loader's text path reads them back through
 *    assets_midi.c - but the MIDI files are a lossless codec over the
 *    driver's stream, not the data itself: sequence_to_midi /
 *    midi_to_sequence (tools/formats/sound_music.py) round-trip exactly,
 *    and the generator verified all 324 host .mid files decode to the
 *    region's slices byte for byte. The raw slice IS the driver's
 *    stream (an effect's first byte its flags byte, then the stream),
 *    so the binary loader copies the slice and the MIDI reader is
 *    never involved on the binary path. No MIDI file stays in the PKG:
 *    sound/data/ is dropped whole. The text path (and assets_midi.c)
 *    stay as the fallback, untouched.
 */
#ifndef PS3_SOUND_EXTRACT_H
#define PS3_SOUND_EXTRACT_H

/* Extract the sound program's data from rom_dir into assets_dir
   (sound/data/). Returns 1 when names.bin + sound.bin are written, 0
   otherwise. */
int sound_extract(const char *rom_dir, const char *assets_dir);

#endif
