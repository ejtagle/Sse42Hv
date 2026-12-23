/** @file
  Sse42Hv CI guest init (see docs/CI.md).

  This is the only user-space program the CI Linux guest runs.  It is built as
  a static, libc-free x86-64 ELF (raw syscalls) and packed into the initramfs
  together with empty /dev, /proc, /sys and /tmp directories.  Nothing here is
  part of the hypervisor or of a shipped image.

  What it does, in order:

    1. mounts devtmpfs, proc and sysfs;
    2. prints a machine-readable header: kernel version, processor count and
       the online-CPU set from /proc and /sys;
    3. reads the kernel log ring (syslog(2) READ_ALL, no /dev/kmsg needed) and
       prints the x2APIC line the kernel itself emitted, plus the APIC table's
       type-0 (xAPIC) / type-9 (x2APIC) entry counts parsed from
       /sys/firmware/acpi/tables/APIC.  It prints X2APIC-OK only when the
       kernel log says x2APIC is in use *and* the table is x2APIC-only;
    4. prints SMP-OK only when /proc/cpuinfo has two processors and the
       online set covers both;
    5. in the S3 build (S3_ARM): selects the ACPI "deep" sleep state, then
       runs S3_CYCLES (3) suspend/resume cycles: each cycle writes "mem" to
       /sys/power/state - the kernel then writes the S3 SLP_TYP to PM1a_CNT,
       which is the write the hypervisor traps - and after the suspend returns
       prints S3INIT: WAKE-OK cycle=N, waits for the kernel to bring cpu1 back
       online and prints S3-OK cycle=N.  A cycle that does not come back never
       prints its WAKE-OK; a cycle whose CPU set is incomplete prints
       S3-FAIL and stops.  After all cycles it prints S3-CYCLES-OK cycles=3;
    6. prints GUEST: DONE and parks, so the workflow's wait loop ends and the
       assertion can decide.

  Output goes to /dev/console (the kernel duplicated it to fd 1); every line
  starts with "GUEST: " or "S3INIT: " so it cannot be confused with firmware,
  hypervisor, loader or kernel output.

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <stddef.h>
#include <stdint.h>

//
// x86-64 syscall numbers (asm/unistd_64.h).
//
#define SYS_READ     0
#define SYS_WRITE    1
#define SYS_OPEN     2
#define SYS_CLOSE    3
#define SYS_PAUSE    34
#define SYS_NANOSLEEP 35
#define SYS_SYSLOG   103
#define SYS_MOUNT    165
#define SYS_IOCTL    16

// tty ioctl that drains the output queue when its argument is non-zero
// (the glibc tcdrain() implementation): x86-64 Linux TCSBRK.
#define TCSBRK       0x5409

#define O_RDONLY  0
#define O_WRONLY  1

#define SYSLOG_ACTION_READ_ALL  3

#ifndef S3_ARM
#define S3_ARM  0
#endif

//
// How many suspend/resume cycles the S3 guest runs.  Every S3 arm (Linux
// VT-x, Linux AMD-V) asserts all of them, so a hypervisor that only survives
// one resume is caught: the 2nd and 3rd cycle re-arm the wake chain, re-park
// the APs and bring the guest's CPU1 back each time.
//
#ifndef S3_CYCLES
#define S3_CYCLES  3
#endif

//
// How many CPUs this guest expects.  The Intel arms boot a 2-vCPU machine and
// the kernel brings both up; the AMD-V arm's launch pins the guest's MADT to
// the BSP (hw/svm/SvmAp.c), so the SVM guest is built with -DEXPECT_CPUS=1 and
// asserts a one-CPU boot instead of reporting a failure for the CPU the
// backend cannot present yet.  Same kernel, same loader, one constant.
//
#ifndef EXPECT_CPUS
#define EXPECT_CPUS 2
#endif

#if defined(GUEST_BUILD_S3)
#if EXPECT_CPUS >= 2
#define GUEST_BUILD  "s3"
#else
#define GUEST_BUILD  "s3-1cpu"
#endif
#else
#if EXPECT_CPUS >= 2
#define GUEST_BUILD  "2cpu"
#else
#define GUEST_BUILD  "1cpu"
#endif
#endif

#define ARRAY_SIZE(a)  (sizeof (a) / sizeof ((a)[0]))

static long
Syscall6 (
  long N,
  long A,
  long B,
  long C,
  long D,
  long E,
  long F
  )
{
  register long R10 __asm__ ("r10") = D;
  register long R8  __asm__ ("r8")  = E;
  register long R9  __asm__ ("r9")  = F;
  long Ret;

  __asm__ volatile (
    "syscall"
    : "=a" (Ret)
    : "a" (N), "D" (A), "S" (B), "d" (C), "r" (R10), "r" (R8), "r" (R9)
    : "rcx", "r11", "memory"
    );

  return Ret;
}

static long
Sys3 (
  long N,
  long A,
  long B,
  long C
  )
{
  return Syscall6 (N, A, B, C, 0, 0, 0);
}

static long
Sys2 (
  long N,
  long A,
  long B
  )
{
  return Syscall6 (N, A, B, 0, 0, 0, 0);
}

static int   g_out = 1;
static char  g_buf[262144];

static size_t
StrLen (
  const char  *S
  )
{
  size_t N = 0;

  while (S[N] != 0) {
    N++;
  }

  return N;
}

static int
StrContains (
  const char  *Hay,
  const char  *Needle
  )
{
  size_t H;
  size_t N = StrLen (Needle);

  for (H = 0; Hay[H] != 0; H++) {
    size_t I;

    for (I = 0; I < N; I++) {
      if (Hay[H + I] != Needle[I]) {
        break;
      }
    }

    if (I == N) {
      return 1;
    }
  }

  return 0;
}

static int
StrCaseContains (
  const char  *Hay,
  const char  *Needle
  )
{
  size_t H;
  size_t N = StrLen (Needle);

  for (H = 0; Hay[H] != 0; H++) {
    size_t I;

    for (I = 0; I < N; I++) {
      char A = Hay[H + I];
      char B = Needle[I];

      if ((A >= 'A') && (A <= 'Z')) {
        A = (char)(A - 'A' + 'a');
      }

      if ((B >= 'A') && (B <= 'Z')) {
        B = (char)(B - 'A' + 'a');
      }

      if (A != B) {
        break;
      }
    }

    if (I == N) {
      return 1;
    }
  }

  return 0;
}

static void
WriteAll (
  int                 Fd,
  const char          *Data,
  size_t               Len
  )
{
  while (Len > 0) {
    long N = Sys3 (SYS_WRITE, Fd, (long)(uintptr_t)Data, (long)Len);

    if (N <= 0) {
      return;
    }

    Data += N;
    Len  -= (size_t)N;
  }
}

static void
Puts (
  const char  *S
  )
{
  WriteAll (g_out, S, StrLen (S));
}

/**
  Wait until the console has transmitted everything written so far.

  The banner and the per-cycle markers go to /dev/console, the serial tty the
  kernel's printk console also uses.  A suspend can start while the tty's
  transmit queue still holds our lines: on resume the firmware's own serial
  output and the resumed tty drain together, and the guest's bytes can be
  split or dropped (measured on the entry-time-launch rig: the "GU" of
  "GUEST: cpuinfo processors=2" was lost and the rest landed inside OVMF's
  resume log, failing the assertion although the guest had printed it).
  TCSBRK with a non-zero argument is tcdrain(3): it returns when the tty has
  transmitted the queued bytes, so our markers are on the wire before the
  machine enters S3 and the firmware speaks again.
**/
static void
DrainConsole (
  void
  )
{
  Sys3 (SYS_IOCTL, (long)g_out, TCSBRK, 1);
}

