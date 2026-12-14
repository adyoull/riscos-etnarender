/* module.c: EtnaRender, the RISC OS module.

   SWIs (chunk &C3D80, PROVISIONAL):
     EtnaRender_Info  -> r0 = version * 100, r1 = the core's model (&2000
			 for a GC2000), r2 = its revision, r3 = its clock
			 (Hz, as the i.MX6's clock registers give it),
			 r4 = buffer memory (bytes), r5 = of which in use,
			 r6 = files open, r7 -> the DRM driver's name
			 ("etnaviv"), r8 -> the statistics (struct
			 etna_stats in core/etna.h: words, read only)
     EtnaRender_Open  r0 = flags (0) -> r0 = file (from 1)
     EtnaRender_Close r0 = file
     EtnaRender_Ioctl r0 = file, r1 = request, r2 -> its structure
			 -> r0 = 0, or a Linux errno negated (no error is
			 raised for those: libdrm gives them to Mesa).
			 (0.06) Also V3DRender's DRM_IOCTL_RISCOS_PRESENT
			 ('R' 4): a frame copied to the screen by the GPU
			 (docs/INTERFACE.md)
     EtnaRender_Reset every job ended and the GPU reset; r0 bit 0:
			 every file closed too
     EtnaRender_Debug r0 = 0: r1 = a GPU address -> r0 = its page table
			 entry (the bad page's address if unmapped);
			 r0 = 1: -> r0 = the linear window's base, r1 =
			 the command memory's GPU address, r2 = the page
			 table's physical address, r3 = the bad page's

   A file is what Linux calls an open DRM file: its own BO handles.
   Files are closed when the Wimp task that opened them ends, and
   RISC3D's contexts on this driver are files too.

   RISC3D: the module registers (RISC3D_Register, &5AF81, found by its
   name) as a driver of the "DRM device" kind (r4 bit 0) that describes
   its hardware (bit 3, reason 4) and gives statistics (bit 5, reason 6:
   RISC3D's r3d_stats.h): a context is a file here, and the
   program's Mesa (its etnaviv driver, through libdrm) sends the work
   straight to EtnaRender_Ioctl, without RISC3D's command stream.
   Programs reach this module only through RISC3D.

   The module refuses to start anywhere but on an i.MX6, without
   touching hardware that might not be there: RISC3D's one package
   carries every GPU driver, and loads the first that starts.

   Load options (words in any order, case ignored):
     Size <MB>   the buffer area (else EtnaRender$Size, else 256)
     IRQ <n>     the GPU's interrupt device number (else EtnaRender$IRQ,
		 else 41)
     NoWFI       wait for the GPU without the CPU's wait-for-interrupt
     NoCached    (0.09) map ETNA_BO_CACHED buffers write-combined, as WC
     NoIRQ       don't claim the GPU's interrupt: its finished work is
		 found by looking (as it is anyway, should the interrupt
		 not arrive)
     KeepClocks  leave the GPU's clock sources as found, not as Linux
		 sets them
     Force       start even if the machine's name isn't one known for an
		 i.MX6 (the processor and the i.MX6's own identity
		 register are still checked)

   SPDX-License-Identifier: GPL-2.0-only
   Copyright (c) 2026 Andrew Youll */
#include "cmodule.h"
#include "etna.h"
#include "plat_imx6.h"
#include "risc3d/r3d_stats.h"
#include "risc3d/r3d_present.h"
#include "imx6_sensors.h"

#define VERSION 14		/* 0.14 */
#define SWI_BASE 0xC3D80
#define OS_Find			0x0D
#define OS_Args			0x09
#define OS_GBPB			0x0C
#define OS_SetVarVal		0x24
#define OS_ClaimDeviceVector	0x4B
#define OS_ReleaseDeviceVector	0x4C
#define Wimp_ReadSysInfo	0x400F2
#define RISC3D_Register		0x5AF81		/* allocated 18 Nov 2026 */
#define OS_SWINumberFromString	0x39
#define TaskManager_TaskNameFromHandle 0x42680
#define R3D_FLAGS (1u | 1u << 3 | 1u << 5 | 1u << 6 | R3D_FLAG_PRESENT)	/* a DRM device; hardware; statistics; (0.07) counters; (0.06) present */
#define OS_CallEvery		0x3C
#define OS_RemoveTickerEvent	0x3D
/* The 3D core's interrupt is SPI 9 (Linux's imx6qdl.dtsi), which is GIC
   interrupt 41. RISC OS's device number for it on the i.MX6 HAL is
   taken to be the GIC's number: NOT CONFIRMED on hardware, so it can be
   set (the IRQ option, EtnaRender$IRQ). */
#define IRQ_DEVICE_DEFAULT 41
#define HAL_IRQEnable 1
#define HAL_IRQDisable 2
#define HAL_IRQClear 3

void irq_entry (void);
void ticker_entry (void);
void driver_entry (void);
void call_hal (unsigned arg, void *routine, unsigned sb);

static struct etna_dev *dev;
static void *private_word;
static void *hal_irqclear;
static unsigned hal_sb;
static unsigned irq_device = IRQ_DEVICE_DEFAULT;
static int vector_claimed, registered, was_off, forced, no_irq, irq_absent;
/* (0.04) inited: the GPU is set up, with its memory and its interrupt
   (gpu_up: at a program's first use, or at load with Early). Before
   that the module has only looked at the machine, turned the GPU's
   power and clock on and read what the core is. */
static int inited, early, no_risc3d, polling;
static oserror *up_failed;		/* the GPU wouldn't start: not tried again */
static char log_path[128];
static uint32_t logged_once;
static int failure_logged;
static int ticking;			/* (0.07) the counters' ticker is on */

ERROR_BLOCK (err_swi, 0x1E6, "SWI value out of range for module EtnaRender");
ERROR_BLOCK (err_file, 0x81D380, "Not an EtnaRender file");
ERROR_BLOCK (err_notimx6, 0x81D381, "EtnaRender needs an i.MX6 computer (ARMX6, Wandboard)");
ERROR_BLOCK (err_nogpu, 0x81D382, "The GPU didn't answer as a Vivante GC core, or wouldn't reset");
ERROR_BLOCK (err_mmu2, 0x81D383, "This GPU core has the newer MMU (version 2), which EtnaRender doesn't support yet");
ERROR_BLOCK (err_files, 0x81D384, "Too many EtnaRender files are open");
ERROR_BLOCK (err_mem, 0x81D385, "Not enough memory for EtnaRender");
ERROR_BLOCK (err_sync, 0x81D386, "EtnaRender takes its work through EtnaRender_Ioctl, not RISC3D_Sync");
/* (0.07) the performance counters */
ERROR_BLOCK (err_event, 0x81D38C, "There is no such EtnaRender counter event");
ERROR_BLOCK (err_select, 0x81D38D, "EtnaRender counts up to 32 events, chosen from those *EtnaRender counters list shows");
ERROR_BLOCK (err_reason, 0x81D38E, "RISC3D asked EtnaRender's counters for something it doesn't know");
ERROR_BLOCK (err_syntax, 0x81D38F, "Syntax: *EtnaRender [counters [list | off | <event> ...] | cache [<KB>]]");

