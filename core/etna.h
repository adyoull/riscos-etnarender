/* etna.h: the Vivante GC driver's core, shared by the RISC OS module and
   the host test.

   The core follows Linux's etnaviv driver (drivers/gpu/drm/etnaviv): the
   same hardware sequences (identify, reset, clock gating, MMU version 1,
   the front end's wait/link ring, events, hang recovery), the same
   request interface (etnaviv_drm.h, unchanged) and the same checks on
   what programs send (the command stream validator, relocations). What
   Linux gets from its kernel (the GPU scheduler, fences, GEM, shmem
   pages, the DMA allocator) is written here in a small fixed-size form,
   for a machine with one CPU core in use and no threads:

   - The GPU's front end (FE) reads one endless command stream: the
     driver's ring buffer, which links out to each submitted stream and
     back, and ends in a WAIT/LINK pair that the FE loops on until the
     driver replaces the WAIT with a LINK to more work (etna_buffer.c is
     Linux's etnaviv_buffer.c). So there is one queue, and jobs finish in
     the order they were submitted.
   - A fence is the job's number (from 1). It is done when the count of
     completed jobs has reached it.
   - Each job ends with an "event" load state; the GPU raises that
     event's bit in its interrupt register, and the handler marks the job
     done.
   - Buffers (BOs) are pages in one memory area that the CPU and the GPU
     see at the same offset: a BO's GPU address is &80000000 plus its
     offset in the area (MMU version 1 maps 2 GB from &80000000 with one
     flat page table). Freeing waits for the GPU (a BO is held by the
     jobs that use it).
   - Command streams are copied into the driver's own command memory,
     which the GPU reaches through its "linear window" (physical address
     minus the memory base), as Linux does on MMU version 1.
   - Work that can't be done with interrupts off (freeing memory,
     resetting a hung GPU) is done at the next call into the driver
     ("etna_service").

   Hardware access goes through the platform's etna_rd/etna_wr
   (etna_plat.h).

   SPDX-License-Identifier: GPL-2.0-only
   Copyright (C) 2014-2018 Etnaviv Project (the Linux driver this follows)
   Copyright (c) 2026 Andrew Youll */
#ifndef ETNA_H
#define ETNA_H

#include <stdint.h>
#include <stddef.h>
#include "drm/drm.h"
#include "drm/drm_riscos.h"
#include "drm/etnaviv_drm.h"

void *memset (void *d, int c, size_t n);
void *memcpy (void *d, const void *s, size_t n);

/* Linux's types and helpers, for the code and headers taken from it */
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
#define BIT(n) (1u << (n))
#define ALIGN(x, a) (((x) + ((a) - 1)) & ~((u32) (a) - 1))
#define ALIGN_DOWN(x, a) ((x) & ~((u32) (a) - 1))
#define SZ_4K 0x1000u
#define SZ_128K 0x20000u
#define SZ_256K 0x40000u
#define SZ_2M 0x200000u
#define SZ_128M 0x08000000u
#define SZ_2G 0x80000000u

#include "linux/common.xml.h"
#include "linux/state.xml.h"
#include "linux/state_hi.xml.h"
#include "linux/state_3d.xml.h"
#include "linux/state_blt.xml.h"
#include "linux/cmdstream.xml.h"

#define ETNA_PAGE 4096u

/* MMU version 1 (Linux's etnaviv_iommu.c) */
#define PT_SIZE SZ_2M
#define PT_ENTRIES (PT_SIZE / sizeof (u32))
#define GPU_MEM_START 0x80000000u

/* the command memory (Linux's etnaviv_cmdbuf.c) */
#define SUBALLOC_SIZE SZ_256K		/* Linux's command memory, and the least here */
#define SUBALLOC_MAX (8 * SZ_256K)	/* (0.17) the most: 2 MB */
#define SUBALLOC_GRANULE SZ_4K
#define SUBALLOC_MAX_GRANULES (SUBALLOC_MAX / SUBALLOC_GRANULE)

/* Sizes (fixed tables: nothing is allocated with interrupts off) */
#define ETNA_MAX_FILES 32
#define ETNA_MAX_HANDLES 4096		/* per file */
#define ETNA_MAX_BOS 4096
#define ETNA_MAX_JOBS 64
#define ETNA_NR_EVENTS 30		/* as Linux: the interrupt's low 30 bits */
#define ETNA_MAX_STREAM SZ_128K		/* as Linux's limits on a submit */
#define ETNA_TIMEOUT_CS 50		/* as Linux's 500 ms */
/* Linux lets a job whose front end keeps moving run for ever. As
   V3DRender does, a job on the GPU this long is reset whatever it is
   doing. */
#define ETNA_HARD_TIMEOUT_CS 500
#define ETNA_SPACE_TIMEOUT_CS 1000	/* as Linux's 10 s wait for command memory */

/* Linux's struct etnaviv_chip_identity */
struct etnaviv_chip_identity
{
  u32 model, revision, product_id, customer_id, eco_id;
  u32 features;
  u32 minor_features0, minor_features1, minor_features2, minor_features3;
  u32 minor_features4, minor_features5, minor_features6, minor_features7;
  u32 minor_features8, minor_features9, minor_features10, minor_features11;
  u32 stream_count, register_max, thread_count, shader_core_count;
  u32 nn_core_count, vertex_cache_size, vertex_output_buffer_size;
  u32 pixel_pipes, instruction_count, num_constants, buffer_size;
  u8 varyings_count;
};

enum etnaviv_gpu_state
{
  ETNA_GPU_STATE_UNKNOWN = 0,
  ETNA_GPU_STATE_IDENTIFIED,
  ETNA_GPU_STATE_RESET,
  ETNA_GPU_STATE_INITIALIZED,
  ETNA_GPU_STATE_RUNNING,
  ETNA_GPU_STATE_FAULT,
};

/* Linux's struct etnaviv_cmdbuf: a piece of the command memory */
struct etnaviv_cmdbuf
{
  u32 *vaddr;				/* the CPU's address */
  u32 suballoc_offset;			/* offset in the command memory */
  u32 size;				/* bytes */
  u32 user_size;			/* bytes written */
  u8 allocated;
};

