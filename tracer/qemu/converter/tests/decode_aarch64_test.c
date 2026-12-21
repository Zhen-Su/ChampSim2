/*
 * Golden AArch64 decoder cases from champsim-infra/tracer/rpoint-cs.
 * The decoder returns a one-based branch type (0 = no branch).
 * Only raw2champsim maps this to the v2 boolean and zero-based reserved[0].
 * Check exact register sets, independent of their order.
 */

#include "../decode.h"

#include <capstone/capstone.h>
#include <stdio.h>

/* ================================================================
 * Golden table
 * ================================================================ */

typedef struct {
  const char   *name;
  uint8_t       bytes[4];
  uint8_t       exp_is_branch;
  uint8_t       exp_instr_type;
  const uint8_t *exp_src;
  uint8_t       exp_n_src;
  const uint8_t *exp_dst;
  uint8_t       exp_n_dst;
} golden_row_t;

/* Expected register sets (order does not matter -- checked as sets). */
static const uint8_t RET_src[]      = { 94 };                 /* LR */
static const uint8_t RET_X19_src[]  = { 83 };                 /* X19 */
static const uint8_t RET_dst[]      = { 26 };                 /* PC */

static const uint8_t BL_dst[]       = { 94, 26 };              /* LR, PC */

static const uint8_t BLR_X0_src[]   = { 64 };                  /* X0 */
static const uint8_t BLR_X0_dst[]   = { 94, 26 };               /* LR, PC */

static const uint8_t BR_X1_src[]    = { 65 };                  /* X1 */
static const uint8_t BR_X1_dst[]    = { 26 };                  /* PC */

static const uint8_t B_dst[]        = { 26 };                  /* PC */

static const uint8_t Beq_src[]      = { 25 };                  /* NZCV */
static const uint8_t Beq_dst[]      = { 26 };                  /* PC */

static const uint8_t CBZ_X2_src[]   = { 66 };                  /* X2 */
static const uint8_t CBZ_X2_dst[]   = { 26 };                  /* PC */

static const uint8_t ADD_src[]      = { 65, 66 };               /* X1, X2 */
static const uint8_t ADD_dst[]      = { 64 };                  /* X0 */

static const uint8_t LDR_src[]      = { 65, 66 };               /* X1, X2 */
static const uint8_t LDR_dst[]      = { 64 };                  /* X0 */

static const uint8_t STP_src[]      = { 64, 65, 6 };            /* X0, X1, SP */

/* Writeback rows: a writeback base register is
 * read+write -- both src and dst. Only the base is written, never the
 * index (LDR has no index operand here; base X1 is the one that moves). */
static const uint8_t STP_WB_src[]   = { 64, 65, 6 };            /* X0, X1, SP */
static const uint8_t STP_WB_dst[]   = { 6 };                    /* SP (writeback) */

static const uint8_t LDR_WB_src[]   = { 65 };                   /* X1 */
static const uint8_t LDR_WB_dst[]   = { 64, 65 };               /* X0, X1 (writeback) */

static const uint8_t LDP_src[]      = { 66 };                   /* X2 */
static const uint8_t LDP_WB_dst[]   = { 64, 65, 66 };           /* X0, X1, X2 (writeback) */
static const uint8_t LDn_src[]      = { 68, 69 };               /* base X4, increment X5 */
static const uint8_t LD4_WB_dst[]   = { 96, 97, 98, 99, 68 };   /* V0..V3, X4 */
static const uint8_t ST4_src[]      = { 96, 97, 98, 99, 68, 69 };

static const uint8_t ATOMIC_BASE[]  = { 66 };                  /* X2 */
static const uint8_t ATOMIC_DATA[]  = { 64, 66 };              /* X0, X2 */
static const uint8_t ATOMIC_PAIR[]  = { 64, 65, 66 };          /* X0, X1, X2 */
static const uint8_t CASP_src[]     = { 64, 65, 66, 67, 68 };  /* X0..X3, X4 */
static const uint8_t EX_STATUS[]    = { 67 };                  /* W3 */

static const uint8_t FADD_src[]     = { 97, 98 };               /* V1, V2 (S view) */
static const uint8_t FADD_dst[]     = { 96 };                  /* V0 (S view) */

static const uint8_t ADDV_src[]     = { 97, 98 };               /* V1, V2 (4S view) */
static const uint8_t ADDV_dst[]     = { 96 };                  /* V0 (4S view) */