static unsigned
this_task (void)
{
  regs r = {{ 5 }};
  return swix_regs (Wimp_ReadSysInfo, &r) ? 0 : r.r[0];
}

static oserror *
hal (unsigned entry)
{
  regs r = {{ irq_device, 0, 0, 0, 0, 0, 0, 0, 0, entry }};
  return swix_regs (OS_Hardware, &r);
}

/* the interrupt (from irq_entry, in SVC mode, interrupts off) */
void
irq_c (void)
{
  if (dev && inited)
    etna_irq (dev);
  if (hal_irqclear)
    call_hal (irq_device, hal_irqclear, hal_sb);
}

/* Is the interrupt arriving? The service routine also looks at the
   GPU's interrupt register (etna_poll), so work gets done either way;
   but four pieces of it found by looking, with no interrupt ever, says
   the interrupt isn't coming (a wrong device number, most likely: it
   is unconfirmed). From then on waits don't sleep for an interrupt
   that won't wake them: they go round looking. */
static void log_text (const char *text);

static void
irq_watch (void)
{
  if (irq_absent || polling || dev->stats.irqs || dev->stats.polled < 4)
    return;
  irq_absent = 1;
  imx6_no_wfi = 1;
  plat_log (dev, "the GPU's interrupt isn't arriving: polling instead; device", irq_device);
  log_text ("the GPU's interrupt isn't arriving: its work is found by looking");
}

/* ---- RISC3D ---- */

/* RISC3D's SWI by its name, as V3DRender finds it; its allocated number
   if the name isn't known (then RISC3D isn't loaded, and the call says
   so). */
static unsigned
risc3d_register (void)
{
  regs r = {{ 0, (unsigned) "RISC3D_Register" }};
  if (swix_regs (OS_SWINumberFromString, &r))
    return RISC3D_Register;
  return r.r[0] & ~0x20000u;
}

/* text into a buffer that may be too small: need counts what it takes */
struct text { char *at; unsigned room, need; };

static void
t_str (struct text *t, const char *s)
{
  for (; *s; s++, t->need++)
    if (t->need + 1 < t->room)
      t->at[t->need] = *s;
}

static void
t_num (struct text *t, uint32_t v, int hex)
{
  char d[12];
  int n = 0;
  do
    {
      uint32_t digit = hex ? v & 15 : v % 10;
      d[n++] = (char) (digit < 10 ? '0' + digit : 'A' + digit - 10);
      v = hex ? v >> 4 : v / 10;
    }
  while (v);
  char s[2] = { 0, 0 };
  while (n)
    {
      s[0] = d[--n];
      t_str (t, s);
    }
}

/* RISC3D's reason 4: what the hardware is, as lines of label, tab,
   value. r1 -> buffer, r2 = its size -> r2 = the size it takes. */
static void
hardware_text (regs *r)
{
  struct text t = { (char *) r->r[1], r->r[2], 0 };
  uint32_t core = dev->base_rate_core / 1000000, shader = imx6_shader_rate () / 1000000;
  t_str (&t, "GPU\tVivante GC");
  t_num (&t, dev->identity.model, 1);
  t_str (&t, ", revision ");
  t_num (&t, dev->identity.revision, 1);
  t_str (&t, "\nClock\t");
  t_num (&t, core, 0);
  t_str (&t, " MHz");
  if (imx6_has_shader_clock (imx6_digprog ()))
    {
      t_str (&t, " core, ");
      t_num (&t, shader, 0);
      t_str (&t, " MHz shaders");
    }
  t_str (&t, "\nGPU memory\t");
  if (inited)
    {
      t_num (&t, dev->pages_used * 4, 0);
      t_str (&t, " KB in use of ");
      t_num (&t, dev->area_pages * 4, 0);
      t_str (&t, " KB");
    }
  else
    {
      t_str (&t, "none yet: taken when a program first uses the GPU (up to ");
      t_num (&t, imx6_area_mb, 0);
      t_str (&t, " MB)");
    }
  t_str (&t, "\nInterrupt\t");
  if (no_irq)
    t_str (&t, "not used (NoIRQ)");
  else if (polling)
    t_str (&t, "couldn't be claimed (polled)");
  else
    {
      t_str (&t, "device ");
      t_num (&t, irq_device, 0);
      if (irq_absent)
	t_str (&t, ", not arriving (polled)");
    }
  t_str (&t, "\n");
  if (t.room)
    t.at[t.need < t.room ? t.need : t.room - 1] = 0;
  r->r[2] = t.need + 1;
}

/* RISC3D's reason 6: struct r3d_stats into r1 (zeroed by RISC3D, r2
   bytes) -> r2 = the size all of it takes. Nothing here waits or
   claims memory. One engine: the core takes one stream at a time.
   Times are the service routine's estimate, to the centisecond. */
static void
statistics (regs *r)
{
  struct r3d_stats *s = (struct r3d_stats *) r->r[1];
  unsigned room = r->r[2], n = 0;
  for (int f = 0; f < ETNA_MAX_FILES; f++)
    n += dev->files[f].used;
  r->r[2] = sizeof *s + n * sizeof (struct r3d_client);
  if (room < sizeof *s)
    return;
  s->version = R3D_STATS_VERSION;
  s->flags = R3D_STATS_MEMORY | R3D_STATS_CLOCK | R3D_STATS_CLIENTS | R3D_STATS_RESETS;
  s->nengines = 1;
  s->now_ns = (uint64_t) plat_time_cs () * 10000000u;
  s->mem_used = (uint64_t) dev->pages_used * ETNA_PAGE;
  s->mem_limit = (uint64_t) dev->area_pages * ETNA_PAGE;
  s->clock_mhz = s->clock_max_mhz = dev->base_rate_core / 1000000;
  s->resets = dev->stats.resets;
  s->timeouts = dev->stats.timeouts;
  /* (0.07) frames the GPU copied to the screen; the chip's temperature
     and the ARM's clock when they can be read */
  s->flags |= R3D_STATS_PRESENTS;
  s->presents = dev->stats.present_frames_gpu;
  int32_t mc;
  if (imx6_temperature_mc (&mc))
    {
      s->flags |= R3D_STATS_TEMPERATURE;
      s->temp_mc = mc;
    }
  s->arm_mhz = imx6_arm_mhz ();
  if (s->arm_mhz)
    s->flags |= R3D_STATS_ARM_CLOCK;
  memcpy (s->engine[0].name, "3D", 3);
  s->engine[0].jobs = dev->stats.jobs;
  s->engine[0].busy_ns = (uint64_t) dev->stats.busy_cs * 10000000u;
  unsigned fits = (room - sizeof *s) / sizeof (struct r3d_client), c = 0;
  for (int f = 0; f < ETNA_MAX_FILES && c < fits; f++)
    {
      struct etna_file *file = &dev->files[f];
      if (!file->used)
	continue;
      struct r3d_client *cl = &s->client[c++];
      cl->task = file->owner;
      if (file->owner)
	{
	  regs t = {{ file->owner }};
	  if (!swix_regs (TaskManager_TaskNameFromHandle, &t) && t.r[0])
	    {
	      const char *name = (const char *) t.r[0];
	      for (unsigned i = 0; i < sizeof cl->name - 1 && name[i] >= ' '; i++)
		cl->name[i] = name[i];
	    }
	}
      cl->jobs = file->jobs;
      cl->busy_ns = (uint64_t) file->busy_cs * 10000000u;
      cl->mem_bytes = (uint64_t) file->pages * ETNA_PAGE;
    }
  s->nclients = c;
  s->size = sizeof *s + c * sizeof (struct r3d_client);
}