#define ETNA_JOB_BOS 64
struct etna_job
{
  struct etna_job *next;
  uint32_t seq;				/* its fence */
  int8_t event;				/* -1: none (not on the GPU) */
  volatile uint8_t done;		/* set by the interrupt handler */
  uint8_t failed, guilty;
  uint8_t exec_state;
  int16_t file;
  uint32_t first_cs;			/* when it became the oldest job */
  struct etnaviv_cmdbuf cmdbuf;
  uint16_t *bos;			/* BOs held (references), nbos of them: bos_in, or claimed */
  uint16_t bos_in[ETNA_JOB_BOS];	/* (0.34) room for most jobs' (no memory claim a submit) */
  uint32_t nbos;
  uint32_t wait_2d;			/* (0.29) held until this 2D work has ended */
};

struct etna_bo
{
  uint32_t first, npages;		/* pages in the area */
  uint32_t refs;			/* handles + jobs */
  uint32_t last_seq;			/* the last job to use it */
  uint32_t last_write_seq;		/* the last job to write it */
  uint32_t flags;			/* ETNA_BO_x, as asked */
  uint8_t used;
  uint8_t cached;			/* (0.09) mapped cached for the CPU (ETNA_BO_CACHED honoured) */
  int16_t file;
  uint32_t cpu_stale_seq;		/* (0.09) last_write_seq when the CPU's copy was last made right */
  uint32_t cpu_prep_op;			/* (0.11) the last CPU_PREP's op (Linux's last_cpu_prep_op) */
  uint32_t handle;			/* (0.15) its handle in its file (0: none, a driver's own) */
  uint32_t mark;			/* (0.34) the last submit that listed it (gpu->submit_mark) */
  /* (0.15) a program's own memory (GEM_USERPTR, RISC3D_Import): the
     GPU's MMU points its addresses at pa[] (bit 0 set while RISC OS
     moves that page; 0: lost). (0.40) The addresses, pages first.., are
     from the imports' own space after the area's, which takes none of
     RISC OS's */
  uint8_t imported;
  uint8_t no_cpu_writes, no_cpu_reads;	/* promises: skip that cache work */
  uintptr_t cpu;			/* the program's address */
  uint32_t *pa;				/* a physical address a page */
};

struct etna_file
{
  int used;
  uint32_t owner;			/* the platform's: a Wimp task, say */
  uint16_t *handles;			/* handle (from 1) -> BO */
  uint32_t jobs, resets;		/* jobs finished; resets its jobs caused */
  uint32_t busy_cs;			/* GPU time of its jobs, centiseconds (an estimate) */
  uint32_t pages;			/* its buffers' pages */
  /* (0.15) memory kept and claimed ahead (V3DRender 0.49/0.51) */
  uint32_t reserve;			/* pages it said it will make buffers of (RESERVE) */
  uint32_t peak;			/* the most pages its buffers have held */
  uint8_t keep_only;			/* its RESERVE asks for nothing claimed ahead */
  uint8_t pub_on;			/* (0.15) its fences are published (FENCES asked) */
};

/* What the GPU was doing when a job was found hung, read just before
   the reset (Linux's etnaviv_core_dump keeps much more). */
struct etna_hang
{
  uint32_t seq;				/* the job (0: none yet) */
  uint32_t dma_address, dma_low, dma_high, dma_state, dma_status;
  uint32_t idle, axi, clock_control;
  uint32_t stream_va, stream_bytes;	/* the job's stream, where the GPU sees it */
  uint32_t words_at;			/* GPU address of words[0] (0: not ours) */
  uint32_t words[8];			/* the command words around dma_address */
};

/* (0.38) A hung job kept whole, for whoever wrote its commands: made by
   *EtnaRender hang on, filled by the first hang after, written to a file
   by *EtnaRender hang save. tools/hangdump.py reads it */
#define ETNA_HANG_BOS 128
struct etna_hang_save
{
  uint32_t magic;			/* "ETNH"; 0: nothing kept yet */
  uint32_t version;			/* 1 */
  uint32_t header_bytes;		/* the stream starts there */
  uint32_t saved_bytes;			/* of the stream (all of it, if there was room) */
  struct etna_hang hang;
  uint32_t model, revision;
  uint32_t nbos;			/* the job's BOs (the first ETNA_HANG_BOS) */
  struct { uint32_t va, bytes, handle, flags; } bo[ETNA_HANG_BOS];
};

