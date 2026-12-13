/* etnacheck_riscos.c: EtnaCheck's calls on RISC OS: EtnaRender's SWIs
   (by number, provisional), the monotonic clock and the *commands.
   (The kit is a tool for the driver itself; programs reach EtnaRender
   only through RISC3D.)
   SPDX-License-Identifier: GPL-2.0-only
   Copyright (c) 2026 Andrew Youll */
#include <stdio.h>
#include <string.h>
#include <kernel.h>
#include <swis.h>
#include "etnacheck.h"

#define EtnaRender_Info  0xC3D80
#define EtnaRender_Open  0xC3D81
#define EtnaRender_Close 0xC3D82
#define EtnaRender_Ioctl 0xC3D83
#define EtnaRender_Debug 0xC3D85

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