static void
register_risc3d (void)
{
  if (registered || no_risc3d)
    return;
  regs r = {{ 0, (unsigned) driver_entry, 0, (unsigned) "EtnaRender (the i.MX6's GPU)",
	      R3D_FLAGS, SWI_BASE + 3, (unsigned) "etnaviv" }};
  registered = !swix_regs (risc3d_register (), &r);
}

static void
deregister_risc3d (void)
{
  if (!registered)
    return;
  regs r = {{ 1, (unsigned) driver_entry, 0 }};
  swix_regs (risc3d_register (), &r);
  registered = 0;
}

static int
files_open (void)
{
  int n = 0;
  for (int i = 0; i < ETNA_MAX_FILES; i++)
    n += dev->files[i].used;
  return n;
}

static oserror *gpu_up (void);

static oserror *
file_open (unsigned *handle)
{
  oserror *e = gpu_up ();
  if (e)
    return e;
  if (!(logged_once & 1))
    {
      logged_once |= 1;
      log_text ("first program opened the GPU");
    }
  etna_service (dev);
  int f = etna_open (dev, this_task ());
  if (f < 0)
    return f == -ETNA_ENOMEM ? ERR (err_mem) : ERR (err_files);
  *handle = (unsigned) f + 1;
  return 0;
}

/* Recovery after a program failed: the GPU reset, every job ended
   (their fences let go, as failed), and with all, every file closed
   with its buffers. */
static oserror *
recover (int all, int report)
{
  if (!inited)
    {
      if (report)
	{
	  write0 ("The GPU hasn't been started yet: there is nothing to reset.");
	  newline ();
	}
      return 0;
    }
  etna_cancel_all (dev);
  int closed = 0;
  if (all)
    for (int f = 0; f < ETNA_MAX_FILES; f++)
      if (dev->files[f].used)
	{
	  etna_close (dev, f);
	  closed++;
	}
  if (report)
    {
      write0 ("The GPU was reset and its work ended.");
      if (all)
	{
	  write0 (" Files closed: ");
	  write_dec ((unsigned) closed);
	}
      newline ();
    }
  return 0;
}

/* ---- (0.07) the GPU's performance counters (reason 7) ---- */

/* what a read gives: V3DRender 0.45's layout (RISC3D's struct
   r3d_counters, 400 bytes) */
struct counters_block
{
  uint32_t count;
  uint32_t events[32];
  uint32_t task;
  uint64_t now_ns;
  uint64_t values[32];
};

/* While a selection counts, a look once a second (the ticker), so that
   no counter goes round 2^32 between looks: the core clock's does in
   about 7 s. In the ticker (interrupts off, no SWI). */
void
ticker_c (void)
{
  if (dev && inited && dev->pctr.n)
    etna_pctr_sample (dev);
}

static void
ticker (int on)
{
  if (on && !ticking)
    {
      regs r = {{ 99, (unsigned) ticker_entry, (unsigned) private_word }};
      ticking = !swix_regs (OS_CallEvery, &r);
    }
  else if (!on && ticking)
    {
      regs r = {{ (unsigned) ticker_entry, (unsigned) private_word }};
      swix_regs (OS_RemoveTickerEvent, &r);
      ticking = 0;
    }
}

static oserror *gpu_up (void);

static oserror *
counters_select (const uint32_t *events, uint32_t n, unsigned owner)
{
  if (n)
    {
      oserror *e = gpu_up ();		/* (they are the hardware's) */
      if (e)
	return e;
    }
  else if (!inited)
    return 0;
  if (etna_pctr_select (dev, events, n, owner))
    return ERR (err_select);
  ticker (dev->pctr.n != 0);
  return 0;
}

static oserror *
counters (regs *r)
{
  switch (r->r[1])
    {
    case 0:				/* list: r2 = an event -> r0 -> name, r1 -> description */
      {
	const char *desc = 0, *name = etna_pctr_name (r->r[2], &desc);
	if (!name)
	  return ERR (err_event);
	r->r[0] = (unsigned) name;
	r->r[1] = (unsigned) desc;
	return 0;
      }
    case 1:				/* select: r2 -> r3 event numbers; none stops */
      if (r->r[3] && !r->r[2])
	return ERR (err_select);
      return counters_select ((const uint32_t *) r->r[2], r->r[3], this_task ());
    case 2:				/* read: r2 -> buffer, r3 = its size -> r3 = the size written */
      {
	struct counters_block b;
	memset (&b, 0, sizeof b);
	if (inited)
	  {
	    etna_pctr_sample (dev);
	    unsigned irqflags = plat_irq_off ();
	    b.count = dev->pctr.n;
	    b.task = dev->pctr.owner;
	    for (uint32_t i = 0; i < dev->pctr.n; i++)
	      {
		b.events[i] = dev->pctr.events[i];
		b.values[i] = dev->pctr.total[i];
	      }
	    plat_irq_restore (irqflags);
	  }
	b.now_ns = (uint64_t) plat_time_cs () * 10000000u;
	uint32_t n = r->r[3] < sizeof b ? r->r[3] : sizeof b;
	if (r->r[2])
	  memcpy ((void *) r->r[2], &b, n);
	r->r[3] = r->r[2] ? n : sizeof b;
	return 0;
      }
    }
  return ERR (err_reason);
}

/* RISC3D's calls: r0 = 0 open -> r0 = our file; 1 close r1 = file;
   2 sync: not for this kind of driver; 3 describe: r0 = 0, on a GPU;
   4 hardware; 6 statistics */
