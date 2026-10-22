# riscos-unixlib-web

An experimental copy of riscos-unixlib for porting a modern web browser
engine (WebKit) to RISC OS. The plan for the browser is in the project's
web browser notes; this file covers only the library.

## Why a separate library

- **The browser needs fixes that riscos-unixlib withdrew.** riscos-unixlib
  5.0.3.4-rc1 adopted Rob Heaton's fixes from riscos-gcc16 and was rolled
  back on 2026-10-11, before it ran on RISC OS. A user reported that
  programs built with riscos-gcc16's own UnixLib made running programs
  abort until the machine locked up. That library is shared, built with
  GCC 16 and changes SharedUnixLibrary, so the cause may lie elsewhere, but
  nothing from it ships in riscos-unixlib until that's known.
- **WebKit depends on exactly those fixes:** it sizes its thread pools from
  `sysconf(_SC_NPROCESSORS_ONLN)` (2048 before C2), and leans on
  `pthread_once`/`std::call_once`, timed condition waits, semaphores and
  C++ static destructors.
- **It also needs things no other port needs** (below). Trying them here
  keeps every released program on the tested library.

## Rules

- **Private.** The repository isn't published: if it goes on GitHub at all,
  it's a private repository. No releases, forum posts or public links.
- **Not in riscos-crossdev.** Nothing from here goes into riscos-crossdev's
  toolchain, devkit, sysroot or releases, and no handoffs go there about
  it. `make install` (and `INSTALL=yes build/build-unixlib.sh`) refuse,
  because they would copy the library into a toolchain. riscos-crossdev
  keeps riscos-unixlib's released library.
- Linked **statically into the browser only**, from this repo's build
  folder (`-L`). Never installed in a toolchain, never shipped as a shared
  library, never used by other ports.
- **SharedUnixLibrary is not changed**; module work goes in PThreadTicker,
  as in riscos-unixlib.
- Versions are `5.0.3.4-webN`, tags `v5.0.3.4-webN`. Not a release of
  riscos-unixlib.
- Same working rules as riscos-unixlib (docs/MAINTAINING.md): one change
  per commit, CHANGELOG entry, `make patches`, `make check`, host test or
  Pi test for each change.
- **A change goes back to riscos-unixlib** (by handoff, through its normal
  review and Pi tests) once it has proved itself in the browser and is
  useful to other programs. Browser-only experiments stay here.
- Keep it close to riscos-unixlib: when riscos-unixlib moves on, merge it
  in rather than letting the two drift.

## 5.0.3.4-web1: what's in it

The code of riscos-unixlib 5.0.3.4-rc1 (tag `v5.0.3.4-rc1` there, commit
`bf6eaab`), unchanged. Its history is kept, so every change can be read and
reverted on its own. Details and evidence: MODIFICATIONS.md and CHANGELOG.md.

| Id | Change | Why the browser cares |
|---|---|---|
| C2 | `sysconf` names after `_SC_PAGE_SIZE` get their own values; one processor; `_SC_PHYS_PAGES` | WTF/JSC size thread pools and GC heaps from these |
| P3 | `pthread_once` per object, no global hold | `std::call_once`, lazily made singletons everywhere |
| P4 | `pthread_cond_timedwait` exact, wrap-safe deadlines | WTF's ParkingLot, run loops and timers |
| P5 | Semaphores block; `sem_timedwait` works | thread suspension for the JS garbage collector (see W3) |
| I1 | `.fini_array` run at exit | C++ static destructors |
| C1 | DDEUtils prefix measured correctly | start-up from a build environment |
| K11, A4 | fork/vfork child fixes | not used by the browser; kept to stay identical to rc1 |
| C3, C4 | `scanf` length modifiers; `fread`/`fwrite` after short transfers | general correctness |

**Testing it is also the test of rc1.** The Pi tests from rc1 (`Once`,
`TimedWait`, `FiniArray`, `VforkHeap`, `scanf`) are in UnixLibTests.zip. If
they pass and programs linked with this library behave, that is evidence
for riscos-unixlib about the withdrawn fixes.

## Planned (W numbers)