/* EtnaRender_Info r8 points here: add to the end only */
struct etna_stats
{
  uint32_t jobs, irqs, irqs_empty, events;
  uint32_t timeouts, resets, requeued, reset_failures;
  uint32_t mmu_faults, bus_errors;
  uint32_t stream_refused;		/* streams the validator turned away */
  uint32_t space_waits;			/* submits that waited for room */
  uint32_t mmu_flushes, pipe_switches;
  uint32_t ring_wraps;
  uint32_t pad;
  struct etna_hang first_hang, last_hang;
  /* 0.02 */
  uint32_t polled;			/* interrupts' work found by looking, not by the interrupt */
  uint32_t polled_events;
  uint32_t busy_cs;			/* time with a job on the GPU, centiseconds (an estimate) */
  uint32_t pad2;
  /* 0.06: presents (DRM_IOCTL_RISCOS_PRESENT) */
  uint32_t presents;			/* taken (checks included) */
  uint32_t present_checks;		/* rect_count 0 */
  uint32_t present_refused;		/* answered with an error */
  uint32_t present_rects;		/* rectangles left after clipping */
  uint32_t present_gpu_rects;		/* of which the GPU copied (part of) */
  uint32_t present_cpu_pixels;		/* pixels the CPU copied (edges, other formats) */
  uint32_t present_resolves;		/* tiled sources resolved into the staging buffer */
  uint32_t present_waits;		/* presents that waited for the GPU before the CPU's part */
  uint32_t screen_maps;			/* times the screen was mapped for the GPU */
  uint32_t present_frames_gpu;		/* (0.07) presents the GPU copied (part of): RISC3D's "presents" */
  /* 0.09: cached BOs */
  uint32_t cache_preps;			/* GEM_CPU_PREPs that cleaned and invalidated a cached BO */
  uint32_t cache_finis;			/* GEM_CPU_FINIs that did */
  uint32_t cache_skips;			/* (0.11) CPU_FINIs after a read-only CPU_PREP: nothing to clean */
  uint32_t present_direct;		/* (0.12) rectangles resolved from a tiled source straight to the screen */
  /* 0.13 */
  uint32_t present_deferred;		/* presents whose ragged edges were copied when their job ended */
  uint32_t present_deferred_dropped;	/* such edges dropped (the mode changed first) */
  uint32_t present_split_direct;	/* rectangles resolved from a split source straight to the screen */
  /* 0.15 */
  uint32_t sleeps_asked;		/* OS_UpCall 6 made in a program's wait */
  uint32_t sleeps_claimed;		/* ... and claimed (another thread or task ran) */
  uint32_t nested_eintr;		/* waits ended at once: made inside the file's own UpCall */
  uint32_t bo_from_pool;		/* buffers made entirely from kept pages */
  uint32_t pages_claimed;		/* pages claimed from RISC OS */
  uint32_t pages_released;		/* ... and given back */
  uint32_t pages_ahead;			/* claimed ahead of any buffer needing them */
  uint32_t ahead_fails;			/* times RISC OS had none to give ahead */
  uint32_t reserves;			/* RESERVE requests */
  uint32_t imports;			/* GEM_USERPTR / RISC3D_Import taken */
  uint32_t page_moves;			/* times RISC OS moved pages an import used */
  uint32_t pages_moved;			/* ... pages */
  uint32_t import_waits;		/* imports closed while the GPU used them: waited */
  /* 0.16: where a program's SUBMIT's time goes, in microseconds (by
     the platform's fine clock: none of these move without one) */
  uint32_t sub_timed;			/* submits timed (the ones that were queued) */
  uint32_t sub_us_service;		/* looking at the GPU and taking a job, when there was room */
  uint32_t sub_us_room;			/* ... the same in submits that had to wait for room */
  uint32_t sub_us_lookup;		/* finding the BOs (and refusing one listed twice) */
  uint32_t sub_us_copy_in;		/* copying the stream from the program */
  uint32_t sub_us_check;		/* checking it (Linux's etnaviv_cmd_validate_one) */
  uint32_t sub_us_relocs;		/* filling in its addresses */
  uint32_t sub_us_copy_out;		/* putting it where the GPU reads it */
  uint32_t sub_us_queue;		/* fences, the BOs' marks, and starting it */
  uint32_t sub_bytes_lo, sub_bytes_hi;	/* the streams' bytes (64 bits) */
  uint32_t sub_bos;			/* BOs listed */
  uint32_t sub_relocs;			/* addresses filled in */
  /* 0.23 */
  uint32_t present_cleans;		/* presents with CLEAN_SRC that cleaned their source */
  uint32_t present_clean_ranges;	/* the ranges cleaned by address */
  uint32_t present_clean_kb;		/* and their KB */
  uint32_t present_clean_wholes;	/* the whole cache instead (at the threshold) */
  /* 0.24 */
  uint32_t waits_lost;			/* RISC3D_Waits answered -EIO: the job lost in a reset */
  uint32_t present_clean_spans;		/* rectangles cleaned as one span, not row by row */
  /* 0.25 */
  uint32_t present_in_fences;		/* presents with an in-fence */
  uint32_t present_in_fence_waits;	/* ... whose CPU part waited for it */
  uint32_t cpu_reads;			/* RISC3D_CPURead calls */
  uint32_t cpu_read_kb;			/* ... KB invalidated by range */
  uint32_t cpu_read_wholes;		/* ... the whole cache instead */
  /* 0.26: the 2D core (the GC320) */
  uint32_t g2d_jobs;			/* its work run */
  uint32_t g2d_timeouts;		/* ... that didn't finish in a second (the core reset) */
  uint32_t g2d_refused;			/* requests refused: off, Turbo Graphics, no clock... */
  uint32_t g2d_irq_seen;		/* its interrupt (42) seen asserted after its work */
  /* 0.27 */
  uint32_t g2d_presents;		/* YUV presents (RISC3D reason 9) */
  uint32_t g2d_presents_whole;		/* ... the whole frame straight onto the screen */
  uint32_t g2d_presents_pieces;		/* ... through the frame buffer, piece by piece */
  uint32_t g2d_converts;		/* (0.29) RISC3D_Convert's work queued */
  uint32_t jobs_held_2d;		/* (0.29) 3D jobs held in the queue for 2D work */
  /* (0.32) the 2D core's work timed (words 123-129): queued to started
     (waiting behind other 2D work or for a 3D fence), started to ended */
  uint32_t g2d_timed;			/* pieces of work timed */
  uint32_t g2d_wait_us, g2d_wait_max_us;	/* in the queue: total, longest */
  uint32_t g2d_run_us, g2d_run_max_us;	/* on the core: total, longest */
  uint32_t g2d_behind;			/* made while other 2D work was running */
  uint32_t g2d_held_3d;			/* made with a 3D fence not yet passed */
  uint32_t g2d_vsync_presents;		/* (0.33, word 130) YUV presents with VSYNC */
  uint32_t g2d_vsync_started;		/* (131) their screen work started at the blank */
  uint32_t g2d_vsync_none;		/* (132) ... started at once: no VSync events coming */
  uint32_t g2d_presents_direct;		/* (0.34, word 133) presents in pieces, each straight onto the screen */
  uint32_t refused_addresses;		/* (0.40, word 134) buffers and imports refused: no GPU addresses together */
  uint32_t refused_memory;		/* (135) ... RISC OS had no memory for them */
  uint32_t refused_slots;		/* (136) ... too many of them */
  uint32_t moves_lost;			/* (137) page moves RISC OS never ended: given up */
  uint32_t import_pages_most;		/* (138) the most pages imported at once */
};

