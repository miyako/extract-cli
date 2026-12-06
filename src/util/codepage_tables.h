/* codepage_tables.h - generated codepage data (internal) */
#ifndef EXTRACT_CODEPAGE_TABLES_H
#define EXTRACT_CODEPAGE_TABLES_H

#include <stdint.h>

typedef struct {
    int             cp;
    const uint16_t *hi; /* 128 code points for bytes 0x80-0xFF */
} ux_cp_sbcs;

typedef struct {
    int             cp;
    const uint16_t *single; /* bytes 0x80-0xFF alone, 0 = invalid */
    const uint16_t *lead;   /* 256: 1-based row per lead byte, 0 = none */
    const uint16_t *rows;   /* 192 per row: trail bytes 0x40-0xFF */
} ux_cp_dbcs;

extern const ux_cp_sbcs ux_cp_sbcs_tables[];
extern const ux_cp_dbcs ux_cp_dbcs_tables[];
#endif