oserror *
driver_call (regs *r)
{
  switch (r->r[0])
    {
    case 0:
      {
	unsigned h;
	oserror *e = file_open (&h);
	if (e)
	  return e;
	r->r[0] = h;
	r->r[1] = 0;
	r->r[2] = 0;
	return 0;
      }
    case 1:
      if (inited)
	etna_close (dev, (int) r->r[1] - 1);
      return 0;
    case 3:
      r->r[0] = 0;
      return 0;
    case 4:
      hardware_text (r);
      return 0;
    case 6:
      statistics (r);
      return 0;
    case 7:				/* (0.07) counters (RISC3D 0.13) */
      return counters (r);
    case R3D_DRIVER_PRESENT:
      /* (0.06) RISC3D_Present, as RISC3D proposed it for its 0.16 (see
	 include/risc3d/r3d_present.h): r1 = file, r2 -> struct
	 r3d_present -> r0 = 0 or a negated errno (no error raised), r1 =
	 the fence to wait on (also at offset 60 of the block: proposed) */
      {
	int f = (int) r->r[1] - 1;
	uint32_t fence = 0;
	if (!inited || !etna_file_valid (dev, f))
	  r->r[0] = (unsigned) -ETNA_EINVAL;
	else if (!r->r[2])
	  r->r[0] = (unsigned) -ETNA_EFAULT;
	else
	  r->r[0] = (unsigned) etna_present_r3d (dev, f, (struct r3d_present *) r->r[2], &fence);
	r->r[1] = fence;
	irq_watch ();
	return 0;
      }
    case R3D_DRIVER_RESERVE:
    case R3D_DRIVER_IMPORT:
      r->r[0] = (unsigned) -ETNA_ENOTTY;	/* (proposed by RISC3D: not yet) */
      return 0;
    }
  return ERR (err_sync);
}

/* ---- the module ---- */

oserror *
mod_swi (unsigned number, regs *r)
{
  int f = (int) r->r[0] - 1;
  if (!dev)
    return ERR (err_swi);
  switch (number)
    {
    case 0:
      r->r[0] = VERSION;
      r->r[1] = dev->identity.model;
      r->r[2] = dev->identity.revision;
      r->r[3] = dev->base_rate_core;
      /* (before first use: the address space that will be asked for) */
      r->r[4] = inited ? dev->area_pages * ETNA_PAGE : imx6_area_mb << 20;
      r->r[5] = dev->pages_used * ETNA_PAGE;
      r->r[6] = (unsigned) files_open ();
      r->r[7] = (unsigned) "etnaviv";
      r->r[8] = (unsigned) &dev->stats;		/* read only: struct etna_stats */
      return 0;
    case 1:
      return file_open (&r->r[0]);
    case 2:
      if (!inited || !etna_file_valid (dev, f))
	return ERR (err_file);
      etna_close (dev, f);
      return 0;
    case 3:
      if (!inited || !etna_file_valid (dev, f))
	return ERR (err_file);
      r->r[0] = (unsigned) etna_ioctl (dev, f, r->r[1], (void *) r->r[2]);
      irq_watch ();
      return 0;
    case 4:
      return recover ((r->r[0] & 1) != 0, 0);
    case 5:
      if (!inited && r->r[0] <= 1)
	{
	  r->r[0] = r->r[1] = r->r[2] = r->r[3] = 0;
	  return 0;
	}
      if (r->r[0] == 0)
	{
	  uint32_t page = (r->r[1] - GPU_MEM_START) / ETNA_PAGE;
	  r->r[0] = r->r[1] >= GPU_MEM_START && page < PT_ENTRIES ? dev->pt[page] : 0;
	  return 0;
	}
      if (r->r[0] == 1)
	{
	  r->r[0] = dev->memory_base;
	  r->r[1] = dev->cmdbuf_iova;
	  r->r[2] = dev->pt_pa;
	  r->r[3] = dev->bad_page_pa;
	  return 0;
	}
      if (r->r[0] == 3)
	{
	  /* (0.05) r1 = file: its next job of 8 bytes or more is made to
	     loop for ever, for the kit's hang test (a lone STALL doesn't
	     hang a GC2000). r1 = 0 takes it back. */
	  if (r->r[1] && !etna_file_valid (dev, (int) r->r[1] - 1))
	    return ERR (err_file);
	  dev->hang_next = (int) r->r[1];
	  return 0;
	}
      if (r->r[0] == 4)
	{
	  /* (0.07) r1 = PRESENT_DBG_* flags for the presents that follow;
	     the old flags back in r1 */
	  uint32_t old = dev->present_debug;
	  dev->present_debug = r->r[1];
	  r->r[1] = old;
	  return 0;
	}
      return ERR (err_swi);
    }
  return ERR (err_swi);
}

void
mod_service (regs *r)
{
  if (!dev)
    return;
  switch (r->r[1])
    {
    case 0x53:				/* Service_WimpCloseDown: r2 = task */
      /* r0 = 0: the task is ending. Otherwise it is starting a program
	 within itself and goes on afterwards: its GPU files stay
	 (V3DRender 0.36) */
      if (r->r[0] != 0 || !inited)
	break;
      /* (0.07) a task that chose the counters and has gone: they stop
	 (not ones chosen from the command line, which have no task) */
      if (dev->pctr.n && dev->pctr.owner && dev->pctr.owner == r->r[2])
	counters_select (0, 0, 0);
      for (int f = 0; f < ETNA_MAX_FILES; f++)
	if (dev->files[f].used && dev->files[f].owner && dev->files[f].owner == r->r[2])
	  etna_close (dev, f);
      break;
    case 0x4D:				/* (0.13) Service_PreModeChange */
      /* presents' edges still to come were for this screen: dropped
	 (the program's next frame draws the new one) */
      if (inited)
	etna_present_edges_drop (dev);
      break;
    case 0x45:				/* Service_PreReset: no more interrupts */
      if (inited)
	gpu_write (dev, VIVS_HI_INTR_ENBL, 0);
      break;
    case 0xDA:				/* Service_ModulePostInit: r2 -> title */
      {
	const char *t = (const char *) r->r[2], *want = "RISC3D";
	int i = 0;
	while (t && want[i] && t[i] == want[i])
	  i++;
	if (t && !want[i] && t[i] < ' ')
	  {
	    registered = 0;			/* a new RISC3D knows nothing of us */
	    register_risc3d ();
	  }
	break;
      }
    }
}

oserror *
mod_final (int fatal)
{
  log_text (fatal ? "final (fatal)" : "final");
  ticker (0);				/* (0.07) */
  deregister_risc3d ();
  if (dev && inited)
    {
      etna_present_edges_drop (dev);	/* (0.13) nothing copied to the screen from here on */
      etna_fini (dev);
    }
  inited = 0;
  if (vector_claimed)
    {
      hal (HAL_IRQDisable);
      regs r = {{ irq_device, (unsigned) irq_entry, (unsigned) private_word }};
      swix_regs (OS_ReleaseDeviceVector, &r);
      vector_claimed = 0;
    }
  /* (the GPU is left powered and clocked: turning the PU domain off
     would also turn the video codec off, which isn't ours) */
  imx6_memory_free ();
  plat_free (dev);
  dev = 0;
  return 0;
}