/* (0.13) A present's ragged edges, copied by the CPU once its job has
   ended (in the interrupt, or wherever the driver next finds the job
   done) instead of the request waiting for it. The job's own RS copies
   put the blocks round each edge into the slot's BO (linear, the
   screen's format), so the program may draw into its frame again at
   once; each piece is then a plain copy from there to the screen. */
#define ETNA_IMPORT_SPACE 0x40000000u	/* (0.40) GPU addresses for imports: 1 GB, after the area's */
#define ETNA_SLEEP_SLOTS 32		/* (0.15) poll words a file */
#define ETNA_AHEAD_CHUNK 256u		/* (0.15) pages claimed ahead at a time: 1 MB */
#define ETNA_AHEAD_IDLE_CS 5		/* ... once no program has called for this long */
/* (0.15) the published fences' area: a header page (the last finished
   job, u32, at ETNA_PUB_DONE), then a table a file, by handle, of
   { u32 last_seq, u32 last_write_seq } */
#define ETNA_PUB_DONE 64u
#define ETNA_PUB_HEADER 4096u
#define ETNA_PUB_FILE (ETNA_MAX_HANDLES * 8u)
#define ETNA_EDGE_SLOTS 4
#define ETNA_EDGE_PIECES 96
#define ETNA_EDGE_MAX_PIXELS 65536u	/* in all a present's pieces' blocks: about 1 ms of copying, interrupts off */
struct etna_edge_piece
{
  uint32_t dst;				/* byte offset on the screen */
  uint32_t src, src_stride;		/* byte offset in the slot's BO, and its rows */
  uint32_t roff;			/* where the blocks start in the BO */
  uint16_t bytes, rows;
  uint16_t rx, ry, rw, rh;		/* the blocks copied into the BO (source pixels) */
};
struct etna_edges
{
  int bo;				/* 0: none yet */
  volatile uint8_t pending;		/* waiting for job seq */
  uint32_t seq;
  uint8_t *screen;			/* the screen's top left, a CPU address */
  uint32_t screen_stride, used, n, log2bpp;
  struct etna_edge_piece p[ETNA_EDGE_PIECES];
};

/* (0.06) The screen, as the platform finds it on each present. */
struct etna_screen
{
  uint8_t *cpu;				/* the top left pixel, a CPU address */
  uint32_t pa;				/* its physical address; 0: the GPU can't reach it */
  uint32_t stride;			/* bytes a row */
  uint32_t width, height;		/* pixels */
  uint32_t bpp;				/* bytes a pixel: 2 or 4 */
  uint8_t rgb;				/* R, G, B from the low bits up (RISC OS's TBGR); 0: B, G, R (TRGB) */
  uint8_t is565;			/* 16 bpp: 5:6:5 (else 1:5:5:5) */
  uint8_t alpha;			/* the top byte (bit) is alpha */
  uint8_t pad;
};
#define ETNA_SCREEN_IOVA 0xF0000000u	/* where the screen is mapped for the GPU (256 MB) */
#define ETNA_SCREEN_MAX_PAGES (0x10000000u / ETNA_PAGE)
#define ETNA_PRESENT_MAX_RECTS 256

/* (0.07) The performance counters (etna_pctr.c): one selection for
   everyone, 64-bit totals of the hardware's 32-bit counts. */
#define ETNA_PCTR_MAX 32
struct etna_pctr
{
  uint32_t n;				/* events selected (0: not counting) */
  uint32_t events[ETNA_PCTR_MAX];
  uint32_t last[ETNA_PCTR_MAX];		/* each counter's value at the last look */
  uint64_t total[ETNA_PCTR_MAX];	/* since the select */
  uint32_t have;			/* a bit each: last[] has been read */
  unsigned owner;			/* the task that selected, or 0 */
  uint32_t samples;			/* looks */
  uint32_t pipe_waits;			/* per-pipe counters left for an idle moment */
  uint32_t selects;
  uint8_t gating_off;			/* module clock gating turned off for them */
  uint8_t pad[3];
};

struct etna_dev
{
  /* set by the platform before etna_init */
  uint32_t *pt;				/* MMU v1's 2 MB page table, CPU address */
  uint32_t pt_pa;
  uint32_t *bad_page;			/* a page for unmapped addresses */
  uint32_t bad_page_pa;
  uint8_t *area;			/* the BO area: CPU address of page 0 */
  uint32_t area_pages;
  uint32_t *cmd;			/* the command memory (cmd_bytes) */
  uint32_t cmd_bytes;			/* (0.17) its size: SUBALLOC_SIZE to SUBALLOC_MAX, a multiple of 256 KB */
  uint32_t cmd_pa;
  uint32_t base_rate_core;		/* the core clock, Hz (0: unknown) */

  /* Linux's struct etnaviv_gpu */
  struct etnaviv_chip_identity identity;
  enum etnaviv_gpu_state state;
  struct etnaviv_cmdbuf buffer;		/* the ring */
  int exec_state;
  uint32_t idle_mask;
  uint32_t next_fence;
  volatile uint32_t completed_fence;
  uint32_t hangcheck_dma_addr, hangcheck_primid, hangcheck_fence;
  /* (0.24) the fences of jobs a reset ended without running (RISC3D_Wait
     gives -EIO for them): the last ETNA_MAX_JOBS, as many as can be
     queued at once */
  uint32_t lost_seq[ETNA_MAX_JOBS];
  uint32_t lost_next;
  unsigned freq_scale, fe_waitcycles;
  unsigned flush_seq;			/* the MMU flush the GPU has done */
  /* Linux's etnaviv_iommu_global and the one shared v1 context */
  uint32_t memory_base;
  unsigned mmu_flush_seq;		/* bumped when the page table changes */
  int mmu_restored;			/* the GPU has this context loaded */
  uint32_t cmdbuf_iova;			/* the command memory in the linear window */

  /* events */
  volatile uint32_t event_bitmap;
  struct etna_job *event[ETNA_NR_EVENTS];