/*
 * Encodings (little-endian bytes), verified via
 * `aarch64-linux-gnu-as` + `objdump -d` + `objcopy -O binary`:
 *
 *   ret                        -> c0 03 5f d6
 *   bl _start                  -> 00 00 00 94
 *   blr x0                     -> 00 00 3f d6
 *   br x1                      -> 20 00 1f d6
 *   b _start                   -> 00 00 00 14
 *   b.eq _start                -> 00 00 00 54
 *   cbz x2, _start             -> 02 00 00 b4
 *   add x0, x1, x2             -> 20 00 02 8b
 *   ldr x0, [x1, x2]           -> 20 68 62 f8
 *   stp x0, x1, [sp, #16]      -> e0 07 01 a9
 *   fadd s0, s1, s2            -> 20 28 22 1e
 *   add v0.4s, v1.4s, v2.4s    -> 20 84 a2 4e
 *
 * Writeback rows, verified the same way:
 *   stp x0, x1, [sp, #16]!     -> e0 07 81 a9   (pre-index writeback)
 *   ldr x0, [x1], #8           -> 20 84 40 f8   (post-index writeback)
 */
static const golden_row_t GOLDEN[] = {
#if CS_API_MAJOR >= 5
  { "RETAA",                   {0xff,0x0b,0x5f,0xd6}, 6, INSTR_TYPE_INT,
    (const uint8_t[]){94, 6}, 2, RET_dst, 1 },
  { "BRAA X9,X10",             {0x2a,0x09,0x1f,0xd7}, 2, INSTR_TYPE_INT,
    (const uint8_t[]){73, 74}, 2, BR_X1_dst, 1 },
  { "BLRAA X9,SP",             {0x3f,0x09,0x3f,0xd7}, 5, INSTR_TYPE_INT,
    (const uint8_t[]){73, 6}, 2, BL_dst, 2 },
  { "BC.eq #x",                {0x10,0x00,0x00,0x54}, 3, INSTR_TYPE_INT,
    Beq_src, 1, Beq_dst, 1 },
#endif
  { "RET",                     {0xc0,0x03,0x5f,0xd6}, 6, INSTR_TYPE_INT,
    RET_src, 1, RET_dst, 1 },
  { "RET X19",                 {0x60,0x02,0x5f,0xd6}, 6, INSTR_TYPE_INT,
    RET_X19_src, 1, RET_dst, 1 },
  { "BL #x",                   {0x00,0x00,0x00,0x94}, 4, INSTR_TYPE_INT,
    NULL, 0, BL_dst, 2 },
  { "BLR X0",                  {0x00,0x00,0x3f,0xd6}, 5, INSTR_TYPE_INT,
    BLR_X0_src, 1, BLR_X0_dst, 2 },
  { "BR X1",                   {0x20,0x00,0x1f,0xd6}, 2, INSTR_TYPE_INT,
    BR_X1_src, 1, BR_X1_dst, 1 },
  { "B #x",                    {0x00,0x00,0x00,0x14}, 1, INSTR_TYPE_INT,
    NULL, 0, B_dst, 1 },
  { "B.eq #x",                 {0x00,0x00,0x00,0x54}, 3, INSTR_TYPE_INT,
    Beq_src, 1, Beq_dst, 1 },
  { "CBZ X2,#x",                {0x02,0x00,0x00,0xb4}, 3, INSTR_TYPE_INT,
    CBZ_X2_src, 1, CBZ_X2_dst, 1 },
  { "CBNZ X2,#x",               {0x02,0x00,0x00,0xb5}, 3, INSTR_TYPE_INT,
    CBZ_X2_src, 1, CBZ_X2_dst, 1 },
  { "TBZ W2,#1,#x",             {0x02,0x00,0x08,0x36}, 3, INSTR_TYPE_INT,
    CBZ_X2_src, 1, CBZ_X2_dst, 1 },
  { "TBNZ W2,#1,#x",            {0x02,0x00,0x08,0x37}, 3, INSTR_TYPE_INT,
    CBZ_X2_src, 1, CBZ_X2_dst, 1 },
  { "B.AL #x",                  {0x0e,0x00,0x00,0x54}, 1, INSTR_TYPE_INT,
    NULL, 0, B_dst, 1 },
  { "B.NV #x",                  {0x0f,0x00,0x00,0x54}, 1, INSTR_TYPE_INT,
    NULL, 0, B_dst, 1 },
  { "ERET",                     {0xe0,0x03,0x9f,0xd6}, 7, INSTR_TYPE_INT,
    NULL, 0, B_dst, 1 },
  { "ADD X0,X1,X2",             {0x20,0x00,0x02,0x8b}, 0, INSTR_TYPE_INT,
    ADD_src, 2, ADD_dst, 1 },
  { "SUB SP,SP,#16",            {0xff,0x43,0x00,0xd1}, 0, INSTR_TYPE_INT,
    (const uint8_t[]){6}, 1, (const uint8_t[]){6}, 1 },
  { "ADD SP,SP,#16",            {0xff,0x43,0x00,0x91}, 0, INSTR_TYPE_INT,
    (const uint8_t[]){6}, 1, (const uint8_t[]){6}, 1 },
  { "CMP X4,X10",               {0x9f,0x00,0x0a,0xeb}, 0, INSTR_TYPE_INT,
    (const uint8_t[]){68, 74}, 2, (const uint8_t[]){25}, 1 },
  { "CMP SP,#16",               {0xff,0x43,0x00,0xf1}, 0, INSTR_TYPE_INT,
    (const uint8_t[]){6}, 1, (const uint8_t[]){25}, 1 },
  { "CMN W3,#1",                {0x7f,0x04,0x00,0x31}, 0, INSTR_TYPE_INT,
    (const uint8_t[]){67}, 1, (const uint8_t[]){25}, 1 },
  { "ADDS W2,W2,#1",            {0x42,0x04,0x00,0x31}, 0, INSTR_TYPE_INT,
    (const uint8_t[]){66}, 1, (const uint8_t[]){66, 25}, 2 },
  { "ADDS X3,SP,W4,UXTW",       {0xe3,0x43,0x24,0xab}, 0, INSTR_TYPE_INT,
    (const uint8_t[]){6, 68}, 2, (const uint8_t[]){67, 25}, 2 },
  { "NEGS X1,X2",               {0xe1,0x03,0x02,0xeb}, 0, INSTR_TYPE_INT,
    (const uint8_t[]){66}, 1, (const uint8_t[]){65, 25}, 2 },
  { "TST X1,#0x7f",             {0x3f,0x18,0x40,0xf2}, 0, INSTR_TYPE_INT,
    (const uint8_t[]){65}, 1, (const uint8_t[]){25}, 1 },
  { "TST W4,W2",                {0x9f,0x00,0x02,0x6a}, 0, INSTR_TYPE_INT,
    (const uint8_t[]){68, 66}, 2, (const uint8_t[]){25}, 1 },
  { "BICS X0,X1,X2",            {0x20,0x00,0x22,0xea}, 0, INSTR_TYPE_INT,
    ADD_src, 2, (const uint8_t[]){64, 25}, 2 },
  { "SXTW X6,W2",               {0x46,0x7c,0x40,0x93}, 0, INSTR_TYPE_INT,
    (const uint8_t[]){66}, 1, (const uint8_t[]){70}, 1 },
  { "LSR X5,X4,#32",            {0x85,0xfc,0x60,0xd3}, 0, INSTR_TYPE_INT,
    (const uint8_t[]){68}, 1, (const uint8_t[]){69}, 1 },
  { "BFI X5,X4,#32,#8",         {0x85,0x1c,0x60,0xb3}, 0, INSTR_TYPE_INT,
    (const uint8_t[]){69, 68}, 2, (const uint8_t[]){69}, 1 },
  { "MOVZ X10,#1200",           {0x0a,0x96,0x80,0xd2}, 0, INSTR_TYPE_INT,
    NULL, 0, (const uint8_t[]){74}, 1 },
  { "MOVN W0,#7",               {0xe0,0x00,0x80,0x12}, 0, INSTR_TYPE_INT,
    NULL, 0, (const uint8_t[]){64}, 1 },
  { "MOVK X1,#1,LSL #16",       {0x21,0x00,0xa0,0xf2}, 0, INSTR_TYPE_INT,
    (const uint8_t[]){65}, 1, (const uint8_t[]){65}, 1 },
  /* Exclusives, ordered loads/stores and atomics never modify NZCV.
   * Status is written by STXR/STXP even when the store fails. */
  { "LDXR X0,[X2]",             {0x40,0x7c,0x5f,0xc8}, 0, INSTR_TYPE_INT,
    ATOMIC_BASE, 1, (const uint8_t[]){64}, 1 },
  { "STXR W3,X0,[X2]",          {0x40,0x7c,0x03,0xc8}, 0, INSTR_TYPE_INT,
    ATOMIC_DATA, 2, EX_STATUS, 1 },
  { "LDAXR W0,[X2]",            {0x40,0xfc,0x5f,0x88}, 0, INSTR_TYPE_INT,
    ATOMIC_BASE, 1, (const uint8_t[]){64}, 1 },
  { "STLXR W3,W0,[X2]",         {0x40,0xfc,0x03,0x88}, 0, INSTR_TYPE_INT,
    ATOMIC_DATA, 2, EX_STATUS, 1 },
  { "LDXP X0,X1,[X2]",          {0x40,0x04,0x7f,0xc8}, 0, INSTR_TYPE_INT,
    ATOMIC_BASE, 1, (const uint8_t[]){64, 65}, 2 },
  { "STXP W3,X0,X1,[X2]",       {0x40,0x04,0x23,0xc8}, 0, INSTR_TYPE_INT,
    ATOMIC_PAIR, 3, EX_STATUS, 1 },
  { "LDAXP W0,W1,[X2]",         {0x40,0x84,0x7f,0x88}, 0, INSTR_TYPE_INT,
    ATOMIC_BASE, 1, (const uint8_t[]){64, 65}, 2 },
  { "STLXP W3,W0,W1,[X2]",      {0x40,0x84,0x23,0x88}, 0, INSTR_TYPE_INT,
    ATOMIC_PAIR, 3, EX_STATUS, 1 },
  { "LDAR X0,[X2]",             {0x40,0xfc,0xdf,0xc8}, 0, INSTR_TYPE_INT,
    ATOMIC_BASE, 1, (const uint8_t[]){64}, 1 },
  { "STLR X0,[X2]",             {0x40,0xfc,0x9f,0xc8}, 0, INSTR_TYPE_INT,
    ATOMIC_DATA, 2, NULL, 0 },
  { "LDAPR X0,[X2]",            {0x40,0xc0,0xbf,0xf8}, 0, INSTR_TYPE_INT,
    ATOMIC_BASE, 1, (const uint8_t[]){64}, 1 },
  { "LDADD X0,X1,[X2]",         {0x41,0x00,0x20,0xf8}, 0, INSTR_TYPE_INT,
    ATOMIC_DATA, 2, (const uint8_t[]){65}, 1 },
  { "LDADDAL W0,W1,[X2]",       {0x41,0x00,0xe0,0xb8}, 0, INSTR_TYPE_INT,
    ATOMIC_DATA, 2, (const uint8_t[]){65}, 1 },
  { "STADD X0,[SP]",            {0xff,0x03,0x20,0xf8}, 0, INSTR_TYPE_INT,
    (const uint8_t[]){64, 6}, 2, NULL, 0 },
  { "LDUMAXALH W3,W4,[SP]",     {0xe4,0x63,0xe3,0x78}, 0, INSTR_TYPE_INT,
    (const uint8_t[]){67, 6}, 2, (const uint8_t[]){68}, 1 },
  { "SWP X0,X1,[X2]",           {0x41,0x80,0x20,0xf8}, 0, INSTR_TYPE_INT,
    ATOMIC_DATA, 2, (const uint8_t[]){65}, 1 },
  { "SWPAB W3,WZR,[X4]",        {0x9f,0x80,0xa3,0x38}, 0, INSTR_TYPE_INT,
    (const uint8_t[]){67, 68}, 2, NULL, 0 },
  { "CAS X0,X1,[X2]",           {0x41,0x7c,0xa0,0xc8}, 0, INSTR_TYPE_INT,
    ATOMIC_PAIR, 3, (const uint8_t[]){64}, 1 },
  { "CASAL W0,W1,[X2]",         {0x41,0xfc,0xe0,0x88}, 0, INSTR_TYPE_INT,
    ATOMIC_PAIR, 3, (const uint8_t[]){64}, 1 },
  { "CASP X0,X1,X2,X3,[X4]",    {0x82,0x7c,0x20,0x48}, 0, INSTR_TYPE_INT,
    CASP_src, 5, (const uint8_t[]){64, 65}, 2 },
  { "CASPAL W0,W1,W2,W3,[X4]",  {0x82,0xfc,0x60,0x08}, 0, INSTR_TYPE_INT,
    CASP_src, 5, (const uint8_t[]){64, 65}, 2 },
  { "CASPA X30,XZR,X2,X3,[SP]", {0xe2,0x7f,0x7e,0x48}, 0, INSTR_TYPE_INT,
    (const uint8_t[]){94, 66, 67, 6}, 4, (const uint8_t[]){94}, 1 },
  { "CLREX",                    {0x5f,0x3f,0x03,0xd5}, 0, INSTR_TYPE_INT,
    NULL, 0, NULL, 0 },
  { "DMB ISH",                  {0xbf,0x3b,0x03,0xd5}, 0, INSTR_TYPE_INT,
    NULL, 0, NULL, 0 },
  { "DSB SY",                   {0x9f,0x3f,0x03,0xd5}, 0, INSTR_TYPE_INT,
    NULL, 0, NULL, 0 },
  { "ISB",                      {0xdf,0x3f,0x03,0xd5}, 0, INSTR_TYPE_INT,
    NULL, 0, NULL, 0 },
  { "LDR X0,[X1,X2]",           {0x20,0x68,0x62,0xf8}, 0, INSTR_TYPE_INT,
    LDR_src, 2, LDR_dst, 1 },
  { "STP X0,X1,[SP,#16]",       {0xe0,0x07,0x01,0xa9}, 0, INSTR_TYPE_INT,
    STP_src, 3, NULL, 0 },
  { "STP X0,X1,[SP,#16]!",      {0xe0,0x07,0x81,0xa9}, 0, INSTR_TYPE_INT,
    STP_WB_src, 3, STP_WB_dst, 1 },
  { "LDR X0,[X1],#8",           {0x20,0x84,0x40,0xf8}, 0, INSTR_TYPE_INT,
    LDR_WB_src, 1, LDR_WB_dst, 2 },
  { "LDP X29,X30,[SP],#16",     {0xfd,0x7b,0xc1,0xa8}, 0, INSTR_TYPE_INT,
    (const uint8_t[]){6}, 1, (const uint8_t[]){93, 94, 6}, 3 },
  { "LDP X0,X1,[X2],#16",       {0x40,0x04,0xc1,0xa8}, 0, INSTR_TYPE_INT,
    LDP_src, 1, LDP_WB_dst, 3 },
  { "LDP X0,X1,[X2,#-16]!",     {0x40,0x04,0xff,0xa9}, 0, INSTR_TYPE_INT,
    LDP_src, 1, LDP_WB_dst, 3 },
  { "LDP X0,X1,[X2]",           {0x40,0x04,0x40,0xa9}, 0, INSTR_TYPE_INT,
    LDP_src, 1, (const uint8_t[]){64, 65}, 2 },
  { "LDP X0,XZR,[X2],#16",      {0x40,0x7c,0xc1,0xa8}, 0, INSTR_TYPE_INT,
    LDP_src, 1, (const uint8_t[]){64, 66}, 2 },
  { "LDP Q0,Q1,[X2],#32",       {0x40,0x04,0xc1,0xac}, 0, INSTR_TYPE_SIMD,
    LDP_src, 1, (const uint8_t[]){96, 97, 66}, 3 },
  { "LD1 {V0.16B-V3.16B},[X4],#64", {0x80,0x20,0xdf,0x4c}, 0, INSTR_TYPE_SIMD,
    (const uint8_t[]){68}, 1, LD4_WB_dst, 5 },
  { "LD2 {V0.16B-V1.16B},[X4],X5", {0x80,0x80,0xc5,0x4c}, 0, INSTR_TYPE_SIMD,
    LDn_src, 2, (const uint8_t[]){96, 97, 68}, 3 },
  { "LD3 {V0.16B-V2.16B},[X4],X5", {0x80,0x40,0xc5,0x4c}, 0, INSTR_TYPE_SIMD,
    LDn_src, 2, (const uint8_t[]){96, 97, 98, 68}, 4 },
  { "LD4 {V0.16B-V3.16B},[X4],X5", {0x80,0x00,0xc5,0x4c}, 0, INSTR_TYPE_SIMD,
    LDn_src, 2, LD4_WB_dst, 5 },
  { "LD4R {V0.16B-V3.16B},[X4],X5", {0x80,0xe0,0xe5,0x4d}, 0, INSTR_TYPE_SIMD,
    LDn_src, 2, LD4_WB_dst, 5 },
  { "LD4 {V0.B-V3.B}[0],[X4],X5", {0x80,0x20,0xe5,0x0d}, 0, INSTR_TYPE_SIMD,
    ST4_src, 6, LD4_WB_dst, 5 },
  { "ST1 {V0.16B-V3.16B},[X4],X5", {0x80,0x20,0x85,0x4c}, 0, INSTR_TYPE_SIMD,
    ST4_src, 6, (const uint8_t[]){68}, 1 },
  { "ST4 {V0.B-V3.B}[0],[X4],X5", {0x80,0x20,0xa5,0x0d}, 0, INSTR_TYPE_SIMD,
    ST4_src, 6, (const uint8_t[]){68}, 1 },
  { "FADD S0,S1,S2",            {0x20,0x28,0x22,0x1e}, 0, INSTR_TYPE_SIMD,
    FADD_src, 2, FADD_dst, 1 },
  { "ADD V0.4S,V1.4S,V2.4S",    {0x20,0x84,0xa2,0x4e}, 0, INSTR_TYPE_SIMD,
    ADDV_src, 2, ADDV_dst, 1 },
#if CS_API_MAJOR >= 5
  /* Assembled with GNU as for armv9-a+sve2+sme. Z0-Z31 share IDs with
   * V0-V31. P0-P15, FFR and ZA have independent IDs above that range. */
  { "PTRUE P15.B", {0xef,0xe3,0x18,0x25}, 0, INSTR_TYPE_SIMD,
    NULL, 0, (const uint8_t[]){143}, 1 },
  { "PTRUES P1.H", {0xe1,0xe3,0x59,0x25}, 0, INSTR_TYPE_SIMD,
    NULL, 0, (const uint8_t[]){129, 25}, 2 },
  { "WHILELT P2.D,X3,X4", {0x62,0x14,0xe4,0x25}, 0, INSTR_TYPE_SIMD,
    (const uint8_t[]){67, 68}, 2, (const uint8_t[]){130, 25}, 2 },
  { "PTEST P2,P3.B", {0x60,0xc8,0x50,0x25}, 0, INSTR_TYPE_SIMD,
    (const uint8_t[]){130, 131}, 2, (const uint8_t[]){25}, 1 },
  { "SETFFR", {0x00,0x90,0x2c,0x25}, 0, INSTR_TYPE_SIMD,
    NULL, 0, (const uint8_t[]){144}, 1 },
  { "WRFFR P3.B", {0x60,0x90,0x28,0x25}, 0, INSTR_TYPE_SIMD,
    (const uint8_t[]){131}, 1, (const uint8_t[]){144}, 1 },
  { "RDFFR P4.B", {0x04,0xf0,0x19,0x25}, 0, INSTR_TYPE_SIMD,
    (const uint8_t[]){144}, 1, (const uint8_t[]){132}, 1 },
  { "RDFFRS P4.B,P3/Z", {0x64,0xf0,0x58,0x25}, 0, INSTR_TYPE_SIMD,
    (const uint8_t[]){144, 131}, 2, (const uint8_t[]){132, 25}, 2 },
  { "LDFF1W {Z2.S},P3/Z,[X4]", {0x82,0x6c,0x5f,0xa5}, 0, INSTR_TYPE_SIMD,
    (const uint8_t[]){131, 68, 144}, 3, (const uint8_t[]){98, 144}, 2 },
  { "LDNF1W {Z2.S},P3/Z,[X4]", {0x82,0xac,0x50,0xa5}, 0, INSTR_TYPE_SIMD,
    (const uint8_t[]){131, 68, 144}, 3, (const uint8_t[]){98, 144}, 2 },
  { "LD1W {Z17.S},P3/Z,[X4]", {0x91,0xac,0x40,0xa5}, 0, INSTR_TYPE_SIMD,
    (const uint8_t[]){131, 68}, 2, (const uint8_t[]){113}, 1 },
  { "LD1B {Z0.B},P0/Z,[SP]", {0xe0,0xa3,0x00,0xa4}, 0, INSTR_TYPE_SIMD,
    (const uint8_t[]){128, 6}, 2, (const uint8_t[]){96}, 1 },
  { "ST1D {Z31.D},P7,[X1,X2,LSL #3]", {0x3f,0x5c,0xe2,0xe5}, 0, INSTR_TYPE_SIMD,
    (const uint8_t[]){127, 135, 65, 66}, 4, NULL, 0 },
  { "LD1W {Z20.S},P5/Z,[X2,Z0.S,UXTW #2]", {0x54,0x54,0x20,0x85}, 0, INSTR_TYPE_SIMD,
    (const uint8_t[]){133, 66, 96}, 3, (const uint8_t[]){116}, 1 },
  { "LD4W {Z30.S-Z1.S},P2/Z,[X2,X3,LSL #2]", {0x5e,0xc8,0x63,0xa5}, 0, INSTR_TYPE_SIMD,
    (const uint8_t[]){130, 66, 67}, 3, (const uint8_t[]){126, 127, 96, 97}, 4 },
  { "STR P3,[X0]", {0x03,0x00,0x80,0xe5}, 0, INSTR_TYPE_SIMD,
    (const uint8_t[]){131, 64}, 2, NULL, 0 },
  { "ADD Z1.S,P2/M,Z1.S,Z3.S", {0x61,0x08,0x80,0x04}, 0, INSTR_TYPE_SIMD,
    (const uint8_t[]){97, 130, 99}, 3, (const uint8_t[]){97}, 1 },
  { "ADD Z1.S,Z2.S,Z3.S", {0x41,0x00,0xa3,0x04}, 0, INSTR_TYPE_SIMD,
    (const uint8_t[]){98, 99}, 2, (const uint8_t[]){97}, 1 },
  { "FMLA Z1.S,P2/M,Z3.S,Z4.S", {0x61,0x08,0xa4,0x65}, 0, INSTR_TYPE_SIMD,
    (const uint8_t[]){97, 130, 99, 100}, 4, (const uint8_t[]){97}, 1 },
  { "ABS Z1.S,P2/M,Z3.S", {0x61,0xa8,0x96,0x04}, 0, INSTR_TYPE_SIMD,
    (const uint8_t[]){97, 130, 99}, 3, (const uint8_t[]){97}, 1 },
  { "SEL Z1.D,P2,Z3.D,Z4.D", {0x61,0xc8,0xe4,0x05}, 0, INSTR_TYPE_SIMD,
    (const uint8_t[]){130, 99, 100}, 3, (const uint8_t[]){97}, 1 },
  { "MOV Z1.D,P3/Z,#5", {0xa1,0x00,0xd3,0x05}, 0, INSTR_TYPE_SIMD,
    (const uint8_t[]){131}, 1, (const uint8_t[]){97}, 1 },
  { "MOV Z1.D,P3/M,#5", {0xa1,0x40,0xd3,0x05}, 0, INSTR_TYPE_SIMD,
    (const uint8_t[]){97, 131}, 2, (const uint8_t[]){97}, 1 },
  { "MOVPRFX Z2.D,P1/Z,Z5.D", {0xa2,0x24,0xd0,0x04}, 0, INSTR_TYPE_SIMD,
    (const uint8_t[]){129, 101}, 2, (const uint8_t[]){98}, 1 },
  { "CMPEQ P2.S,P4/Z,Z0.S,Z1.S", {0x02,0xb0,0x81,0x24}, 0, INSTR_TYPE_SIMD,
    (const uint8_t[]){132, 96, 97}, 3, (const uint8_t[]){130, 25}, 2 },
  { "SQADD Z0.B,P1/M,Z0.B,Z2.B", {0x40,0x84,0x18,0x44}, 0, INSTR_TYPE_SIMD,
    (const uint8_t[]){96, 129, 98}, 3, (const uint8_t[]){96}, 1 },
  { "SADDLB Z0.S,Z1.H,Z2.H", {0x20,0x00,0x82,0x45}, 0, INSTR_TYPE_SIMD,
    (const uint8_t[]){97, 98}, 2, (const uint8_t[]){96}, 1 },
  { "SDOT Z0.S,Z1.B,Z2.B", {0x20,0x00,0x82,0x44}, 0, INSTR_TYPE_SIMD,
    (const uint8_t[]){96, 97, 98}, 3, (const uint8_t[]){96}, 1 },
  { "ZERO {ZA}", {0xff,0x00,0x08,0xc0}, 0, INSTR_TYPE_SIMD,
    NULL, 0, (const uint8_t[]){145}, 1 },
  { "ZERO {ZA1.S}", {0x22,0x00,0x08,0xc0}, 0, INSTR_TYPE_SIMD,
    (const uint8_t[]){145}, 1, (const uint8_t[]){145}, 1 },
  { "FMOPA ZA1.S,P2/M,P3/M,Z4.S,Z5.S", {0x81,0x68,0x85,0x80}, 0, INSTR_TYPE_SIMD,
    (const uint8_t[]){145, 130, 131, 100, 101}, 5, (const uint8_t[]){145}, 1 },
  { "SMOPA ZA0.S,P0/M,P1/M,Z2.B,Z3.B", {0x40,0x20,0x83,0xa0}, 0, INSTR_TYPE_SIMD,
    (const uint8_t[]){145, 128, 129, 98, 99}, 5, (const uint8_t[]){145}, 1 },
  { "MOVA ZA2H.S[W12,0],P2/M,Z5.S", {0xa8,0x08,0x80,0xc0}, 0, INSTR_TYPE_SIMD,
    (const uint8_t[]){145, 76, 130, 101}, 4, (const uint8_t[]){145}, 1 },
  { "MOVA Z5.S,P2/M,ZA2H.S[W12,0]", {0x05,0x09,0x82,0xc0}, 0, INSTR_TYPE_SIMD,
    (const uint8_t[]){101, 130, 145, 76}, 4, (const uint8_t[]){101}, 1 },
  { "LD1W {ZA2H.S[W12,0]},P1/Z,[X2,X3,LSL #2]", {0x48,0x04,0x83,0xe0}, 0, INSTR_TYPE_SIMD,
    (const uint8_t[]){145, 76, 129, 66, 67}, 5, (const uint8_t[]){145}, 1 },
  { "ST1W {ZA2H.S[W12,0]},P1,[X2,X3,LSL #2]", {0x48,0x04,0xa3,0xe0}, 0, INSTR_TYPE_SIMD,
    (const uint8_t[]){145, 76, 129, 66, 67}, 5, NULL, 0 },
#endif
};

