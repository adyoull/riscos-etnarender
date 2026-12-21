/* etnacheck_riscos.c: EtnaCheck's calls on RISC OS: EtnaRender's SWIs
   (by number: the chunk &5B040 allocated on 17 Dec 2026), the monotonic clock and the *commands.
   (The kit is a tool for the driver itself; programs reach EtnaRender
   only through RISC3D.)
   SPDX-License-Identifier: GPL-2.0-only
   Copyright (c) 2026 Andrew Youll */
#include <stdio.h>
#include <string.h>
#include <kernel.h>
#include <swis.h>
#include <stdlib.h>
#include "etnacheck.h"

#define EtnaRender_Info  0x5B040
#define EtnaRender_Open  0x5B041
#define EtnaRender_Close 0x5B042
#define EtnaRender_Ioctl 0x5B043
#define EtnaRender_Debug 0x5B045

const char *
sys_info (unsigned *version, unsigned *model, unsigned *revision, unsigned *hz,
	  const uint32_t **stats)
{
  _kernel_oserror *e = _swix (EtnaRender_Info, _OUTR (0, 3) | _OUT (8), version, model,
			      revision, hz, stats);
  return e ? e->errmess : 0;
}

const char *
sys_open (int *file)
{
  _kernel_oserror *e = _swix (EtnaRender_Open, _IN (0) | _OUT (0), 0, file);
  return e ? e->errmess : 0;
}

void
sys_close (int file)
{
  _swix (EtnaRender_Close, _IN (0), file);
}

int
sys_ioctl (int file, uint32_t request, void *arg, const char **err)
{
  int r = -1;
  _kernel_oserror *e = _swix (EtnaRender_Ioctl, _INR (0, 2) | _OUT (0), file, request, arg, &r);
  *err = e ? e->errmess : 0;
  return r;
}

const char *
sys_hang_next (int file)
{
  _kernel_oserror *e = _swix (EtnaRender_Debug, _INR (0, 1), 3, file);
  return e ? e->errmess : 0;
}

const char *
sys_present_debug (unsigned flags)
{
  _kernel_oserror *e = _swix (EtnaRender_Debug, _INR (0, 1), 4, flags);
  return e ? e->errmess : 0;
}

/* the VDU variables used (OS_ReadVduVariables) */
enum { V_MODEFLAGS = 0, V_NCOLOUR = 3, V_XEIG = 4, V_YEIG = 5, V_LINELENGTH = 6,
       V_LOG2BPP = 9, V_XWINDLIMIT = 11, V_YWINDLIMIT = 12, V_SCREENSTART = 148 };
#define MODEFLAGS_565 (1u << 7)
#define MODEFLAGS_RGB (1u << 14)	/* R in the high bits (TRGB) */

const char *
sys_screen (uint8_t **base, uint32_t *stride, uint32_t *width, uint32_t *height,
	    uint32_t *bpp, int *rgb, int *is565)
{
  int vars[] = { V_MODEFLAGS, V_NCOLOUR, V_LINELENGTH, V_LOG2BPP, V_XWINDLIMIT,
		 V_YWINDLIMIT, V_SCREENSTART, -1 };
  unsigned v[7];
  _kernel_oserror *e = _swix (OS_ReadVduVariables, _INR (0, 1), vars, v);
  if (e)
    return e->errmess;
  *base = (uint8_t *) v[6];
  *stride = v[2];
  *width = v[4] + 1;
  *height = v[5] + 1;
  *bpp = v[3] == 5 ? 4 : v[3] == 4 && v[1] != 4095 ? 2 : 0;
  *rgb = !(v[0] & MODEFLAGS_RGB);
  *is565 = (v[0] & MODEFLAGS_565) != 0;
  return 0;
}

/* Wimp_ForceRedraw -1: the box in OS units, y up from the bottom */
const char *
sys_redraw (uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
  int vars[] = { V_XEIG, V_YEIG, V_YWINDLIMIT, -1 };
  unsigned v[3];
  _kernel_oserror *e = _swix (OS_ReadVduVariables, _INR (0, 1), vars, v);
  if (e)
    return e->errmess;
  int top = (int) v[2] + 1;
  e = _swix (Wimp_ForceRedraw, _INR (0, 4), -1, (int) x << v[0], (top - (int) (y + h)) << v[1],
	     (int) (x + w) << v[0], (top - (int) y) << v[1]);
  return e ? e->errmess : 0;
}

unsigned
now_cs (void)
{
  unsigned t = 0;
  _swix (OS_ReadMonotonicTime, _OUT (0), &t);
  return t;
}

/* (the Obey file runs the *commands into the results file: a program's
   own output and a *command's don't share a file handle) */
void
sys_status (void)
{
}

const char *
sys_platform (unsigned *class_number)
{
  const char *name = 0;
  _swix (OS_ReadSysInfo, _IN (0) | _OUT (0), 8, class_number);
  if (_swix (OS_ReadSysInfo, _INR (0, 1) | _OUT (0), 9, 7, &name) || !name)
    return "";
  return name;
}

/* (kit 14) */
const char *
sys_command (const char *command)
{
  _kernel_oserror *e = _swix (OS_CLI, _IN (0), command);
  return e ? e->errmess : 0;
}

void *
sys_user_memory (uint32_t bytes)
{
  uint8_t *p = malloc (bytes + 4096);
  return p ? (void *) (((uintptr_t) p + 4095) & ~(uintptr_t) 4095) : 0;
}

/* (kit 27) */
const char *
sys_r3d (unsigned reason, const uint32_t in[6], uint32_t out[7])
{
  _kernel_swi_regs r;
  memset (&r, 0, sizeof r);
  r.r[0] = 6;
  r.r[1] = (int) reason;
  for (int i = 0; i < 6; i++)
    r.r[i + 2] = (int) in[i];
  _kernel_oserror *e = _kernel_swi (EtnaRender_Debug | 0x20000, &r, &r);
  if (e)
    return e->errmess;
  for (int i = 0; i < 7; i++)
    out[i] = (uint32_t) r.r[i + 1];
  return 0;
}

void *
sys_low (void)
{
  static uint32_t low[16384];
  return low;
}