  /* jobs, oldest first, on the GPU or done and not yet reaped */
  struct etna_job *head, *tail;
  struct etna_job jobs[ETNA_MAX_JOBS];
  struct etna_job *free_jobs;
  uint32_t submit_mark;			/* (0.34) a number for each submit, for its BOs' marks */
  uint32_t kernel_wait_2d;		/* (0.29) a present's 2D in-fence, for its jobs (etna_submit_kernel) */
  volatile int fault;			/* the handler saw an MMU exception */
  uint32_t watch_seq, watch_cs, watch_first_cs;	/* the hang watch */
  int no_poll;				/* don't look at the interrupt register in the service routine */
  int hang_next;			/* (0.05) file + 1 whose next job is made to loop: the kit's hang test */
  uint32_t busy_last_cs;		/* when the service routine last looked */
  int busy_file;			/* whose job was on the GPU then (-1: none; -2: no look yet) */
  int reset_asked;

  /* command memory */
  uint32_t granule_map[SUBALLOC_MAX_GRANULES / 32];
  uint32_t *scratch;			/* a submit's stream while it is checked */

  /* buffers */
  struct etna_bo bos[ETNA_MAX_BOS];	/* [0] unused */
  uint32_t *page_map;			/* a bit per page: in use */
  uint32_t *import_map;			/* (0.40) the same for the imports' addresses, after the area's */
  uint32_t import_space;		/* pages of them */
  uint32_t import_pages;		/* in use */
  uint32_t pages_used;
  struct etna_file files[ETNA_MAX_FILES];
  struct etna_stats stats;
  struct etna_hang_save *hang_save;	/* (0.38) room for a hung job (0: not asked for) */
  uint32_t hang_save_room;		/* bytes of stream it has room for */

  /* (0.26) the 2D core (etna_2d.c) */
  struct etna2d
  {
    int enabled;			/* *EtnaRender 2d on, or RISC3D's setting (off by default) */
    int state;				/* DRM_RISCOS_2D_OUT_STATE's values; -1 not looked at yet */
    uint32_t model, revision, date, time, features, minor[4];
    uint32_t clock;			/* 1 found on, 2 turned on by EtnaRender */
    int temp_bo;			/* a scaled blit's (or a clipped present's) middle step */
    uint32_t temp_bytes;
    uint32_t last_us, last_ack, last_irq, last_idle;
    /* (0.27) its queue: work numbered from the GPU-wide fence sequence,
       run in order, one at a time */
    struct g2d_job
    {
      uint8_t state;			/* 0 free, 1 waiting, 2 running, 3 done (to retire) */
      uint8_t lost;			/* ended by a reset, not run */
      uint32_t seq, in_fence;
      struct etnaviv_cmdbuf cmd;	/* its stream */
      uint32_t words;
      int bo[4];			/* held until it ends */
      uint32_t t0, cs0, irqs0;
      uint32_t tq;			/* (0.32) ticks when it was made */
      uint8_t at_vsync;			/* (0.33) started at the display's blank */
      uint8_t screen;			/* (0.34) it writes the screen */
      uint8_t skip;			/* (0.34) the screen it was for has gone: ended when its turn comes */
      uint32_t after;			/* (0.34) 2D work it needs: lost if that's lost */
      uint32_t us, ack, irqs;		/* how it went */
    } jobs[8];
    uint32_t head, count;		/* the oldest, how many */
    int running;			/* its index, or -1 */
    uint32_t done_seq[64], done_next;	/* the last 2D numbers ended (for etna_fence_done) */
    uint32_t irqs;			/* its interrupts taken */
    int irq_claimed;
    int hw_up;
    uint32_t dep;			/* (0.29) the 3D job the work being made waits for (its buffers') */
    /* (0.33) presents timed to the blank */
    int vsync_now;			/* in the VSync event */
    int vsync_claimed;			/* EventV claimed, event 4 on */
    uint32_t vsyncs, last_vsync_cs;	/* events seen; when the last came */				/* (0.27) brought up and reset once: its registers safe to touch */
  } g2d;
  uint32_t last_3d_seq;			/* (0.27) the 3D core's last job's number */

  /* (0.06) presents (the screen comes from plat_present_screen) */
  uint32_t screen_mapped_pa;		/* the pages mapped at ETNA_SCREEN_IOVA (0: none) */
  uint32_t screen_mapped_pages;
  int staging_bo;			/* a tiled source's frame, untiled (0: none) */
  uint32_t last_present_seq;		/* the last present's job */
  uint32_t present_debug;		/* (0.07) EtnaRender_Debug 4: PRESENT_DBG_* */
  int debug_bo;				/* (0.07) PRESENT_DBG_TO_BO's stand-in screen */
  struct etna_edges edges[ETNA_EDGE_SLOTS];	/* (0.13) */

  /* (0.15) Waits that let other threads run (V3DRender 0.52-0.58): a
     program's wait makes OS_UpCall 6 with a poll word of its own (one
     of the file's ETNA_SLEEP_SLOTS), marked; a marked word is set when
     any job finishes, when its wait's deadline passes, and when the
     file closes. */
  int sleep_on;				/* a claimed UpCall ends the request with EINTR */
  int sleepers;				/* words marked, all files */
  uint32_t sleep_mask[ETNA_MAX_FILES];
  uint8_t sleep_next[ETNA_MAX_FILES], in_upcall[ETNA_MAX_FILES];
  uint32_t sleep_deadline[ETNA_MAX_FILES][ETNA_SLEEP_SLOTS];	/* cs; 0: none */
  volatile uint32_t poll[ETNA_MAX_FILES][ETNA_SLEEP_SLOTS];

  /* (0.15) The page pool (V3DRender 0.25-0.51): a freed BO's pages stay
     claimed from RISC OS and mapped where they are, and a new BO goes
     where kept pages of its kind are. A bit per page: claimed, and
     mapped cached. pool_pages are claimed and not in use. */
  uint32_t *page_backed, *page_backed_cached;
  uint32_t pool_pages;
  uint32_t pool_max;			/* kept between programs (the "keep" setting) */
  uint32_t pool_reserve;		/* claimed ahead once a program has used the GPU ("ahead") */
  uint32_t keep_cap;			/* most kept for programs' peaks (0: none; the module sets a quarter of the area) */
  int program_seen;
  uint32_t last_call_cs;		/* when a program last called */
  uint32_t ahead_retry_cs;		/* not before then, after RISC OS had none */

