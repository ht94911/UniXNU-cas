/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Read-only local firmware qualification. No BAR, IOVA mapping or device. */
#include "PeachMhiFirmware.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static unsigned char *input;
static size_t input_bytes;
static int fail_read;
static int read_image(void *context, uint64_t offset, void *out, size_t bytes)
{
    (void)context;
    if (fail_read) return -1;
    assert(offset <= input_bytes && bytes <= input_bytes - offset);
    memcpy(out, input + offset, bytes); return 0;
}
static uint64_t little64(const unsigned char *p)
{ uint64_t n = 0; for (unsigned i = 0; i < 8; i++) n |= (uint64_t)p[i] << (8 * i); return n; }
int main(int argc, char **argv)
{
    assert(argc == 2);
    FILE *file = fopen(argv[1], "rb"); assert(file);
    assert(!fseek(file, 0, SEEK_END)); long end = ftell(file);
    assert(end > PEACH_MHI_SEGMENT_BYTES && end <= (long)(PEACH_MHI_MAX_SEGMENTS + 1) * PEACH_MHI_SEGMENT_BYTES);
    input_bytes = (size_t)end; input = malloc(input_bytes); assert(input);
    rewind(file); assert(fread(input, 1, input_bytes, file) == input_bytes); assert(!fclose(file));
    PeachMhiFirmware fw = {0};
    fw.sbl = (PeachMhiDma){malloc(PEACH_MHI_SEGMENT_BYTES), 0x20000000, PEACH_MHI_SEGMENT_BYTES};
    fw.vectors = (PeachMhiDma){calloc(PEACH_MHI_MAX_SEGMENTS, 16), 0x20100000, PEACH_MHI_MAX_SEGMENTS * 16};
    assert(fw.sbl.bytes && fw.vectors.bytes);
    unsigned count = (unsigned)((input_bytes - 1) / PEACH_MHI_SEGMENT_BYTES);
    for (unsigned i = 0; i < count; i++) {
        fw.amss[i] = (PeachMhiDma){malloc(PEACH_MHI_SEGMENT_BYTES), 0x20200000 + i * PEACH_MHI_SEGMENT_BYTES, PEACH_MHI_SEGMENT_BYTES};
        assert(fw.amss[i].bytes);
    }
    assert(!peach_mhi_firmware_stage(&fw, read_image, NULL, input_bytes));
    assert(fw.phase == 1 && fw.count == count);
    assert(!memcmp(fw.sbl.bytes, input, PEACH_MHI_SEGMENT_BYTES));
    size_t offset = PEACH_MHI_SEGMENT_BYTES;
    for (unsigned i = 0; i < count; i++) {
        const unsigned char *vector = (const unsigned char *)fw.vectors.bytes + i * 16;
        size_t bytes = input_bytes - offset;
        if (bytes > PEACH_MHI_SEGMENT_BYTES) bytes = PEACH_MHI_SEGMENT_BYTES;
        assert(little64(vector) == fw.amss[i].iova && little64(vector + 8) == bytes);
        assert(!memcmp(fw.amss[i].bytes, input + offset, bytes)); offset += bytes;
    }
    assert(offset == input_bytes);
    assert(peach_mhi_firmware_stage(&fw, read_image, NULL, input_bytes) == PeachMhiInvalid);
    fw.phase = 0; fail_read = 1;
    assert(peach_mhi_firmware_stage(&fw, read_image, NULL, input_bytes) == PeachMhiIoError && !fw.phase);
    fail_read = 0;
    const unsigned corrupt[] = {0, 4, 5, 6, 16, 18, 20, 40, 42, PEACH_MHI_SEGMENT_BYTES, PEACH_MHI_SEGMENT_BYTES + 18};
    for (unsigned i = 0; i < sizeof(corrupt) / sizeof(corrupt[0]); i++) {
        input[corrupt[i]] ^= 0x80;
        assert(peach_mhi_firmware_stage(&fw, read_image, NULL, input_bytes) == PeachMhiInvalid && !fw.phase);
        input[corrupt[i]] ^= 0x80;
    }
    fw.sbl.iova++;
    assert(peach_mhi_firmware_stage(&fw, read_image, NULL, input_bytes) == PeachMhiInvalid && !fw.phase);
    fw.sbl.iova--; fw.amss[0].capacity = 16;
    assert(peach_mhi_firmware_stage(&fw, read_image, NULL, input_bytes) == PeachMhiInvalid && !fw.phase);
    for (unsigned i = 0; i < count; i++) free(fw.amss[i].bytes);
    free(fw.sbl.bytes); free(fw.vectors.bytes); free(input);
    puts("PASS production MHI staging: local ARM/QDSP6 ELFs, exact signed bytes and segment vectors, invalid headers, I/O failure, repeated stage, alignment/capacity rejection; no hardware transfer");
}
