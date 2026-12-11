/* Gecko bootloader image (GBL) check for the Smart Home Hub (Lidar only).
 *
 * A GBL is a sequence of tags: u32 id, u32 length, payload, little-endian.  It
 * must open with the HEADER tag and close with the END tag, whose 4-byte
 * payload is the CRC-32 (IEEE, as zlib) of every byte before that payload.
 * Nothing may follow END.  Encrypted images are refused: the EFR32 on this
 * board has no decryption key, so its bootloader could not install them.
 *
 * This only proves the file is a complete, undamaged GBL.  It cannot prove
 * the image suits this chip; the device service probes the radio after an
 * upload and reports a firmware that does not answer.
 *
 * Header-only so the API object and its tests share one definition. */
#ifndef LIBREECHO_LIDAR_GBL_CHECK_H
#define LIBREECHO_LIDAR_GBL_CHECK_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define LE_GBL_MAX_BYTES (1024u * 1024u)
#define LE_GBL_MIN_BYTES 64u

#define LE_GBL_TAG_HEADER   0x03A617EBu
#define LE_GBL_TAG_END      0xFC0404FCu
#define LE_GBL_TAG_ENC_INIT 0xFA0606FAu
#define LE_GBL_TAG_ENC_DATA 0xF90707F9u

static inline uint32_t le_gbl_u32(const unsigned char *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
           (uint32_t)p[3] << 24;
}

static inline uint32_t le_gbl_crc32(const unsigned char *data, size_t size)
{
    uint32_t crc = 0xFFFFFFFFu;
    size_t i;
    int bit;

    for (i = 0; i < size; i++) {
        crc ^= data[i];
        for (bit = 0; bit < 8; bit++)
            crc = crc & 1u ? (crc >> 1) ^ 0xEDB88320u : crc >> 1;
    }
    return ~crc;
}

/* 0 when data is a complete, unencrypted GBL; otherwise -1 and reason. */
static inline int le_gbl_check(const unsigned char *data, size_t size,
                               char *reason, size_t reason_size)
{
    size_t offset = 0;
    int first = 1;

    if (size < LE_GBL_MIN_BYTES || size > LE_GBL_MAX_BYTES) {
        snprintf(reason, reason_size, "size %zu is outside %u to %u bytes",
                 size, LE_GBL_MIN_BYTES, LE_GBL_MAX_BYTES);
        return -1;
    }
    while (offset + 8 <= size) {
        uint32_t tag = le_gbl_u32(data + offset);
        uint32_t length = le_gbl_u32(data + offset + 4);

        if (first && tag != LE_GBL_TAG_HEADER) {
            snprintf(reason, reason_size, "not a GBL file (no header tag)");
            return -1;
        }
        if (length > size - offset - 8) {
            snprintf(reason, reason_size, "tag at byte %zu runs past the end of the file", offset);
            return -1;
        }
        first = 0;
        if (tag == LE_GBL_TAG_ENC_INIT || tag == LE_GBL_TAG_ENC_DATA) {
            snprintf(reason, reason_size, "encrypted GBL images cannot be installed on this radio");
            return -1;
        }
        if (tag == LE_GBL_TAG_END) {
            if (length != 4) {
                snprintf(reason, reason_size, "end tag has the wrong length");
                return -1;
            }
            if (offset + 12 != size) {
                snprintf(reason, reason_size, "%zu unexpected bytes after the end tag", size - offset - 12);
                return -1;
            }
            if (le_gbl_crc32(data, offset + 8) != le_gbl_u32(data + offset + 8)) {
                snprintf(reason, reason_size, "checksum does not match (file damaged or truncated)");
                return -1;
            }
            return 0;
        }
        offset += 8 + (size_t)length;
    }
    snprintf(reason, reason_size, "no end tag (file truncated)");
    return -1;
}

#endif