  /* (0.15) Published fences (V3DRender 0.59's DRM_IOCTL_RISCOS_FENCES):
     an area every task may read, the GPU's last finished job at
     ETNA_PUB_DONE and, for each file that asked, its BOs' last jobs by
     handle. 0: not made yet. */
  volatile uint8_t *pub;
  int no_upcalls;			/* (0.18) *EtnaRender upcalls off: waits poll, no OS_UpCall 6, no OS_SetCallBack */

  /* (0.15) RISC OS is moving pages an import uses (Service_PagesUnsafe):
     no job starts until they have moved and the GPU's MMU follows */
  int hold;

  /* (0.08) the performance counters */
  struct etna_pctr pctr;
};

/* (0.07) EtnaRender_Debug 4's flags: ways of doing a present, for
   finding out on the hardware what the RS will and won't do */
#define PRESENT_DBG_TO_BO	1u	/* the RS writes a BO, the CPU copies it to the screen */
#define PRESENT_DBG_LINEAR	2u	/* the screen through the linear window, not the MMU */
#define PRESENT_DBG_ONE_PIPE	4u	/* no dual-pipe split of the window */
#define PRESENT_DBG_NO_PIPE1	8u	/* pipe 1's addresses not loaded (Mesa's way) */
#define PRESENT_DBG_NO_LEAD	16u	/* no flush, stall and TS_MEM_CONFIG first */
#define PRESENT_DBG_NO_TAIL	32u	/* no FE<-PE stall at the end */
#define PRESENT_DBG_STAGING	64u	/* (0.12) tiled 4 x 4 (0.13: and split) through the staging buffer, as 0.06-0.11 */
#define PRESENT_DBG_SYNC	128u	/* (0.13) the ragged edges copied before the request returns, as 0.06-0.12 */

/* Errors are Linux's errno values, negated. */
#define ETNA_ENOENT 2
#define ETNA_EINTR 4
#define ETNA_EIO 5
#define ETNA_ENXIO 6
#define ETNA_ENOMEM 12
#define ETNA_EFAULT 14
#define ETNA_EBUSY 16
#define ETNA_ENODEV 19		/* (0.26) the 2D core isn't to be had */
#define ETNA_EINVAL 22
#define ETNA_ENOTTY 25
#define ETNA_ENOSPC 28
#define ETNA_EOPNOTSUPP 95
#define ETNA_ETIMEDOUT 110

/* registers: Linux's gpu_read/gpu_write and the power variants */
u32 gpu_read (struct etna_dev *gpu, u32 reg);
void gpu_write (struct etna_dev *gpu, u32 reg, u32 data);
u32 gpu_read_power (struct etna_dev *gpu, u32 reg);
void gpu_write_power (struct etna_dev *gpu, u32 reg, u32 data);
void gpu_write_power_sync (struct etna_dev *gpu, u32 reg, u32 data);

/* etna_hw.c (Linux's etnaviv_gpu.c and etnaviv_sched.c's timeout) */
int etnaviv_gpu_init (struct etna_dev *gpu);	/* identify, reset, set up */
int etnaviv_gpu_get_param (struct etna_dev *gpu, u32 param, u64 *value);
int etnaviv_hw_reset (struct etna_dev *gpu);
void etnaviv_gpu_hw_init (struct etna_dev *gpu);
void etnaviv_gpu_set_freq_scale (struct etna_dev *gpu, unsigned scale);	/* (0.22) 0 full .. 3 an eighth */
void etnaviv_gpu_start_fe (struct etna_dev *gpu, u32 address, u16 prefetch);
void etnaviv_gpu_start_fe_idleloop (struct etna_dev *gpu);
int etna_probe (struct etna_dev *gpu);		/* what the core is, without starting it: 0 or -ENXIO */
int etna_irq (struct etna_dev *gpu);		/* the interrupt: 1 if it was ours */
int etna_poll (struct etna_dev *gpu);		/* the same work without the interrupt; interrupts off */
int etna_job_progressing (struct etna_dev *gpu, struct etna_job *job);
void etna_record_hang (struct etna_dev *gpu, struct etna_job *job);
void etnaviv_gpu_recover_hang (struct etna_dev *gpu);	/* interrupts off */
void etna_hw_stop (struct etna_dev *gpu);	/* the FE ended, interrupts masked */

/* etna_mmu.c (Linux's etnaviv_iommu.c and etnaviv_mmu.c, version 1) */
int etnaviv_iommu_global_init (struct etna_dev *gpu);
void etnaviv_iommuv1_restore (struct etna_dev *gpu);
void etnaviv_iommuv1_map (struct etna_dev *gpu, u32 iova, u32 paddr);
void etnaviv_iommuv1_unmap (struct etna_dev *gpu, u32 iova);
u32 etnaviv_cmdbuf_get_va (struct etna_dev *gpu, struct etnaviv_cmdbuf *buf);
u32 etnaviv_cmdbuf_get_pa (struct etna_dev *gpu, struct etnaviv_cmdbuf *buf);
int etnaviv_cmdbuf_init (struct etna_dev *gpu, struct etnaviv_cmdbuf *cmdbuf, u32 size);
void etnaviv_cmdbuf_free (struct etna_dev *gpu, struct etnaviv_cmdbuf *cmdbuf);

/* etna_buffer.c (Linux's etnaviv_buffer.c) */
u16 etnaviv_buffer_init (struct etna_dev *gpu);
void etnaviv_buffer_end (struct etna_dev *gpu);
void etnaviv_buffer_queue (struct etna_dev *gpu, u32 exec_state,
			   unsigned int event, struct etnaviv_cmdbuf *cmdbuf);

/* etna_cmd.c (Linux's etnaviv_cmd_parser.c) */
void etnaviv_validate_init (void);
int etnaviv_cmd_validate_one (struct etna_dev *gpu, u32 *stream, unsigned int size,
			      struct drm_etnaviv_gem_submit_reloc *relocs,
			      unsigned int reloc_size);