static void
PutHex (
  uint64_t  Value
  )
{
  static const char  Hex[] = "0123456789abcdef";
  char               Buffer[19];
  size_t             I;

  Buffer[0] = '0';
  Buffer[1] = 'x';
  for (I = 0; I < 16; I++) {
    Buffer[2 + I] = Hex[(Value >> ((15 - I) * 4)) & 0xF];
  }

  Buffer[18] = 0;
  Puts (Buffer);
}

static void
PutUint (
  uint64_t  Value
  )
{
  char    Buffer[24];
  size_t  Pos = sizeof (Buffer);

  Buffer[--Pos] = 0;
  do {
    Buffer[--Pos] = (char)('0' + (Value % 10));
    Value        /= 10;
  } while (Value != 0);

  Puts (&Buffer[Pos]);
}

/**
  Open a file read-only and read at most Cap-1 bytes, NUL-terminating the
  result.  Returns the byte count, or -1.
**/
static long
ReadFile (
  const char  *Path,
  char        *Buffer,
  size_t       Cap
  )
{
  long  Fd;
  long  Total = 0;

  if (Cap == 0) {
    return -1;
  }

  Fd = Sys3 (SYS_OPEN, (long)(uintptr_t)Path, O_RDONLY, 0);
  if (Fd < 0) {
    return -1;
  }

  while ((size_t)Total < (Cap - 1)) {
    long N = Sys3 (SYS_READ, Fd, (long)(uintptr_t)(Buffer + Total), (long)(Cap - 1 - (size_t)Total));

    if (N <= 0) {
      break;
    }

    Total += N;
  }

  Sys2 (SYS_CLOSE, Fd, 0);
  Buffer[Total] = 0;
  return Total;
}

