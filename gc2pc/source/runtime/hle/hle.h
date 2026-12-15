/* Helpers for host implementations of Dolphin SDK functions.
 * Guest ABI (PowerPC EABI): ints/pointers in r3..r10, floats in f1..f8, result in r3 / f1. */
#ifndef TTYD_HLE_H
#define TTYD_HLE_H
#include "rt.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _MSC_VER
#define THREAD_LOCAL __declspec(thread)
#else
#define THREAD_LOCAL _Thread_local
#endif

#define HLE(name) void hle_##name(Ctx* c)
#define ARG(n)   (c->r[3 + (n)])
#define SARG(n)  ((s32)c->r[3 + (n)])
#define FARG(n)  (c->f[1 + (n)])
#define RET(v)   (c->r[3] = (u32)(v))
#define FRET(v)  (c->f[1] = (double)(v))
#define GUEST_PTR(a)  ((void*)MP(a))

/* guest -> host string helpers */
static inline const char* gstr(u32 a) { return (const char*)MP(a); }

/* printf-style formatting of guest varargs.  first_gpr: index of first vararg GPR (e.g. 4 for printf(fmt,...)) */
int hle_format(Ctx* c, u32 fmt, int first_gpr, char* out, int outsz);

/* event pump: runs due alarms / retrace callbacks on the guest main thread */
void hle_poll_events(Ctx* c);

/* run a guest function pointer with args (used for callbacks) */
void hle_call_guest(Ctx* c, u32 fn, u32 a0, u32 a1, u32 a2, u32 a3);

/* filesystem (DVD) */
int  dvdfs_open(const char* path);            /* -> entrynum or -1 */
u32  dvdfs_length(int entry);
int  dvdfs_read(int entry, void* dst, u32 len, u32 off);

/* platform hooks supplied by the frontend (headless or windowed) */
void platform_present(void);                 /* end of frame */
void platform_wait_vblank(void);             /* a retrace happened: bookkeeping + virtual timebase (never sleeps) */
double platform_retrace_hz(void);            /* retraces per second: frame-rate setting x game speed */
void platform_sleep_ns(u64 ns);              /* idle wait */
u64 hle_vi_until_retrace_ns(void);           /* time left until the next retrace is due */
void platform_pad_read(int port, u8 out[12]);/* PADStatus (big-endian layout) */
void platform_pad_init(void);
void platform_pad_clamp(u8 st[48]);   /* 4 x 12-byte PADStatus, in place */
void platform_pad_motor(u32 chan, u32 cmd);
int hle_trace_on(void);   /* T64: TTYD_TRACE, read once (os.c) */
#endif