static uint32_t
parse_dec (const char *s)
{
  uint32_t v = 0;
  while (*s == ' ' || *s == '=')
    s++;
  while (*s >= '0' && *s <= '9')
    v = v * 10 + (uint32_t) (*s++ - '0');
  return v;
}

static int
word_is (const char *t, const char *word)
{
  int i = 0;
  while (word[i] && (t[i] | 32) == word[i])
    i++;
  return !word[i] && (t[i] <= ' ' || t[i] == '=');
}

static uint32_t
variable (const char *name)
{
  char buf[16];
  regs r = {{ (unsigned) name, (unsigned) buf, sizeof buf - 1, 0, 0 }};
  if (swix_regs (OS_ReadVarVal, &r))
    return 0;
  buf[r.r[2] < sizeof buf ? r.r[2] : sizeof buf - 1] = 0;
  return parse_dec (buf);
}

/* ---- the start-up log (V3DRender 0.24, 0.27, 0.33) ----

   On a machine the driver has never run on, the last thing it did
   before the machine stopped is the thing to know. Every step of
   start-up is put in EtnaRender$Step, and, if a file is named (the Log
   option, EtnaRender$Log), written there with the time: opened,
   added to and closed for each line, so the line is on the disc before
   the step is taken. Never from the interrupt. */

static void
log_text (const char *text)
{
  if (!log_path[0])
    return;
  char buf[240];
  struct text t = { buf, sizeof buf - 1, 0 };
  t_num (&t, plat_time_cs (), 0);
  t_str (&t, VERSION < 10 ? " cs  EtnaRender 0.0" : " cs  EtnaRender 0.");	/* (0.10: two digits) */
  t_num (&t, VERSION, 0);
  t_str (&t, ": ");
  t_str (&t, text);
  unsigned n = t.need < sizeof buf - 2 ? t.need : sizeof buf - 2;
  buf[n++] = 10;
  int created = 0;
  regs o = {{ 0xC0 | 8 | 3, (unsigned) log_path }};	/* OpenUp, must exist, no path */
  if (swix_regs (OS_Find, &o) || !o.r[0])
    {
      o.r[0] = 0x80 | 3;				/* OpenOut */
      o.r[1] = (unsigned) log_path;
      if (swix_regs (OS_Find, &o) || !o.r[0])
	return;
      created = 1;
    }
  unsigned h = o.r[0];
  regs x = {{ 2, h }};				/* OS_Args 2: its extent */
  swix_regs (OS_Args, &x);
  regs w = {{ 1, h, (unsigned) buf, n, x.r[2] }};
  swix_regs (OS_GBPB, &w);
  regs c = {{ 0, h }};
  swix_regs (OS_Find, &c);
  if (created)
    {
      regs f = {{ 18, (unsigned) log_path, 0xFFF }};	/* Text */
      swix_regs (OS_File, &f);
    }
}

static void
log_value (const char *what, uint32_t value)
{
  char buf[160];
  struct text t = { buf, sizeof buf, 0 };
  t_str (&t, what);
  t_str (&t, " &");
  t_num (&t, value, 1);
  buf[t.need < sizeof buf ? t.need : sizeof buf - 1] = 0;
  log_text (buf);
}

static void
log_words (const char *what, const char *more)
{
  char buf[160];
  struct text t = { buf, sizeof buf, 0 };
  t_str (&t, what);
  t_str (&t, more ? more : "(none)");
  buf[t.need < sizeof buf ? t.need : sizeof buf - 1] = 0;
  log_text (buf);
}

static void
step (const char *what)
{
  unsigned n = 0;
  while (what[n])
    n++;
  regs r = {{ (unsigned) "EtnaRender$Step", (unsigned) what, n, 0, 0 }};
  swix_regs (OS_SetVarVal, &r);
  log_text (what);
}

static void
log_failure (oserror *e)
{
  if (failure_logged)
    return;
  failure_logged = 1;
  char buf[200];
  struct text t = { buf, sizeof buf, 0 };
  t_str (&t, "failed: &");
  t_num (&t, (uint32_t) e->errnum, 1);
  t_str (&t, " ");
  t_str (&t, e->errmess);
  buf[t.need < sizeof buf ? t.need : sizeof buf - 1] = 0;
  log_text (buf);
}

static void
read_var (const char *name, char *buf, uint32_t size)
{
  regs r = {{ (unsigned) name, (unsigned) buf, size - 1, 0, 3 }};
  if (!swix_regs (OS_ReadVarVal, &r) && r.r[2] < size)
    buf[r.r[2]] = 0;
  else
    buf[0] = 0;
}

/* ---- the GPU started (V3DRender 0.35: on first use) ----

   The memory (address space for the buffers, the page table, the
   command memory), Linux's set-up of the core, and the interrupt: when
   a program first opens the GPU, not when the module loads, so that a
   machine that loads the driver at start-up and never draws gives up
   nothing for it. Kept from then until the module goes. If the
   interrupt can't be had, the GPU's work is found by looking. A core
   that won't start isn't tried again. */
static oserror *
gpu_up (void)
{
  if (inited)
    return 0;
  if (up_failed)
    return up_failed;
  step ("5 memory");
  oserror *e = imx6_memory (dev);
  if (e)
    {
      imx6_memory_free ();		/* (may be had later: tried again) */
      log_failure (e);
      failure_logged = 0;
      return e;
    }
  log_value ("buffer area, pages", dev->area_pages);
  log_value ("page table at", dev->pt_pa);
  if (imx6_runs_moved)
    log_value ("contiguous memory took pages that were in use; runs", imx6_runs_moved);
  step ("6 GPU set-up");
  dev->base_rate_core = imx6_core_rate ();
  int ret = etna_init (dev);
  if (ret)
    {
      e = ret == -ETNA_ENOMEM ? ERR (err_mem)
	: ret == -ETNA_EOPNOTSUPP ? ERR (err_mmu2) : ERR (err_nogpu);
      etna_bo_fini (dev);		/* (what etna_init had claimed) */
      imx6_memory_free ();
      up_failed = e;
      log_failure (e);
      return e;
    }
  step ("7 interrupt");
  polling = no_irq;
  if (!no_irq)
    {
      regs h = {{ 0, 0, 0, 0, 0, 0, 0, 0, 1, HAL_IRQClear }};	/* OS_Hardware 1 */
      regs c = {{ irq_device, (unsigned) irq_entry, (unsigned) private_word }};
      if (swix_regs (OS_Hardware, &h) || !h.r[0])
	{
	  polling = 1;
	  log_text ("the HAL gave no interrupt-clear routine: polling");
	}
      else
	{
	  hal_irqclear = (void *) h.r[0];
	  hal_sb = h.r[1];
	  log_value ("HAL_IRQClear at", h.r[0]);
	  if (swix_regs (OS_ClaimDeviceVector, &c))
	    {
	      polling = 1;
	      log_value ("the interrupt's vector couldn't be claimed: polling; device", irq_device);
	    }
	  else
	    {
	      vector_claimed = 1;
	      log_value ("interrupt claimed, device", irq_device);
	      if (hal (HAL_IRQEnable))
		log_text ("the HAL wouldn't enable the interrupt: its work will be found by looking");
	    }
	}
    }
  if (polling)
    imx6_no_wfi = 1;			/* nothing would wake the wait but the clock */
  inited = 1;
  step ("GPU ready");
  return 0;
}