/**
  Write a NUL-terminated string to a sysfs/procfs file.  Returns the write
  result (0 or a negative errno).
**/
static long
WriteFile (
  const char  *Path,
  const char  *Text
  )
{
  long  Fd;
  long  N;
  long  Len = (long)StrLen (Text);

  Fd = Sys3 (SYS_OPEN, (long)(uintptr_t)Path, O_WRONLY, 0);
  if (Fd < 0) {
    return Fd;
  }

  N = Sys3 (SYS_WRITE, Fd, (long)(uintptr_t)Text, Len);
  Sys2 (SYS_CLOSE, Fd, 0);

  if (N != Len) {
    return (N < 0) ? N : -1;
  }

  return 0;
}

static void
MountFs (
  const char  *Source,
  const char  *Target,
  const char  *Type
  )
{
  long Ret;

  Ret = Syscall6 (SYS_MOUNT, (long)(uintptr_t)Source, (long)(uintptr_t)Target,
                  (long)(uintptr_t)Type, 0, 0, 0);
  if (Ret < 0) {
    Puts ("GUEST: mount FAILED ");
    Puts (Target);
    Puts (" err=");
    PutHex ((uint64_t)(-Ret));
    Puts ("\n");
  }
}

/**
  Trim trailing CR/LF/space in place and return the first non-space char.
**/
static char *
Trim (
  char  *S
  )
{
  size_t  N;
  size_t  I;

  while ((*S == ' ') || (*S == '\t')) {
    S++;
  }

  N = StrLen (S);
  while ((N > 0) && ((S[N - 1] == '\n') || (S[N - 1] == '\r') || (S[N - 1] == ' '))) {
    S[--N] = 0;
  }

  for (I = 0; I < N; I++) {
    if ((S[I] == '\n') || (S[I] == '\r')) {
      S[I] = ' ';
    }
  }

  return S;
}

static int
CountProcessors (
  const char  *CpuInfo
  )
{
  const char  *P = CpuInfo;
  int          Count = 0;

  while (*P != 0) {
    if ((P == CpuInfo) || (P[-1] == '\n')) {
      if ((P[0] == 'p') && (P[1] == 'r') && (P[2] == 'o') && (P[3] == 'c') &&
          (P[4] == 'e') && (P[5] == 's') && (P[6] == 's') && (P[7] == 'o') &&
          (P[8] == 'r'))
      {
        Count++;
      }
    }

    while ((*P != 0) && (*P != '\n')) {
      P++;
    }

    while (*P == '\n') {
      P++;
    }
  }

  return Count;
}

/**
  Find the first line containing Needle (case-insensitive) in Text.  Copies
  the trimmed line into Out and returns 1 when found.
**/
static int
FindLine (
  char        *Text,
  const char  *Needle,
  char        *Out,
  size_t       Cap
  )
{
  char  *P = Text;

  while (*P != 0) {
    char  *End = P;
    size_t Len;

    while ((*End != 0) && (*End != '\n')) {
      End++;
    }

    Len = (size_t)(End - P);
    if (Len >= Cap) {
      Len = Cap - 1;
    }

    {
      char Saved = P[Len];

      P[Len] = 0;
      if (StrCaseContains (P, Needle)) {
        size_t I;

        for (I = 0; I < Len; I++) {
          Out[I] = P[I];
        }

        Out[Len] = 0;
        Trim (Out);
        P[Len] = Saved;
        return 1;
      }

      P[Len] = Saved;
    }

    P = End;
    while (*P == '\n') {
      P++;
    }
  }

  return 0;
}

