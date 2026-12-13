/* etnacheck.h: what EtnaCheck needs from the system it runs on (RISC OS:
   etnacheck_riscos.c; the build machine: test/host/checkhost.c).
   SPDX-License-Identifier: GPL-2.0-only
   Copyright (c) 2026 Andrew Youll */
#ifndef ETNACHECK_H
#define ETNACHECK_H
#include <stdint.h>

/* each returns 0 or an error message */
const char *sys_info (unsigned *version, unsigned *model, unsigned *revision,
		      unsigned *hz, const uint32_t **stats);
const char *sys_open (int *file);
void sys_close (int file);
/* the request's answer (0 or -errno); *err an error message if the SWI failed */
int sys_ioctl (int file, uint32_t request, void *arg, const char **err);
unsigned now_cs (void);
/* the machine's name and class as RISC OS gives them ("" if it doesn't) */
const char *sys_platform (unsigned *class_number);
void sys_status (void);			/* *EtnaRender and *EtnaPower, to the output */
/* (0.05) the file's next job is made to loop for ever (EtnaRender_Debug 3):
   0, or an error message from a module without it */
const char *sys_hang_next (int file);

#endif