static oserror *
init (const char *tail)
{
  /* Load options, as whole words in any order: Size <MB>, IRQ <n>,
     NoIRQ, NoWFI, KeepClocks, Force, Early (memory, set-up and interrupt
     at load, as 0.01 to 0.03), NoRISC3D, Log <file>. With none given:
     EtnaRender$Options, so they can be had when something else loads
     the module (V3DRender 0.33). */
  static char opt_var[128];
  int any = 0;
  for (const char *t = tail; t && *t >= ' '; t++)
    any |= *t > ' ';
  if (!any)
    {
      read_var ("EtnaRender$Options", opt_var, sizeof opt_var);
      tail = opt_var;
    }
  imx6_no_wfi = 0;
  imx6_no_cached = 0;
  imx6_area_mb = 0;
  irq_device = 0;
  forced = no_irq = irq_absent = imx6_keep_clocks = 0;
  early = no_risc3d = polling = 0;
  logged_once = 0;
  log_path[0] = 0;
  for (const char *t = tail; t && *t >= ' ';)
    {
      while (*t == ' ')
	t++;
      if (*t == '-')
	t++;
      if (word_is (t, "nowfi"))
	imx6_no_wfi = 1;
      else if (word_is (t, "nocached"))
	imx6_no_cached = 1;
      else if (word_is (t, "force"))
	forced = 1;
      else if (word_is (t, "noirq"))
	no_irq = 1;
      else if (word_is (t, "keepclocks"))
	imx6_keep_clocks = 1;
      else if (word_is (t, "early"))
	early = 1;
      else if (word_is (t, "norisc3d"))
	no_risc3d = 1;
      else if (word_is (t, "log"))
	{
	  t += 3;
	  while (*t == ' ' || *t == '=')
	    t++;
	  uint32_t n = 0;
	  while (t[n] > ' ' && n < sizeof log_path - 1)
	    {
	      log_path[n] = t[n];
	      n++;
	    }
	  log_path[n] = 0;
	}
      else if (word_is (t, "size") || word_is (t, "irq"))
	{
	  int size = (t[0] | 32) == 's';
	  t += size ? 4 : 3;
	  while (*t == ' ' || *t == '=')
	    t++;
	  if (size)
	    imx6_area_mb = parse_dec (t);
	  else
	    irq_device = parse_dec (t);
	}
      while (*t > ' ')
	t++;
    }
  if (!log_path[0])
    read_var ("EtnaRender$Log", log_path, sizeof log_path);
  if (!imx6_area_mb)
    imx6_area_mb = variable ("EtnaRender$Size");
  if (!imx6_area_mb)
    imx6_area_mb = 256;
  if (imx6_area_mb < 16)
    imx6_area_mb = 16;
  if (imx6_area_mb > 1024)
    imx6_area_mb = 1024;
  if (!irq_device)
    irq_device = variable ("EtnaRender$IRQ");
  if (!irq_device)
    irq_device = IRQ_DEVICE_DEFAULT;

  /* Is this an i.MX6? First what can be asked without touching any
     hardware: the processor (every i.MX6 is a Cortex-A9) and the
     machine's name. Only then the i.MX6's own identity register. */
  step ("1 checks");
  imx6_cache_init ();			/* (0.10, at load) the ARMops: barriers, and (0.09) cached BOs */
  log_words ("options: ", tail && *tail >= ' ' ? tail : 0);
  if (!imx6_cpu_is_a9 ())
    return ERR (err_notimx6);
  const char *name = imx6_platform_name ();
  log_words ("RISC OS calls this machine: ", name);
  if (forced)
    log_text ("recognised by: Force (the name isn't asked about)");
  else if (imx6_name_matches (name))
    log_text ("recognised by: its name");
  else if ((!name || !*name) && imx6_has_imxvideo ())
    log_text ("recognised by: no name, but the IMXVideo module is there");
  else
    return ERR (err_notimx6);
  oserror *e = imx6_map ();
  if (e)
    return e;
  log_value ("the processor's DIGPROG", imx6_digprog ());
  if (!imx6_is_imx6 (imx6_digprog ()))
    return ERR (err_notimx6);

  step ("2 power and clock");
  e = imx6_power_on (&was_off);
  log_value ("CBCMR was", imx6_power_at_load.cbcmr);
  log_value ("PMU_REG_CORE was", imx6_power_at_load.reg_core);
  log_value ("CCGR1 was", imx6_power_at_load.ccgr1);
  if (imx6_domain_in_use)
    log_text ("the 2D core's clock was running: no power-up asked for");
  if (!e)
    e = imx6_map_gpu ();
  if (e)
    return e;

  step ("3 what the GPU is");
  dev = plat_alloc (sizeof *dev);
  if (!dev)
    return ERR (err_mem);
  dev->base_rate_core = imx6_core_rate ();
  if (etna_probe (dev))
    return ERR (err_nogpu);
  log_value ("model", dev->identity.model);
  log_value ("revision", dev->identity.revision);
  if (dev->identity.minor_features1 & chipMinorFeatures1_MMU_VERSION)
    return ERR (err_mmu2);

  if (early)
    {
      e = gpu_up ();
      if (e)
	return e;
    }
  step ("8 RISC3D");
  register_risc3d ();
  log_text (registered ? "registered with RISC3D" : no_risc3d ? "not registering (NoRISC3D)"
	    : "RISC3D isn't loaded (it will be told when it is)");
  step ("ready");
  return 0;
}

oserror *
mod_init (const char *tail, int instance, void *pw)
{
  (void) instance;
  private_word = pw;
  failure_logged = 0;
  inited = vector_claimed = registered = 0;
  up_failed = 0;
  hal_irqclear = 0;
  dev = 0;
  oserror *e = init (tail);
  if (e)
    {
      log_failure (e);
      mod_final (1);
    }
  return e;
}

/* ---- *commands ---- */

static void
line (const char *label, uint32_t v)
{
  write0 (label);
  write_dec (v);
  newline ();
}

static void
hex (const char *label, uint32_t v)
{
  write0 (label);
  write0 ("&");
  write_hex8 (v);
}