#define NUM_GOLDEN (sizeof(GOLDEN) / sizeof(GOLDEN[0]))

/* ================================================================
 * Set-membership helpers (order-independent, exact count)
 * ================================================================ */

static int contains(const uint8_t *arr, uint8_t n, uint8_t v)
{
  for (uint8_t i = 0; i < n; i++)
    if (arr[i] == v) return 1;
  return 0;
}

/* True iff {a[0..na)} == {b[0..nb)} as sets (no duplicates assumed in
 * either -- decode_aarch64's add_src/add_dst dedupe, and the golden
 * arrays above are hand-written without duplicates). */
static int set_equal(const uint8_t *a, uint8_t na, const uint8_t *b, uint8_t nb)
{
  if (na != nb) return 0;
  for (uint8_t i = 0; i < na; i++)
    if (!contains(b, nb, a[i]) || !contains(a, na, b[i])) return 0;
  return 1;
}

static void print_set(const uint8_t *a, uint8_t n)
{
  printf("{");
  for (uint8_t i = 0; i < n; i++) printf("%s%u", i ? "," : "", a[i]);
  printf("}");
}

/* ================================================================
 * main
 * ================================================================ */

int main(void)
{
  int npass = 0;
  int nfail = 0;

  for (size_t i = 0; i < NUM_GOLDEN; i++) {
    const golden_row_t *g = &GOLDEN[i];
    decoded_regs_t d = decode_aarch64(g->bytes, 4);

    int row_ok = 1;

    if (!d.ok) {
      printf("FAIL [%s]: decode_aarch64 returned ok=false (expected a "
             "successful decode)\n", g->name);
      row_ok = 0;
    }
    if (d.reg_overflow) {
      printf("FAIL [%s]: unexpected register overflow\n", g->name);
      row_ok = 0;
    }
    if (d.ok && d.is_branch != g->exp_is_branch) {
      printf("FAIL [%s]: is_branch expected=%u actual=%u\n",
             g->name, g->exp_is_branch, d.is_branch);
      row_ok = 0;
    }
    if (d.ok && d.instr_type != g->exp_instr_type) {
      printf("FAIL [%s]: instr_type expected=%u actual=%u\n",
             g->name, g->exp_instr_type, d.instr_type);
      row_ok = 0;
    }
    if (d.ok && !set_equal(d.src_regs, d.n_src, g->exp_src, g->exp_n_src)) {
      printf("FAIL [%s]: src_regs expected=", g->name);
      print_set(g->exp_src, g->exp_n_src);
      printf(" actual=");
      print_set(d.src_regs, d.n_src);
      printf("\n");
      row_ok = 0;
    }
    if (d.ok && !set_equal(d.dst_regs, d.n_dst, g->exp_dst, g->exp_n_dst)) {
      printf("FAIL [%s]: dst_regs expected=", g->name);
      print_set(g->exp_dst, g->exp_n_dst);
      printf(" actual=");
      print_set(d.dst_regs, d.n_dst);
      printf("\n");
      row_ok = 0;
    }

    if (row_ok) npass++;
    else        nfail++;
  }

  static const uint8_t invalid[][4] = {
    {0x82,0x7c,0x21,0x48}, /* CASP with odd Rs */
    {0x83,0x7c,0x20,0x48}, /* CASP with odd Rt */
    {0x41,0x90,0x20,0xf8}, /* reserved atomic opcode */
    {0x41,0xc0,0x20,0xf8}, /* outside the LDAPR encoding */
  };
  for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
    if (decode_aarch64(invalid[i], 4).ok) {
      printf("FAIL [invalid atomic %zu]: unexpected successful decode\n", i);
      ++nfail;
    } else {
      ++npass;
    }
  }
#if CS_API_MAJOR >= 5
  /* Four vector sources plus predicate, base and index exceeds v2. */
  const uint8_t st4w[] = {0x5e,0x68,0x63,0xe5};
  if (!decode_aarch64(st4w, 4).reg_overflow) {
    puts("FAIL [ST4W]: expected seven-source overflow");
    ++nfail;
  } else ++npass;

  /* No access flags and no rule for HISTCNT. Do not invent dependencies. */
  const uint8_t unsupported[] = {0x61,0xc8,0xa4,0x45};
  if (decode_aarch64(unsupported, 4).ok) {
    puts("FAIL [HISTCNT]: expected unsupported instruction");
    ++nfail;
  } else ++npass;
#endif
  printf("PASS %d/%d\n", npass, npass + nfail);
  return nfail != 0;
}