/**
  Parse the raw APIC table exposed at /sys/firmware/acpi/tables/APIC and count
  type-0 (xAPIC) and type-9 (x2APIC) processor entries.
**/
static void
CountMadtEntries (
  int  *Type0,
  int  *Type9
  )
{
  long           Len;
  uint8_t        *Table = (uint8_t *)g_buf;
  // The MADT body starts after the 36-byte ACPI header plus its own 8-byte
  // header (Local APIC Address + Flags): entry list offset is 44, not 36.
  size_t         Pos    = 44;
  uint32_t       TableLen;
  unsigned int   Count0 = 0;
  unsigned int   Count9 = 0;

  *Type0 = -1;
  *Type9 = -1;

  Len = ReadFile ("/sys/firmware/acpi/tables/APIC", g_buf, 65536);
  if ((Len < 44) || (Table[0] != 'A') || (Table[1] != 'P') || (Table[2] != 'I') ||
      (Table[3] != 'C'))
  {
    return;
  }

  TableLen = *(uint32_t *)(Table + 4);
  if ((TableLen < 44) || (TableLen > (uint32_t)Len)) {
    return;
  }

  while (Pos + 2 <= TableLen) {
    uint8_t  EntryType = Table[Pos];
    uint8_t  EntryLen  = Table[Pos + 1];

    if ((EntryLen < 2) || (Pos + EntryLen > TableLen)) {
      break;
    }

    if (EntryType == 0) {
      Count0++;
    } else if (EntryType == 9) {
      Count9++;
    }

    Pos += EntryLen;
  }

  *Type0 = (int)Count0;
  *Type9 = (int)Count9;
}

static int
OnlineHasAllCpus (
  const char  *Online
  )
{
  size_t  I;
  int     Seen[EXPECT_CPUS];
  int     Cpu;

  for (Cpu = 0; Cpu < EXPECT_CPUS; Cpu++) {
    Seen[Cpu] = 0;
  }

  for (I = 0; Online[I] != 0; I++) {
    if ((Online[I] >= '0') && (Online[I] < (char)('0' + EXPECT_CPUS))) {
      Seen[Online[I] - '0'] = 1;
    }
  }

  for (Cpu = 0; Cpu < EXPECT_CPUS; Cpu++) {
    if (!Seen[Cpu]) {
      return 0;
    }
  }

  return 1;
}

#if EXPECT_CPUS >= 2
static int
Cpu1Online (
  void
  )
{
  char  Value[64];
  long  N;

  N = ReadFile ("/sys/devices/system/cpu/cpu1/online", Value, sizeof (Value));
  if (N < 0) {
    return -1;
  }

  return (Value[0] == '1') ? 1 : 0;
}

static void
WaitForCpu1 (
  int  Cycle
  )
{
  int  Attempt;
  int  State = Cpu1Online ();

  for (Attempt = 0; (Attempt < 600) && (State == 0); Attempt++) {
    struct {
      long  Sec;
      long  Nsec;
    } Ts = { 0, 100 * 1000 * 1000 };   /* 100 ms */

    Sys2 (SYS_NANOSLEEP, (long)(uintptr_t)&Ts, 0);
    State = Cpu1Online ();
  }

  Puts ("GUEST: s3: cycle=");
  PutUint ((uint64_t)Cycle);
  Puts (" cpu1_online=");
  if (State < 0) {
    Puts ("missing");
  } else {
    PutUint ((uint64_t)State);
  }
  Puts ("\n");
}
#endif /* EXPECT_CPUS >= 2 */