static void
show_power (const char *when, const struct imx6_power *p)
{
  write0 (when);
  newline ();
  hex ("  DIGPROG ", p->digprog);
  hex ("  PMU_REG_CORE ", p->reg_core);
  write0 (" (PU target ");
  write_dec ((p->reg_core >> 9) & 0x1F);
  write0 (", SoC target ");
  write_dec ((p->reg_core >> 18) & 0x1F);
  write0 (")");
  newline ();
  hex ("  GPC_CNTR ", p->gpc_cntr);
  hex ("  PGC_GPU_CTRL ", p->pgc_gpu_ctrl);
  hex ("  PGC_GPU_SR ", p->pgc_gpu_sr);
  newline ();
  hex ("  CCGR1 ", p->ccgr1);
  hex ("  CCGR3 ", p->ccgr3);
  hex ("  CCGR6 ", p->ccgr6);
  hex ("  CBCMR ", p->cbcmr);
  newline ();
}

static void
show_hang (const char *what, const struct etna_hang *h)
{
  if (!h->seq)
    return;
  write0 (what);
  write0 (": job ");
  write_dec (h->seq);
  hex (", its stream at ", h->stream_va);
  write0 (" (");
  write_dec (h->stream_bytes);
  write0 (" bytes)");
  newline ();
  hex ("  FE address ", h->dma_address);
  hex (" low ", h->dma_low);
  hex (" high ", h->dma_high);
  hex (" state ", h->dma_state);
  hex (" status ", h->dma_status);
  newline ();
  hex ("  idle ", h->idle);
  hex (" AXI ", h->axi);
  hex (" clock control ", h->clock_control);
  newline ();
  if (h->words_at)
    {
      hex ("  at ", h->words_at);
      write0 (":");
      for (int i = 0; i < 8; i++)
	hex (" ", h->words[i]);
      newline ();
    }
}

/* (0.07) an event by number or by name (any case) -> 1 */
static int
parse_event (const char *t, uint32_t *ev)
{
  if (*t >= '0' && *t <= '9')
    {
      *ev = parse_dec (t);
      return 1;
    }
  for (uint32_t e = 0; e < etna_pctr_count (); e++)
    {
      const char *name = etna_pctr_name (e, 0);
      int i = 0;
      for (; name[i]; i++)
	{
	  char a = t[i], b = name[i];
	  if (a >= 'a' && a <= 'z')
	    a = (char) (a - 32);
	  if (a != b)
	    break;
	}
      if (!name[i] && t[i] <= ' ')
	{
	  *ev = e;
	  return 1;
	}
    }
  return 0;
}

static void
write_u64 (uint64_t v)
{
  /* (the low 32 bits in full, and how many times 2^32 above) */
  if (v >> 32)
    {
      write_dec ((uint32_t) (v >> 32));
      write0 (" x 2^32 + ");
    }
  write_dec ((uint32_t) v);
}

/* *EtnaRender counters [list | off | <event> ...] */
static oserror *
counters_command (const char *tail)
{
  uint32_t ev[ETNA_PCTR_MAX + 1], n = 0;
  while (*tail == ' ')
    tail++;
  if (*tail < ' ')
    {
      if (!inited || !dev->pctr.n)
	{
	  write0 ("No counters are counting (*EtnaRender counters <event> ... starts them; *EtnaRender counters list shows the events)");
	  newline ();
	  return 0;
	}
      etna_pctr_sample (dev);
      for (uint32_t i = 0; i < dev->pctr.n; i++)
	{
	  write_dec (dev->pctr.events[i]);
	  write0 (" ");
	  write0 (etna_pctr_name (dev->pctr.events[i], 0));
	  write0 (": ");
	  write_u64 (dev->pctr.total[i]);
	  newline ();
	}
      return 0;
    }
  if (word_is (tail, "list"))
    {
      for (uint32_t e = 0; e < etna_pctr_count (); e++)
	{
	  const char *desc;
	  write_dec (e);
	  write0 (" ");
	  write0 (etna_pctr_name (e, &desc));
	  write0 (": ");
	  write0 (desc);
	  newline ();
	}
      return 0;
    }
  if (word_is (tail, "off"))
    return counters_select (0, 0, 0);
  while (*tail >= ' ')
    {
      if (n >= ETNA_PCTR_MAX)
	return ERR (err_select);
      if (!parse_event (tail, &ev[n]))
	return ERR (err_event);
      if (ev[n] >= etna_pctr_count ())
	return ERR (err_event);
      n++;
      while (*tail > ' ')
	tail++;
      while (*tail == ' ')
	tail++;
    }
  return counters_select (ev, n, 0);
}

