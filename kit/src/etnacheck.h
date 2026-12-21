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
/* (kit 11) EtnaRender_Debug 4: how presents are done (0 as they should
   be; 64 tiled sources through the staging buffer, as before 0.12).
   0, or an error message */
const char *sys_present_debug (unsigned flags);
/* (kit 6) the screen as RISC OS has it: the top left pixel's address
   (readable by the program), bytes a row, size in pixels, bytes a pixel
   (4 or 2; 0 a mode the test can't read), rgb 1 if red is in the low
   bits (RISC OS's usual TBGR), is565 for 16 bpp. 0, or an error message */
const char *sys_screen (uint8_t **base, uint32_t *stride, uint32_t *width, uint32_t *height,
			uint32_t *bpp, int *rgb, int *is565);
/* (kit 6) the Wimp asked to redraw that area of the screen (pixels,
   from the top left): 0, or an error message (no desktop, say) */
const char *sys_redraw (uint32_t x, uint32_t y, uint32_t w, uint32_t h);

/* (kit 14) a * command (OS_CLI): 0, or an error message */
const char *sys_command (const char *command);
/* (kit 14) bytes of the program's own memory, page-aligned, for an
   import (0 if there's none to have) */
void *sys_user_memory (uint32_t bytes);

/* (kit 27) RISC3D's call to the driver (EtnaRender_Debug 6), as RISC3D
   makes it: reason; in[0..5] its r1-r6 -> out[0..6] its r0-r6. 0, or an
   error message (the build machine: reasons 9 and 12 only) */
const char *sys_r3d (unsigned reason, const uint32_t in[6], uint32_t out[7]);
/* (kit 27) memory a 32-bit address reaches, for RISC3D's blocks (the
   build machine's pointers are 64-bit): 64 KB, the same each time */
void *sys_low (void);

#endif