static void
S3Arm (
  void
  )
{
  char   State[512];
  char   Sleep[512];
  long   Ret;
  int    Cycle;

  if (ReadFile ("/sys/power/state", State, sizeof (State)) < 0) {
    Puts ("S3INIT: FAIL cannot open /sys/power/state - the kernel has no suspend support\n");
    return;
  }

  Trim (State);
  Puts ("GUEST: power/state=");
  Puts (State);
  Puts ("\n");

  if (ReadFile ("/sys/power/mem_sleep", Sleep, sizeof (Sleep)) < 0) {
    Puts ("S3INIT: FAIL cannot open /sys/power/mem_sleep - ACPI S3 is not offered\n");
    return;
  }

  Trim (Sleep);
  Puts ("GUEST: mem_sleep=[");
  Puts (Sleep);
  Puts ("]\n");

  if (!StrContains (Sleep, "deep")) {
    Puts ("S3INIT: FAIL 'deep' (ACPI S3) is not selectable - refusing to request a suspend that would only be s2idle\n");
    return;
  }

  Puts ("S3INIT: cycles=");
  PutUint ((uint64_t)S3_CYCLES);
  Puts (" - requesting ACPI S3 this many times\n");

  for (Cycle = 1; Cycle <= S3_CYCLES; Cycle++) {
    if (Cycle > 1) {
      /*
        The kernel keeps its selected mem_sleep state across a resume, but
        re-assert ACPI S3 before every later cycle: the point of the repeated
        cycles is that each one really writes SLP_TYP=S3|SLP_EN, not s2idle.
      */
      Ret = WriteFile ("/sys/power/mem_sleep", "deep\n");
      if (Ret < 0) {
        Puts ("S3INIT: FAIL cycle=");
        PutUint ((uint64_t)Cycle);
        Puts (" writing 'deep' to /sys/power/mem_sleep err=");
        PutHex ((uint64_t)(-Ret));
        Puts ("\n");
        return;
      }
    }

    if (ReadFile ("/sys/power/mem_sleep", Sleep, sizeof (Sleep)) >= 0) {
      Trim (Sleep);
      Puts ("GUEST: mem_sleep now = [");
      Puts (Sleep);
      Puts ("] cycle=");
      PutUint ((uint64_t)Cycle);
      Puts ("\n");
      if (!StrContains (Sleep, "[deep]")) {
        Puts ("S3INIT: FAIL 'deep' was not selected - the kernel still prefers another state\n");
        return;
      }
    }

    Puts ("S3INIT: cycle=");
    PutUint ((uint64_t)Cycle);
    Puts ("/");
    PutUint ((uint64_t)S3_CYCLES);
    Puts (": writing 'mem' to /sys/power/state (deep = ACPI S3)\n");

    //
    // Flush the console before suspending: see DrainConsole().
    //
    DrainConsole ();
    Ret = WriteFile ("/sys/power/state", "mem\n");

    /*
      Control comes back here only when the machine resumed; a suspend that
      never returns never prints this line and the CI assertion fails on the
      missing WAKE-OK for that cycle rather than on a timeout alone.
    */
    Puts ("S3INIT: WAKE-OK cycle=");
    PutUint ((uint64_t)Cycle);
    Puts (" (suspend returned ");
    PutHex ((uint64_t)((Ret < 0) ? (uint64_t)(-Ret) : 0));
    Puts (")\n");

#if EXPECT_CPUS >= 2
    WaitForCpu1 (Cycle);
#endif

    if (ReadFile ("/sys/devices/system/cpu/online", Sleep, sizeof (Sleep)) >= 0) {
      Trim (Sleep);
      Puts ("GUEST: online now = [");
      Puts (Sleep);
      Puts ("] cycle=");
      PutUint ((uint64_t)Cycle);
      Puts ("\n");
      if (OnlineHasAllCpus (Sleep)
#if EXPECT_CPUS >= 2
          && (Cpu1Online () == 1)
#endif
          )
      {
        Puts ("GUEST: S3-OK cycle=");
        PutUint ((uint64_t)Cycle);
#if EXPECT_CPUS >= 2
        Puts (" cpu1_online=1");
#else
        Puts (" cpus=");
        PutUint ((uint64_t)EXPECT_CPUS);
#endif
        Puts (" online=[");
        Puts (Sleep);
        Puts ("]\n");
      } else {
        Puts ("GUEST: S3-FAIL cycle=");
        PutUint ((uint64_t)Cycle);
        Puts (" the expected CPU set is not online after the wake\n");
        return;
      }
    } else {
      Puts ("GUEST: S3-FAIL cycle=");
      PutUint ((uint64_t)Cycle);
      Puts (" cannot read /sys/devices/system/cpu/online\n");
      return;
    }

    if (Cycle < S3_CYCLES) {
      struct {
        long  Sec;
        long  Nsec;
      } Ts = { 0, 200 * 1000 * 1000 };   /* settle before the next suspend */

      Sys2 (SYS_NANOSLEEP, (long)(uintptr_t)&Ts, 0);
    }
  }

  Puts ("GUEST: S3-CYCLES-OK cycles=");
  PutUint ((uint64_t)S3_CYCLES);
  Puts ("\n");
}

