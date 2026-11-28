/* The Shape B PCM extractor (step 2, piece 1).
 *
 *    Builds the pcm region from rom/ (mpr-15551.ic1 + mpr-15552.ic2, 4 MB)
 *    and writes the PS3-native samples under assets/sound/samples/:
 *      pcm_headers.bin  the first 0x1800 bytes of the region, verbatim
 *                       (the 512 x 12-byte headers).
 *      pcm.bin          header {uint32 count, int32 set_pages[32]} +
 *                       records + the raw signed sample bytes, each unique
 *                       sample once, deduped by name. A record is
 *                       {uint32 offset, uint32 length, uint32 blob_offset}
 *                       (12 bytes, decided 2026-11-28): duplicates share one
 *                       blob offset, so the loader builds 241 per-place
 *                       blocks with data = blob + blob_offset. All
 *                       multi-byte fields are little-endian, so the file
 *                       the PS3 writes is the file the host test reads (and
 *                       the loader reads it back the same way on either
 *                       endianness); the region bytes in pcm_headers.bin
 *                       are verbatim, so they carry no byte order.
 */
#ifndef PS3_PCM_EXTRACT_H
#define PS3_PCM_EXTRACT_H

/* The pcm region (4 MB) and its header table, from tools/pcm_samples.py. */
#define PCM_REGION_SIZE 0x400000u
#define PCM_HEADERS_SIZE 0x1800u
#define PCM_HEADER_COUNT 0x200u
#define PCM_HEADER_BYTES 12u

/* Extract the PCM samples from rom_dir into assets_dir (sound/samples/).
   Returns 1 when both files are written, 0 otherwise. */
int pcm_extract(const char *rom_dir, const char *assets_dir);

#endif