oserror *
mod_command (int index, const char *tail, int argc)
{
  if (!dev)
    return 0;
  if (index == 2)
    return recover (argc > 0 && (tail[0] | 32) == 'a', 1);
  if (index == 1)
    {
      struct imx6_power now;
      imx6_read_power (&now);
      show_power ("When EtnaRender started:", &imx6_power_at_load);
      show_power ("Now:", &now);
      write0 (was_off ? "The PU supply was off: EtnaRender turned it on."
		      : "The PU supply was on already.");
      newline ();
      if (imx6_domain_in_use)
	{
	  write0 ("The 2D core's clock was running: the domain was in use, and no power-up was asked for.");
	  newline ();
	}
      int shaders = imx6_has_shader_clock (now.digprog);
      for (int i = 0; i < 2; i++)
	{
	  uint32_t c = i ? now.cbcmr : imx6_power_at_load.cbcmr;
	  write0 (i ? "Clock sources now:  core " : "Clock sources then: core ");
	  write0 (imx6_source_name (c, 0));
	  if (shaders)
	    {
	      write0 (", shaders ");
	      write0 (imx6_source_name (c, 1));
	    }
	  newline ();
	}
      write0 (imx6_keep_clocks ? "They were left as found (KeepClocks)."
	      : imx6_clocks_changed ? "EtnaRender set them as Linux does."
	      : "They were as Linux sets them already.");
      newline ();
      return 0;
    }

  while (*tail == ' ')
    tail++;
  if (argc > 0 && *tail >= ' ')
    {
      if (word_is (tail, "cache"))
	{
	  /* (0.11) *EtnaRender cache [<KB>]: the whole-cache threshold */
	  const char *t = tail + 5;
	  while (*t == ' ')
	    t++;
	  if (*t >= '0' && *t <= '9')
	    {
	      uint32_t kb = 0;
	      while (*t >= '0' && *t <= '9')
		kb = kb * 10 + (uint32_t) (*t++ - '0');
	      imx6_cache_threshold (1, kb << 10);
	    }
	  else if (*t >= ' ')
	    return ERR (err_syntax);
	  write0 ("Cached buffers: the whole cache is cleaned from ");
	  write_dec (imx6_cache_threshold (0, 0) >> 10);
	  write0 (" KB (the kernel's threshold: ");
	  write_dec (imx6_cache_kernel_threshold >> 10);
	  write0 (" KB)");
	  newline ();
	  return 0;
	}
      if (!word_is (tail, "counters"))
	return ERR (err_syntax);
      return counters_command (tail + 8);
    }

  if (inited)
    etna_service (dev);
  struct etna_stats *s = &dev->stats;
  struct etnaviv_chip_identity *id = &dev->identity;
  write0 ("Vivante GC");
  write_hex8 (id->model);
  write0 (" revision ");
  write_hex8 (id->revision);
  newline ();
  hex ("Features ", id->features);
  hex (" minor ", id->minor_features0);
  hex (" ", id->minor_features1);
  hex (" ", id->minor_features2);
  hex (" ", id->minor_features3);
  newline ();
  write0 ("Pixel pipes ");
  write_dec (id->pixel_pipes);
  write0 (", shader cores ");
  write_dec (id->shader_core_count);
  write0 (", streams ");
  write_dec (id->stream_count);
  write0 (", instructions ");
  write_dec (id->instruction_count);
  write0 (", varyings ");
  write_dec (id->varyings_count);
  newline ();
  line ("Core clock (MHz):      ", dev->base_rate_core / 1000000);
  if (imx6_has_shader_clock (imx6_digprog ()))
    line ("Shader clock (MHz):    ", imx6_shader_rate () / 1000000);
  if (no_irq)
    {
      write0 ("Interrupt:             not used (NoIRQ)");
      newline ();
    }
  else
    line ("Interrupt device:      ", irq_device);
  if (polling && !no_irq)
    {
      write0 ("  COULDN'T BE CLAIMED: the GPU's work is found by looking");
      newline ();
    }
  if (irq_absent)
    {
      write0 ("  NOT ARRIVING: the GPU's work is found by looking (try the IRQ option)");
      newline ();
    }
  if (!inited)
    {
      write0 ("Not started yet: its memory and interrupt are taken when a program first uses the GPU");
      newline ();
      line ("  buffer address space it will ask for (MB): ", imx6_area_mb);
      if (up_failed)
	{
	  write0 ("  It was tried and failed: ");
	  write0 (up_failed->errmess);
	  newline ();
	}
      return 0;
    }
  write0 ("Buffer memory (KB):    ");
  write_dec (dev->area_pages * 4);
  if (dev->area_pages < imx6_area_mb * 256)
    {
      write0 (" (asked for ");
      write_dec (imx6_area_mb * 1024);
      write0 (": RISC OS gave less)");
    }
  newline ();
  line ("  in use (KB):         ", dev->pages_used * 4);
  hex ("Linear window base:    ", dev->memory_base);
  newline ();
  hex ("Command memory at:     ", dev->cmd_pa);
  hex (" (GPU address ", dev->cmdbuf_iova);
  write0 (")");
  newline ();
  hex ("Page table at:         ", dev->pt_pa);
  newline ();
  write0 ("Contiguous memory:     ");
  write_dec (imx6_runs_free);
  write0 (" runs of free pages (");
  write_dec (imx6_free_skips);
  write0 (" passed over), ");
  write_dec (imx6_runs_moved);
  write0 (" that took pages in use");
  newline ();
  line ("Files open:            ", (unsigned) files_open ());
  line ("Jobs:                  ", s->jobs);
  line ("Interrupts:            ", s->irqs);
  line ("  with nothing to do:  ", s->irqs_empty);
  line ("  found by looking:    ", s->polled);
  line ("GPU time (cs):         ", s->busy_cs);
  line ("Events:                ", s->events);
  line ("Timeouts:              ", s->timeouts);
  line ("Resets:                ", s->resets);
  line ("  that failed:         ", s->reset_failures);
  line ("  jobs run again after:", s->requeued);
  line ("MMU faults:            ", s->mmu_faults);
  line ("Bus errors:            ", s->bus_errors);
  line ("Streams refused:       ", s->stream_refused);
  line ("Waits for room:        ", s->space_waits);
  line ("MMU flushes:           ", s->mmu_flushes);
  line ("Pipe switches:         ", s->pipe_switches);
  write0 ("Presents:              ");
  write_dec (s->presents);
  write0 (" (");
  write_dec (s->present_checks);
  write0 (" checks, ");
  write_dec (s->present_refused);
  write0 (" refused)");
  newline ();
  line ("  rectangles:          ", s->present_rects);
  line ("  copied by the GPU:   ", s->present_gpu_rects);
  line ("  pixels by the CPU:   ", s->present_cpu_pixels);
  line ("  tiled, resolved:     ", s->present_resolves);
  line ("  tiled, to the screen:", s->present_direct);	/* (0.12) */
  line ("  split, to the screen:", s->present_split_direct);	/* (0.13) */
  write0 ("  edges when GPU done: ");	/* (0.13) */
  write_dec (s->present_deferred);
  write0 (" presents (");
  write_dec (s->present_deferred_dropped);
  write0 (" dropped for a new screen mode)");
  newline ();
  line ("  waits for the GPU:   ", s->present_waits);
  write0 ("  screen mapped:       ");
  write_dec (s->screen_maps);
  write0 (" times; its address found ");
  write_dec (imx6_screen_pa_looks);
  write0 (" times");
  if (dev->screen_mapped_pages)
    {
      write0 (", at &");
      write_hex8 (dev->screen_mapped_pa);
    }
  newline ();
  write0 ("Barriers:              ");	/* (0.10) */
  write0 (imx6_barrier_armop ? "the kernel's DSB_ReadWrite ARMop (drains the PL310)"
	  : "DSB only (no ARMops: the PL310 isn't drained)");
  newline ();
  write0 ("Cached buffers:        ");	/* (0.09) */
  write0 (plat_cache_ok () ? "offered" : imx6_no_cached ? "not offered (NoCached)"
	  : "not offered (no cache ARMops)");
  write0 ("; ");
  write_dec (s->cache_preps);
  write0 (" CPU_PREPs and ");
  write_dec (s->cache_finis);
  write0 (" CPU_FINIs cleaned, ");
  write_dec (s->cache_skips);
  write0 (" CPU_FINIs after reading skipped (");
  write_dec (imx6_cache_ranges);
  write0 (" by range, ");
  write_dec (imx6_cache_wholes);
  write0 (" whole cache, ");
  write_dec (imx6_cache_cs);
  write0 (" cs)");
  newline ();
  write0 ("Counters:              ");
  if (dev->pctr.n)
    {
      write_dec (dev->pctr.n);
      write0 (" events counting (*EtnaRender counters shows them); ");
      write_dec (dev->pctr.samples);
      write0 (" looks, ");
      write_dec (dev->pctr.pipe_waits);
      write0 (" per-pipe reads left for an idle moment");
    }
  else
    write0 ("not counting (*EtnaRender counters list shows the events)");
  newline ();
  show_hang ("First hang", &s->first_hang);
  if (s->timeouts > 1)
    show_hang ("Last hang", &s->last_hang);
  for (unsigned i = imx6_log_next > IMX6_LOG ? imx6_log_next - IMX6_LOG : 0; i < imx6_log_next; i++)
    {
      write0 ("Log: ");
      write0 (imx6_log[i % IMX6_LOG].msg);
      write0 (" &");
      write_hex8 (imx6_log[i % IMX6_LOG].value);
      newline ();
    }
  return 0;
}