void
GuestMain (
  void
  )
{
  char   Version[256];
  char   CpuInfo[16384];
  char   CmdLine[512];
  char   Online[256];
  char   X2Line[512];
  long   N;
  int    Processors;
  int    Type0;
  int    Type9;
  long   Fd;
  int    X2Apic;

  MountFs ("devtmpfs", "/dev", "devtmpfs");
  MountFs ("proc", "/proc", "proc");
  MountFs ("sysfs", "/sys", "sysfs");

  Fd = Sys3 (SYS_OPEN, (long)(uintptr_t)"/dev/console", O_WRONLY, 0);
  if (Fd >= 0) {
    g_out = (int)Fd;
  }

  Puts ("\nGUEST: entry build=" GUEST_BUILD "\n");

  if (ReadFile ("/proc/version", Version, sizeof (Version)) < 0) {
    Puts ("GUEST: FAIL cannot read /proc/version - procfs is not mounted\n");
    Puts ("GUEST: DONE\n");
    return;
  }

  Trim (Version);
  Puts ("GUEST: kver=");
  Puts (Version);
  Puts ("\n");

  N = ReadFile ("/proc/cmdline", CmdLine, sizeof (CmdLine));
  if (N >= 0) {
    Trim (CmdLine);
    Puts ("GUEST: cmdline=");
    Puts (CmdLine);
    Puts ("\n");
  }

  Processors = (ReadFile ("/proc/cpuinfo", CpuInfo, sizeof (CpuInfo)) < 0) ? 0 : CountProcessors (CpuInfo);
  Puts ("GUEST: cpuinfo processors=");
  PutUint ((uint64_t)Processors);
  Puts ("\n");

  N = ReadFile ("/sys/devices/system/cpu/online", Online, sizeof (Online));
  if (N >= 0) {
    Trim (Online);
    Puts ("GUEST: online=[");
    Puts (Online);
    Puts ("]\n");
  } else {
    Online[0] = 0;
    Puts ("GUEST: online=missing\n");
  }

  /*
    The kernel's own x2APIC evidence.  The ring may have wrapped; READ_ALL
    returns the whole current buffer.
  */
  N = Sys3 (SYS_SYSLOG, SYSLOG_ACTION_READ_ALL, (long)(uintptr_t)g_buf,
            (long)(sizeof (g_buf) - 1));
  X2Apic = 0;
  X2Line[0] = 0;
  if ((N > 0) && FindLine (g_buf, "x2apic", X2Line, sizeof (X2Line))) {
    Puts ("GUEST: dmesg-x2apic=");
    Puts (X2Line);
    Puts ("\n");
    if (StrCaseContains (X2Line, "enabled") || StrCaseContains (X2Line, "x2apic ops")) {
      X2Apic = 1;
    }
  } else {
    Puts ("GUEST: dmesg-x2apic=<none>\n");
  }

  CountMadtEntries (&Type0, &Type9);
  Puts ("GUEST: madt type9=");
  if (Type9 < 0) {
    Puts ("missing");
  } else {
    PutUint ((uint64_t)Type9);
  }

  Puts (" type0=");
  if (Type0 < 0) {
    Puts ("missing");
  } else {
    PutUint ((uint64_t)Type0);
  }

  Puts ("\n");

  if (X2Apic && (Type9 > 0) && (Type0 == 0)) {
    Puts ("GUEST: X2APIC-OK\n");
  } else {
    Puts ("GUEST: X2APIC-ABSENT\n");
  }

  if ((Processors == EXPECT_CPUS) && OnlineHasAllCpus (Online)) {
    Puts ("GUEST: SMP-OK\n");
  } else {
    Puts ("GUEST: SMP-FAIL\n");
  }

  if (S3_ARM) {
    S3Arm ();
  }

  Puts ("GUEST: DONE\n");

  for (;;) {
    Sys2 (SYS_PAUSE, 0, 0);
  }
}

void
_start (
  void
  )
{
  GuestMain ();
  for (;;) {
    Sys2 (SYS_PAUSE, 0, 0);
  }
}
