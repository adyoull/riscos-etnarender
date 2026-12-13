/* etna_pctr_names.h: made by tools/mkpctr.py from Linux's etnaviv_perfmon.c
   (GPL-2.0, Copyright (C) 2017 Etnaviv Project, Zodiac Inflight Innovations):
   the 3D core's performance counter events (doms_3d), in Linux's order, and
   how Linux reads each (its sample functions). Names are Linux's domain and
   signal; descriptions give Mesa's name too. */
#define ETNA_PCTR_EVENTS 47
#define ETNA_PCTR_PERF 0		/* perf_reg_read: config <- data, then the profile register */
#define ETNA_PCTR_PIPE_PERF 1	/* pipe_perf_reg_read: the same on each pixel pipe, summed */
#define ETNA_PCTR_PIPE_REG 2	/* pipe_reg_read: register data on each pixel pipe, summed */
#define ETNA_PCTR_CYCLES 3	/* hi_total_cycle_read */
#define ETNA_PCTR_IDLE 4	/* hi_total_idle_cycle_read */
struct etna_pctr_event { uint16_t name, desc; uint16_t config, read; uint32_t data; uint8_t kind, pad[3]; };
static const struct etna_pctr_event etna_pctr_events[ETNA_PCTR_EVENTS] = {
  {     0,    21, 0x478, 0x46c, 0x00000040, 2, {0} },	/* HI-TOTAL_READ_BYTES8 */
  {   122,   144, 0x478, 0x46c, 0x00000044, 2, {0} },	/* HI-TOTAL_WRITE_BYTES8 */
  {   247,   263, 0x478, 0x46c, 0x00000000, 3, {0} },	/* HI-TOTAL_CYCLES */
  {   357,   372, 0x478, 0x46c, 0x00000000, 4, {0} },	/* HI-IDLE_CYCLES */
  {   511,   546, 0x478, 0x46c, 0x00000000, 0, {0} },	/* HI-AXI_CYCLES_READ_REQUEST_STALLED */
  {   639,   675, 0x478, 0x46c, 0x00000100, 0, {0} },	/* HI-AXI_CYCLES_WRITE_REQUEST_STALLED */
  {   770,   803, 0x478, 0x46c, 0x00000200, 0, {0} },	/* HI-AXI_CYCLES_WRITE_DATA_STALLED */
  {   890,   926, 0x470, 0x454, 0x00000000, 1, {0} },	/* PE-PIXEL_COUNT_KILLED_BY_COLOR_PIPE */
  {  1038,  1074, 0x470, 0x454, 0x00010000, 1, {0} },	/* PE-PIXEL_COUNT_KILLED_BY_DEPTH_PIPE */
  {  1181,  1216, 0x470, 0x454, 0x00020000, 1, {0} },	/* PE-PIXEL_COUNT_DRAWN_BY_COLOR_PIPE */
  {  1298,  1333, 0x470, 0x454, 0x00030000, 1, {0} },	/* PE-PIXEL_COUNT_DRAWN_BY_DEPTH_PIPE */
  {  1414,  1431, 0x470, 0x45c, 0x04000000, 0, {0} },	/* SH-SHADER_CYCLES */
  {  1495,  1514, 0x470, 0x45c, 0x07000000, 0, {0} },	/* SH-PS_INST_COUNTER */
  {  1576,  1602, 0x470, 0x45c, 0x08000000, 0, {0} },	/* SH-RENDERED_PIXEL_COUNTER */
  {  1673,  1692, 0x470, 0x45c, 0x09000000, 1, {0} },	/* SH-VS_INST_COUNTER */
  {  1755,  1783, 0x470, 0x45c, 0x0a000000, 1, {0} },	/* SH-RENDERED_VERTICE_COUNTER */
  {  1859,  1886, 0x470, 0x45c, 0x0b000000, 1, {0} },	/* SH-VTX_BRANCH_INST_COUNTER */
  {  1964,  1990, 0x470, 0x45c, 0x0c000000, 1, {0} },	/* SH-VTX_TEXLD_INST_COUNTER */
  {  2057,  2084, 0x470, 0x45c, 0x0d000000, 1, {0} },	/* SH-PXL_BRANCH_INST_COUNTER */
  {  2161,  2187, 0x470, 0x45c, 0x0e000000, 1, {0} },	/* SH-PXL_TEXLD_INST_COUNTER */
  {  2253,  2274, 0x474, 0x460, 0x00000003, 0, {0} },	/* PA-INPUT_VTX_COUNTER */
  {  2341,  2363, 0x474, 0x460, 0x00000004, 0, {0} },	/* PA-INPUT_PRIM_COUNTER */
  {  2433,  2456, 0x474, 0x460, 0x00000005, 0, {0} },	/* PA-OUTPUT_PRIM_COUNTER */
  {  2529,  2554, 0x474, 0x460, 0x00000006, 1, {0} },	/* PA-DEPTH_CLIPPED_COUNTER */
  {  2641,  2669, 0x474, 0x460, 0x00000007, 1, {0} },	/* PA-TRIVIAL_REJECTED_COUNTER */
  {  2755,  2773, 0x474, 0x460, 0x00000008, 1, {0} },	/* PA-CULLED_COUNTER */
  {  2836,  2861, 0x474, 0x464, 0x00000000, 0, {0} },	/* SE-CULLED_TRIANGLE_COUNT */
  {  2933,  2955, 0x474, 0x464, 0x00000100, 0, {0} },	/* SE-CULLED_LINES_COUNT */
  {  3020,  3041, 0x474, 0x448, 0x00000000, 0, {0} },	/* RA-VALID_PIXEL_COUNT */
  {  3106,  3126, 0x474, 0x448, 0x00010000, 0, {0} },	/* RA-TOTAL_QUAD_COUNT */
  {  3193,  3227, 0x474, 0x448, 0x00020000, 0, {0} },	/* RA-VALID_QUAD_COUNT_AFTER_EARLY_Z */
  {  3312,  3337, 0x474, 0x448, 0x00030000, 0, {0} },	/* RA-TOTAL_PRIMITIVE_COUNT */
  {  3397,  3424, 0x474, 0x448, 0x00090000, 0, {0} },	/* RA-PIPE_CACHE_MISS_COUNTER */
  {  3493,  3524, 0x474, 0x448, 0x000a0000, 0, {0} },	/* RA-PREFETCH_CACHE_MISS_COUNTER */
  {  3601,  3622, 0x474, 0x448, 0x000b0000, 0, {0} },	/* RA-CULLED_QUAD_COUNT */
  {  3694,  3721, 0x474, 0x44c, 0x00000000, 0, {0} },	/* TX-TOTAL_BILINEAR_REQUESTS */
  {  3787,  3815, 0x474, 0x44c, 0x01000000, 0, {0} },	/* TX-TOTAL_TRILINEAR_REQUESTS */
  {  3883,  3919, 0x474, 0x44c, 0x02000000, 0, {0} },	/* TX-TOTAL_DISCARDED_TEXTURE_REQUESTS */
  {  3995,  4021, 0x474, 0x44c, 0x03000000, 0, {0} },	/* TX-TOTAL_TEXTURE_REQUESTS */
  {  4077,  4095, 0x474, 0x44c, 0x05000000, 0, {0} },	/* TX-MEM_READ_COUNT */
  {  4157,  4181, 0x474, 0x44c, 0x06000000, 0, {0} },	/* TX-MEM_READ_IN_8B_COUNT */
  {  4264,  4284, 0x474, 0x44c, 0x07000000, 0, {0} },	/* TX-CACHE_MISS_COUNT */
  {  4338,  4363, 0x474, 0x44c, 0x08000000, 0, {0} },	/* TX-CACHE_HIT_TEXEL_COUNT */
  {  4435,  4461, 0x474, 0x44c, 0x09000000, 0, {0} },	/* TX-CACHE_MISS_TEXEL_COUNT */
  {  4538,  4573, 0x478, 0x468, 0x00000001, 0, {0} },	/* MC-TOTAL_READ_REQ_8B_FROM_PIPELINE */
  {  4671,  4700, 0x478, 0x468, 0x00000002, 0, {0} },	/* MC-TOTAL_READ_REQ_8B_FROM_IP */
  {  4801,  4837, 0x478, 0x468, 0x00000003, 0, {0} },	/* MC-TOTAL_WRITE_REQ_8B_FROM_PIPELINE */
};
static const char etna_pctr_text[] =
  "HI-TOTAL_READ_BYTES8\0"
  "[HI] Data read from memory by the core, in 8-byte units, all pixel pipes (Mesa: hi-total-read-bytes)\0"
  "HI-TOTAL_WRITE_BYTES8\0"
  "[HI] Data written to memory by the core, in 8-byte units, all pixel pipes (Mesa: hi-total-write-bytes)\0"
  "HI-TOTAL_CYCLES\0"
  "[HI] Core clock cycles (the GC2000's memory controller cycle counter) (Mesa: hi-total-cycles)\0"
  "HI-IDLE_CYCLES\0"
  "[HI] Core clock cycles counted by the host interface (on the GC2000 Linux reads its total-cycles register for this) (Mesa: hi-idle-cycles)\0"
  "HI-AXI_CYCLES_READ_REQUEST_STALLED\0"
  "[HI] Cycles a read request waited for the AXI bus (Mesa: hi-axi-cycles-read-request-stalled)\0"
  "HI-AXI_CYCLES_WRITE_REQUEST_STALLED\0"
  "[HI] Cycles a write request waited for the AXI bus (Mesa: hi-axi-cycles-write-request-stalled)\0"
  "HI-AXI_CYCLES_WRITE_DATA_STALLED\0"
  "[HI] Cycles write data waited for the AXI bus (Mesa: hi-axi-cycles-write-data-stalled)\0"
  "PE-PIXEL_COUNT_KILLED_BY_COLOR_PIPE\0"
  "[PE] Pixels the colour pipe discarded (alpha test, blending, masks) (Mesa: pe-pixel-count-killed-by-color-pipe)\0"
  "PE-PIXEL_COUNT_KILLED_BY_DEPTH_PIPE\0"
  "[PE] Pixels the depth pipe discarded (depth and stencil tests) (Mesa: pe-pixel-count-killed-by-depth-pipe)\0"
  "PE-PIXEL_COUNT_DRAWN_BY_COLOR_PIPE\0"
  "[PE] Pixels written by the colour pipe (Mesa: pe-pixel-count-drawn-by-color-pipe)\0"
  "PE-PIXEL_COUNT_DRAWN_BY_DEPTH_PIPE\0"
  "[PE] Pixels written by the depth pipe (Mesa: pe-pixel-count-drawn-by-depth-pipe)\0"
  "SH-SHADER_CYCLES\0"
  "[SH] Cycles the shader cores were busy (Mesa: sh-shader-cycles)\0"
  "SH-PS_INST_COUNTER\0"
  "[SH] Pixel shader instructions run (Mesa: sh-ps-inst-counter)\0"
  "SH-RENDERED_PIXEL_COUNTER\0"
  "[SH] Pixels the pixel shader ran for (Mesa: sh-rendered-pixel-counter)\0"
  "SH-VS_INST_COUNTER\0"
  "[SH] Vertex shader instructions run (Mesa: sh-vs-inst-counter)\0"
  "SH-RENDERED_VERTICE_COUNTER\0"
  "[SH] Vertices the vertex shader ran for (Mesa: sh-rendered-vertice-counter)\0"
  "SH-VTX_BRANCH_INST_COUNTER\0"
  "[SH] Vertex shader branch instructions run (Mesa: sh-vtx-branch-inst-counter)\0"
  "SH-VTX_TEXLD_INST_COUNTER\0"
  "[SH] Vertex shader texture loads (Mesa: sh-vtx-texld-inst-counter)\0"
  "SH-PXL_BRANCH_INST_COUNTER\0"
  "[SH] Pixel shader branch instructions run (Mesa: sh-plx-branch-inst-counter)\0"
  "SH-PXL_TEXLD_INST_COUNTER\0"
  "[SH] Pixel shader texture loads (Mesa: sh-plx-texld-inst-counter)\0"
  "PA-INPUT_VTX_COUNTER\0"
  "[PA] Vertices into primitive assembly (Mesa: pa-input-vtx-counter)\0"
  "PA-INPUT_PRIM_COUNTER\0"
  "[PA] Primitives into primitive assembly (Mesa: pa-input-prim-counter)\0"
  "PA-OUTPUT_PRIM_COUNTER\0"
  "[PA] Primitives out of primitive assembly (Mesa: pa-output-prim-counter)\0"
  "PA-DEPTH_CLIPPED_COUNTER\0"
  "[PA] Primitives clipped against the near or far plane (Mesa: pa-depth-clipped-counter)\0"
  "PA-TRIVIAL_REJECTED_COUNTER\0"
  "[PA] Primitives wholly outside the view, rejected (Mesa: pa-trivial-rejected-counter)\0"
  "PA-CULLED_COUNTER\0"
  "[PA] Primitives culled (facing away) (Mesa: pa-culled-counter)\0"
  "SE-CULLED_TRIANGLE_COUNT\0"
  "[SE] Triangles the setup engine culled (Mesa: se-culled-triangle-count)\0"
  "SE-CULLED_LINES_COUNT\0"
  "[SE] Lines the setup engine culled (Mesa: se-culled-lines-count)\0"
  "RA-VALID_PIXEL_COUNT\0"
  "[RA] Pixels the rasteriser produced (Mesa: ra-valid-pixel-count)\0"
  "RA-TOTAL_QUAD_COUNT\0"
  "[RA] 2x2 quads the rasteriser produced (Mesa: ra-total-quad-count)\0"
  "RA-VALID_QUAD_COUNT_AFTER_EARLY_Z\0"
  "[RA] Quads left after the early depth test (Mesa: ra-valid-quad-count-after-early-z)\0"
  "RA-TOTAL_PRIMITIVE_COUNT\0"
  "[RA] Primitives rasterised (Mesa: ra-total-primitive-count)\0"
  "RA-PIPE_CACHE_MISS_COUNTER\0"
  "[RA] Rasteriser pipe cache misses (Mesa: ra-pipe-cache-miss-counter)\0"
  "RA-PREFETCH_CACHE_MISS_COUNTER\0"
  "[RA] Rasteriser prefetch cache misses (Mesa: ra-prefetch-cache-miss-counter)\0"
  "RA-CULLED_QUAD_COUNT\0"
  "[RA] Quads culled by the early depth test (Mesa: ra-pculled-quad-count)\0"
  "TX-TOTAL_BILINEAR_REQUESTS\0"
  "[TX] Bilinear texture requests (Mesa: tx-total-bilinear-requests)\0"
  "TX-TOTAL_TRILINEAR_REQUESTS\0"
  "[TX] Trilinear texture requests (Mesa: tx-total-trilinear-requests)\0"
  "TX-TOTAL_DISCARDED_TEXTURE_REQUESTS\0"
  "[TX] Texture requests discarded (Mesa: tx-total-discarded-texture-requests)\0"
  "TX-TOTAL_TEXTURE_REQUESTS\0"
  "[TX] Texture requests (Mesa: tx-total-texture-requests)\0"
  "TX-MEM_READ_COUNT\0"
  "[TX] Texture unit reads from memory (Mesa: tx-mem-read-count)\0"
  "TX-MEM_READ_IN_8B_COUNT\0"
  "[TX] Texture unit data read from memory, in 8-byte units (Mesa: tx-mem-read-bytes)\0"
  "TX-CACHE_MISS_COUNT\0"
  "[TX] Texture cache misses (Mesa: tx-cache-miss-count)\0"
  "TX-CACHE_HIT_TEXEL_COUNT\0"
  "[TX] Texels found in the texture cache (Mesa: tx-cache-hit-texel-count)\0"
  "TX-CACHE_MISS_TEXEL_COUNT\0"
  "[TX] Texels not found in the texture cache (Mesa: tx-cache-miss-texel-count)\0"
  "MC-TOTAL_READ_REQ_8B_FROM_PIPELINE\0"
  "[MC] Memory reads for the 3D pipeline, in 8-byte units (Mesa: mc-total-read-req-8b-from-pipeline)\0"
  "MC-TOTAL_READ_REQ_8B_FROM_IP\0"
  "[MC] Memory reads for the front end and others, in 8-byte units (Mesa: mc-total-read-req-8b-from-ip)\0"
  "MC-TOTAL_WRITE_REQ_8B_FROM_PIPELINE\0"
  "[MC] Memory writes from the 3D pipeline, in 8-byte units (Mesa: mc-total-write-req-8b-from-pipeline)\0"
  ;