/* etna_gem.c: buffers and files */
int etna_bo_init (struct etna_dev *gpu);
void etna_bo_fini (struct etna_dev *gpu);
int etna_bo_create (struct etna_dev *gpu, uint32_t bytes, uint32_t flags, int *bo_out);
void etna_bo_get (struct etna_dev *gpu, int bo);
void etna_bo_put (struct etna_dev *gpu, int bo);	/* not with interrupts off */
/* (0.15) the page pool and memory claimed ahead */
void etna_pool_trim (struct etna_dev *gpu, uint32_t keep);	/* kept pages down to keep */
uint32_t etna_pool_keep (struct etna_dev *gpu);		/* pages to keep when BOs are freed */
uint32_t etna_ahead_target (struct etna_dev *gpu);	/* pages wanted claimed ahead */
int etna_pool_ahead_due (struct etna_dev *gpu);		/* safe with interrupts off */
void etna_pool_ahead (struct etna_dev *gpu);		/* a chunk claimed ahead */
/* RESERVE: bytes the file will make buffers of; flags 1 now, 2 keep
   only. -> *ready_kb, the KB claimed ahead now. 0 or -errno */
int etna_reserve (struct etna_dev *gpu, int f, uint64_t bytes, uint32_t flags, uint32_t *ready_kb);
#define ETNA_RESERVE_NOW 1u
#define ETNA_RESERVE_KEEP_ONLY 2u
/* (0.15) a program's own memory as a BO: cpu and bytes page-aligned;
   flags: ETNA_IMPORT_*. 0 or -errno */
int etna_bo_import (struct etna_dev *gpu, uintptr_t cpu, uint32_t bytes, uint32_t flags, int *bo_out);
#define ETNA_IMPORT_UNCACHED 1u		/* the CPU doesn't cache it: no cache work */
#define ETNA_IMPORT_NO_CPU_WRITES 2u	/* the CPU never writes it while imported */
#define ETNA_IMPORT_NO_CPU_READS 4u	/* the CPU never reads it while imported */
/* (0.15) RISC OS moving physical pages (Service_PagesUnsafe/Safe): 1 if
   an import uses one (jobs then held, and the running ones finished);
   moved: imports' pages at old[i] are at new_[i] now; safe: jobs go on */
/* (0.15) RISC3D_Import (driver reason 11): -> *handle, *iova */
int etna_import_r3d (struct etna_dev *gpu, int f, uintptr_t cpu, uint32_t bytes, uint32_t flags,
		     uint32_t *handle, uint32_t *iova);
int etna_pages_unsafe (struct etna_dev *gpu, const uint32_t *pa, uint32_t n);
void etna_pages_moved (struct etna_dev *gpu, const uint32_t *old, const uint32_t *new_, uint32_t n);
void etna_pages_safe (struct etna_dev *gpu);
void etna_pages_lost (struct etna_dev *gpu);	/* (0.40) Safe isn't coming */
void etna_import_idle (struct etna_dev *gpu, int bo);
uint32_t etna_bo_iova (struct etna_dev *gpu, int bo);
void *etna_bo_cpu (struct etna_dev *gpu, int bo);
int etna_open (struct etna_dev *gpu, uint32_t owner);	/* file (from 0) or -errno */
void etna_close (struct etna_dev *gpu, int file);
int etna_file_valid (struct etna_dev *gpu, int file);
int etna_lookup_bo (struct etna_dev *gpu, int file, uint32_t handle);

/* etna_submit.c: jobs, fences, the service routine */
int etna_fence_done (struct etna_dev *gpu, uint32_t seq);
int etna_fence_lost (struct etna_dev *gpu, uint32_t seq);	/* (0.24) its job ended by a reset, not run */
int etna_submit (struct etna_dev *gpu, int file, struct drm_etnaviv_gem_submit *args);
void etna_service (struct etna_dev *gpu);	/* interrupts on, not in an interrupt */
/* timeout: absolute (see drm.h), or 0 for "don't wait" (-EBUSY) */
int etna_wait_fence (struct etna_dev *gpu, uint32_t seq,
		     const struct drm_etnaviv_timespec *timeout);
/* (0.15) the same, for a wait a program asked for on its file: makes
   OS_UpCall 6 (plat_sleep) so its other threads or tasks may run, and
   may then end with -ETNA_EINTR, to be asked again */
int etna_wait_fence_file (struct etna_dev *gpu, int file, uint32_t seq,
			  const struct drm_etnaviv_timespec *timeout);
void etna_sleep_wake (struct etna_dev *gpu, int file);	/* interrupts off; -1: every file */
void etna_sleep_deadlines (struct etna_dev *gpu);	/* from the ticker: waits whose time is up */
/* (0.15) published fences: the last finished job (interrupts off), and
   a BO's entry (its last jobs, or 0s once it has no handle) */
void etna_pub_done (struct etna_dev *gpu);
void etna_pub_bo (struct etna_dev *gpu, int bo);
int etna_idle (struct etna_dev *gpu);		/* no job on the GPU */
/* (0.06) a stream the driver built, as a job of the file's, after its
   earlier ones. bos: the BOs it uses (each held until it ends; writes:
   a bit each, those it writes). -> *seq, its fence. */
int etna_submit_kernel (struct etna_dev *gpu, int file, const u32 *stream, u32 words,
			const int *bos, u32 nbos, u32 writes, uint32_t *seq);
void etna_pump (struct etna_dev *gpu);		/* interrupts off */
void etna_cancel_all (struct etna_dev *gpu);	/* every job ended, the GPU reset */

/* etna_present.c (0.06): a frame copied to the screen. etna_present is
   the driver's own, described without any request's structure, so that
   RISC3D can pass its own GPU-agnostic call to it later (no reason
   number for that yet); today DRM_IOCTL_RISCOS_PRESENT, V3DRender's
   'R' 4, calls it through etna_present_ioctl. */
