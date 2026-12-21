#ifndef DECODE_H
#define DECODE_H
#include <stdbool.h>
#include <stdint.h>

/* Base slots in the v2 record. Keep the on-disk layout unchanged. */
#define NUM_INSTR_SOURCES       4
#define NUM_INSTR_DESTINATIONS  2

/* An A64 structure store can read four vectors, base and post-index.
 * A structure load can write four vectors and the updated base. */
#define MAX_DECODED_SOURCES       6
#define MAX_DECODED_DESTINATIONS  5

#define INSTR_TYPE_INT   0
#define INSTR_TYPE_FP    1
#define INSTR_TYPE_SIMD  2

/* ChampSim reserved register IDs */
#define CS_REG_NONE   0
#define CS_REG_SP     6
#define CS_REG_FLAGS  25
#define CS_REG_PC     26
#define CS_REG_V0     96   /* V0-V31 and their Z0-Z31 aliases */
#define CS_REG_P0     128  /* P0-P15 */
#define CS_REG_FFR    144
#define CS_REG_ZA     145  /* one dependency for the entire array */

typedef struct {
  bool    ok;
  bool    reg_overflow;                        /* a distinct dependency could not fit */
  uint8_t is_branch;                            /* 0, or ChampSim 1..7 */
  uint8_t instr_type;                           /* INSTR_TYPE_* */
  uint8_t src_regs[MAX_DECODED_SOURCES];
  uint8_t n_src;
  uint8_t dst_regs[MAX_DECODED_DESTINATIONS];
  uint8_t n_dst;
} decoded_regs_t;

bool decode_aarch64_init(void);
decoded_regs_t decode_aarch64(const uint8_t *bytes, uint8_t size);

#endif