Each in its own commit, generic (nothing WebKit-specific in UnixLib), with
host tests. Order follows what the engine needs first.

- **W1. Thread stacks. Done (Unreleased):** `__unixlib_commit_range`,
  `__unixlib_stack_commit`, `__unixlib_commit_stacks` (stackcommit.c),
  after the Pi showed Thumb-2 stores to never-used stack pages stop the
  program. Was planned as: Larger default `pthread` stacks (JavaScriptCore
  wants about 1 MB; settable with `pthread_attr_setstacksize`, honoured up
  to a limit), each touched once when the thread is made so a fault from an
  SVC-mode store can't be lost (riscos-gcc16 report 07; riscos-unixlib R2).
- **W2. `socketpair (AF_UNIX, SOCK_STREAM|SOCK_SEQPACKET)` within one
  program**, including `sendmsg`/`recvmsg` with `SCM_RIGHTS` (passing a
  descriptor within one program = duplicating it). WebKit's processes run
  as threads of one program, and its Unix IPC then works almost unchanged.
  Readiness through `poll` and GLib's main loop, waking with the existing
  eventfd machinery.
- **W3. Thread suspend/resume. Done (Unreleased):** the scheduler fix
  in `pthread/context.c` makes the existing `pthread_suspend_thread` /
  `pthread_resume_thread` / `pthread_get_thread_registers` work. Was
  planned as: through PThreadTicker (an internal call
  that takes a thread off and back onto the run queue, and reads its saved
  registers), for JavaScriptCore's conservative stack scan. Replaces the
  signal-plus-semaphore route WTF uses on Linux.
- **W4. `memfd_create` and `MAP_SHARED` of it** within one program, for
  WebKit's shared memory (`SharedMemory`, `ShareableBitmap`): the same
  pages, mapped as often as asked.
- **W5. Small gaps found while building** (so far: `mkdtemp`): `getrandom`, `madvise` (advice
  only), `posix_memalign` limits, `pthread_setname_np`, `sched_getaffinity`
  (one CPU), and whatever the WebKit configure and link steps report.
- **W7. Moving a socket to another Wimp task. Done (Unreleased):**
  `__unixlib_socket_release` / `__unixlib_socket_adopt`
  (netlib/socketxfer.c). The browser's processes are separate Wimp tasks
  (decided 2026-10-22, replacing W2 and W4's "processes as threads"):
  WebKit's IPC over loopback `socketpair`, socket handles passed instead
  of SCM_RIGHTS, shared memory as ARMEABISupport shm handles (already
  global). Pi test TaskIPC.
- **Later, for the JIT: W6.** `mmap`/`mprotect` with `PROT_EXEC`, followed
  by `OS_SynchroniseCodeAreas` on the changed range.

## Thumb-2 (for the JIT)

JavaScriptCore's JIT on 32-bit ARM makes Thumb-2 code only: its ARM
backend (ARM_TRADITIONAL) was removed from WebKit in November 2018
(r238439). RISC OS doesn't use Thumb, and the PRM (OS_AbortTrap) says data
aborts from Thumb are passed straight to the abort environment handler.
Reading the code suggests that may be enough:

- UnixLib's thread switch (`pthread/_context.s`, `__pthread_callback`)
  restores the whole saved PSR (`MSR SPSR_cxsf`, `MOVS pc, lr`), so the T
  bit and IT state come back with the thread.
- ARMEABISupport maps stack pages on demand from a data abort
  *environment* handler (`abort-asm.s`, installed with
  OS_ChangeEnvironment 3), and returns the same way, restoring the SPSR.

`tests/riscos/thumbtest.c` (ThumbTest.zip) checks all of this on the Pi.
If Thumb-2 aborts turn out not to reach ARMEABISupport, the fix belongs
here: UnixLib's abort handler maps the page for a Thumb abort in a
known stack and retries (or stacks are fully mapped when made, W1).

## Building and testing

As riscos-unixlib (docs/MAINTAINING.md): `make sources`, `make lib`,
`make check`, `make riscos-tests`, `make release TAG=v5.0.3.4-webN`. The
browser build points at this library's folder (`-L`), never at the
toolchain's copy.