#define ETNA_LAYOUT_TILED_4X4 1u		/* 4x4-pixel tiles in rows (Mesa's ETNA_LAYOUT_BIT_TILE) */
#define ETNA_LAYOUT_SUPERTILED_64X64 2u	/* 64x64 supertiles (..._BIT_SUPER) */
#define ETNA_LAYOUT_MULTI_PIPE 4u	/* split between two pixel pipes (..._BIT_MULTI) */
struct etna_present_src
{
  uint32_t handle;			/* the file's BO; 0: a check of the screen only */
  uint32_t format;			/* DRM_FORMAT_* (drm_riscos.h) */
  uint32_t width, height;		/* pixels */
  uint32_t stride;			/* bytes a row of pixels (tiled: Mesa's level stride) */
  uint32_t layout;			/* ETNA_LAYOUT_*, 0: raster */
  uint32_t padded_height;		/* tiled: Mesa's padded height; raster: 0 */
  uint32_t in_fence;			/* (0.25) the copy after this fence (any file); 0: none */
};
struct etna_present_rect { int32_t dst_x, dst_y, width, height, src_x, src_y; };
/* rects: n of them (0: only a check that a present would be taken), in
   screen pixels, clipped to the screen and the source. -> *fence: the
   GPU's part's etnaviv fence, 0 if none. (0.13) The CPU's part, if
   any, is done on return, or (when the GPU can stage it) by the time
   the fence has passed. 0 or -errno. */
int etna_present (struct etna_dev *gpu, int file, const struct etna_present_src *src,
		  const struct etna_present_rect *rects, uint32_t n, uint32_t *fence);
/* (0.13) the ragged edges of presents whose jobs have ended, copied (any
   context: interrupts are turned off inside); and all of them dropped,
   copied by nobody (a mode change; the module going) */
void etna_present_edges (struct etna_dev *gpu);
void etna_present_edges_drop (struct etna_dev *gpu);
int etna_present_ioctl (struct etna_dev *gpu, int file, struct drm_riscos_present *p);
/* (0.06) RISC3D's proposed present (driver reason 9: include/risc3d/
   r3d_present.h): the block's first size bytes (4 to 64) at p. Writes
   the fence (offset 60) if size covers it; -> *fence too. */
struct r3d_present;
int etna_present_r3d (struct etna_dev *gpu, int file, struct r3d_present *p, uint32_t *fence);
void etna_present_fini (struct etna_dev *gpu);
/* (0.25, RISC3D 0.18's RISC3D_CPURead) the CPU is about to read bytes
   the GPU wrote, at p in the caller's context: cleaned and invalidated
   from the caches, by the cost plan (a range or the whole cache) */
int etna_cpu_read (struct etna_dev *gpu, const void *p, uint32_t bytes);

/* etna_2d.c (0.26): the 2D core, for work EtnaRender writes itself */
struct drm_riscos_etna_2d;
int etna_2d_ioctl (struct etna_dev *gpu, int f, struct drm_riscos_etna_2d *a, uint32_t size);
void etna_2d_fini (struct etna_dev *gpu);	/* the core left idle, its clock as found */
/* (0.27) its interrupt (interrupts off); the service routine's look
   (retires ended work, ends work that hung); a 3D job's end (work held
   for its in-fence may go); a fence's state: 1 a 2D number ended, 0 a
   2D number not ended, -1 not a 2D number it knows */
void etna_2d_irq (struct etna_dev *gpu);
void etna_2d_service (struct etna_dev *gpu);
void etna_2d_kick (struct etna_dev *gpu);	/* interrupts off */
int etna_2d_fence_state (struct etna_dev *gpu, uint32_t seq);
uint32_t etna_2d_bo_pending (struct etna_dev *gpu, int bo);	/* (0.40) its newest 2D work not ended; 0: none */
uint32_t etna_2d_oldest_pending (struct etna_dev *gpu);	/* 0: none */
/* (0.27) RISC3D's YUV present (reason 9, a YU12 or NV12 source): the
   GC320 converts and scales onto the screen, async; *fence its number */
struct r3d_present;
int etna_2d_present_r3d (struct etna_dev *gpu, int f, const struct r3d_present *b, uint32_t size,
			 uint32_t *fence);
struct r3d_convert;
void etna_2d_crop_mode (int mode);
void etna_2d_scale_exp (int mode);
void etna_2d_vsync (struct etna_dev *gpu);	/* (0.33) the VSync event */	/* (0.31) kit 32's */	/* (0.30) the kit's: how a convert's part is given to the VR */
int etna_2d_poll (struct etna_dev *gpu);	/* (0.34) a look at the running work: 1 still running (interrupts off) */
void etna_2d_tick (struct etna_dev *gpu);	/* (0.34) from the 5 cs ticker, interrupts off */
void etna_2d_mode_change (struct etna_dev *gpu);	/* (0.34) the screen is about to go */
void etna_2d_quiet (struct etna_dev *gpu);	/* (0.34) its interrupt off, for a reset of the machine */
int etna_2d_convert_r3d (struct etna_dev *gpu, int f, struct r3d_convert *c, uint32_t *fence);	/* (0.29) reason 16 */
int etna_2d_available (struct etna_dev *gpu);	/* the 2D core can be used now: 1 */
/* etna_present.c: the screen as a 2D destination (its GPU address, mapped) */
int etna_screen_target (struct etna_dev *gpu, struct etna_screen *scr, uint32_t *iova);

/* etna_pctr.c (0.07): the performance counters. Each takes interrupts
   off itself. */
uint32_t etna_pctr_count (void);	/* how many events there are */
const char *etna_pctr_name (uint32_t event, const char **description);	/* 0 past the last */
int etna_pctr_select (struct etna_dev *gpu, const uint32_t *events, uint32_t n, unsigned owner);
void etna_pctr_sample (struct etna_dev *gpu);	/* the totals brought up to date */
void etna_pctr_program (struct etna_dev *gpu);	/* after a reset or a power-up */

/* etna_ioctl.c */
int etna_ioctl (struct etna_dev *gpu, int file, uint32_t request, void *arg);
int etna_init (struct etna_dev *gpu);
void etna_fini (struct etna_dev *gpu);

#include "etna_plat.h"

#endif
