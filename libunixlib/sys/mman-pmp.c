/* Anonymous memory mappings in UnixLib's own dynamic area (W29).
   Copyright (c) 2026 UnixLib Developers.

   riscos-unixlib-web only.  mmap (MAP_ANON, without MAP_SHARED), with
   munmap, mprotect, madvise, msync and mremap on such mappings, are
   served from a Physical Memory Pool dynamic area that this program owns,
   instead of ARMEABISupport's mmap areas:

   - the area belongs to this program alone and is removed when it exits
     (ARMEABISupport left an empty "mmap#0" area behind after every run);
   - pages are claimed when mapped and given their access at once, so no
     abort handler maps pages in on first touch;
   - protection is real: each page's access privilege is set with
     OS_DynamicArea 22.  PROT_NONE doesn't depend on there being an
     access privilege with no user access (RISC OS on Linux has none):
     the page is mapped out but stays claimed, so any access faults and
     mprotect back maps the same page, contents and all, in again.  A
     page never committed has no memory behind it.  Read-only takes the
     closest privilege that can't be written (it may be executable).

   The PRM's rules (OS_DynamicArea 0, 21, 22, 23, 24; OS_Memory 18) are
   followed: the area is a PMP (flag bit 20; "requires specific pages",
   bit 8; not sparse); logical page N always holds PMP page N, so the
   pool's maximum physical size only grows as far as the highest page
   used; pages are claimed with "kernel picks" (-2) and released after
   they are unmapped.

   Mappings of UnixLib's own files are here too (W33, mman-armeabi.c:
   read in, and written back when shared and writable).  Not here (still
   ARMEABISupport's): shared memory between tasks and ARMEABISupport's
   own shared files.  Thread stacks are here too (W30,
   pthread/ownstack.c), except the main and signal handler stacks.

   *Set UnixLib$MMap armeabi before a program starts gives the old way, to
   compare.  A program may set its area's largest size with
   `int __unixlib_mmap_area_mb = <megabytes>;' (default 96).  */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <swis.h>

#include <internal/os.h>
#include <internal/unix.h>
#include <internal/local.h>
#include <pthread.h>

#ifndef OS_DynamicArea
#define OS_DynamicArea 0x66
#endif
#ifndef OS_Memory
#define OS_Memory 0x68
#endif
#ifndef OS_Module
#define OS_Module 0x1E
#endif
#ifndef OS_SynchroniseCodeAreas
#define OS_SynchroniseCodeAreas 0x6E
#endif

extern int __unixlib_mmap_area_mb __attribute__ ((weak));
extern const char *const __dynamic_da_name __attribute__ ((weak));

#define PAGE 4096u
#define BATCH 64		/* page list entries per SWI */

/* What each logical page of the area is.  */
enum
{
  PG_FREE = 0,			/* not part of any mapping */
  PG_RESERVED = 1,		/* part of a mapping, no page behind it */
  PG_MAPPED = 2,		/* part of a mapping, page mapped */
  PG_HIDDEN = 3			/* PROT_NONE: page kept (contents too), not
				   mapped in, so any access faults */
};

static int pmp_state;		/* 0 not tried, 1 in use, -1 not available */
static int pmp_area = -1;
static char *pmp_base;
static unsigned pmp_pages;	/* logical size in pages */
static unsigned pmp_phys_max;	/* the pool's maximum physical size */
static unsigned char *pmp_kind;	/* per page: PG_* */
static unsigned char *pmp_prot;	/* per page: the PROT_* given */
static unsigned *pmp_handler;	/* the area's handler, in the RMA */
static int pmp_ap[8] = { -1, -1, -1, -1, -1, -1, -1, -1 };
static char pmp_name[32];

/* The access privilege for PROT_* bits (OS_Memory 18).  Privileged
   modes get the same access as user mode, so a SWI given a buffer in a
   mapping can use it as the program can, and no further.  */
static int
pmp_access (int prot)
{
  prot &= PROT_READ | PROT_WRITE | PROT_EXEC;
  if (pmp_ap[prot] >= 0)
    return pmp_ap[prot];
  unsigned want = 0;
  if (prot & PROT_EXEC)
    want |= 1 | 8;
  if (prot & PROT_WRITE)
    want |= 2 | 16;
  if (prot & PROT_READ)
    want |= 4 | 32;
  /* Writable or executable implies readable on ARM.  */
  if (want & (3 | 24))
    want |= 4 | 32;
  int ap;
  /* Exactly that; else nothing that may be written that shouldn't be
     (other extra access allowed); else the user's access as asked.  */
  unsigned nowrite = (prot & PROT_WRITE) ? 0 : (2 | 16);
  if (_swix (OS_Memory, _INR (0, 2) | _OUT (0), 18, want, 0x3F, &ap)
      && _swix (OS_Memory, _INR (0, 2) | _OUT (0), 18, want, want | nowrite, &ap)
      && _swix (OS_Memory, _INR (0, 2) | _OUT (0), 18, want & 7, want & 7, &ap))
    return -1;
  pmp_ap[prot] = ap;
  return ap;
}

/* The area's handler.  A PMP needs one (PRM, OS_DynamicArea 0); nothing
   asks it to grow or shrink, but if anything does it refuses shrinking
   (PreShrink and TestShrink: nothing may go) and allows the rest.  In
   the RMA, as the kernel may call it while another task is paged in.  */
static const unsigned pmp_handler_code[] = {
  0xE3500002,			/* CMP   r0, #2      PreShrink */
  0x03A02000,			/* MOVEQ r2, #0      nothing may go */
  0xE3500004,			/* CMP   r0, #4      TestShrink */
  0x03A03000,			/* MOVEQ r3, #0 */
  0xE1500000,			/* CMP   r0, r0      V clear */
  0xE1A0F00E			/* MOV   pc, lr */
};

static int
pmp_open (void)
{
  if (pmp_state)
    return pmp_state > 0;
  pmp_state = -1;

  const char *how = getenv ("UnixLib$MMap");
  if (how && !strcmp (how, "armeabi"))
    return 0;

  unsigned mb = (&__unixlib_mmap_area_mb && __unixlib_mmap_area_mb > 0)
		? (unsigned) __unixlib_mmap_area_mb : 96;
  if (mb > 1024)
    mb = 1024;
  unsigned pages = mb * (1024 * 1024 / PAGE);

  /* Bookkeeping: two bytes a page, from the heap.  */
  unsigned char *kind = calloc (pages, 2);
  if (!kind)
    return 0;

  void *code;
  if (_swix (OS_Module, _IN (0) | _IN (3) | _OUT (2), 6,
	     sizeof (pmp_handler_code), &code))
    {
      free (kind);
      return 0;
    }
  memcpy (code, pmp_handler_code, sizeof (pmp_handler_code));
  _swix (OS_SynchroniseCodeAreas, _INR (0, 2), 1, code,
	 (char *) code + sizeof (pmp_handler_code) - 4);

  if (&__dynamic_da_name && __dynamic_da_name)
    {
      strncpy (pmp_name, __dynamic_da_name, 24);
      pmp_name[24] = '\0';
      char *heap = strstr (pmp_name, " Heap");
      if (heap)
	*heap = '\0';
      strcat (pmp_name, " mmap");
    }
  else
    strcpy (pmp_name, "UnixLib mmap");

  /* Flags: bit 7 (not draggable), bit 8 (requires specific pages), bit
     20 (physical memory pool).  The area's own access bits (0-3) don't
     matter for a PMP: each page has its own.  */
  int area;
  void *base;
  int max;
  unsigned phys = 256;
  if (_swix (OS_DynamicArea, _INR (0, 9) | _OUT (1) | _OUT (3) | _OUT (5),
	     0, -1, 0, -1, (1 << 7) | (1 << 8) | (1 << 20), pages * PAGE,
	     code, 0, pmp_name, phys, &area, &base, &max))
    {
      _swix (OS_Module, _INR (0, 2), 7, 0, code);
      free (kind);
      return 0;
    }
  if (!base || (unsigned) max < PAGE)
    {
      _swix (OS_DynamicArea, _INR (0, 1), 1, area);
      _swix (OS_Module, _INR (0, 2), 7, 0, code);
      free (kind);
      return 0;
    }

  pmp_area = area;
  pmp_base = base;
  pmp_pages = (unsigned) max / PAGE;
  if (pmp_pages > pages)
    pmp_pages = pages;
  pmp_phys_max = phys;
  pmp_kind = kind;
  pmp_prot = kind + pages;
  pmp_handler = code;
  pmp_state = 1;
  return 1;
}

/* Is [ADDR, ADDR+LEN) in the area?  */
static int
pmp_holds (const void *addr, size_t len)
{
  if (pmp_state <= 0)
    return 0;
  const char *a = addr;
  return a >= pmp_base && a < pmp_base + (size_t) pmp_pages * PAGE
	 && len <= (size_t) (pmp_base + (size_t) pmp_pages * PAGE - a);
}

int
__pmp_mmap_holds (const void *addr, size_t len)
{
  return pmp_holds (addr, len);
}

/* Let page indices up to TOP (exclusive) be used.  */
static int
pmp_grow_phys (unsigned top)
{
  if (top <= pmp_phys_max)
    return 1;
  unsigned want = ((top + 255) & ~255u) - pmp_phys_max;
  unsigned got = 0;
  _swix (OS_DynamicArea, _INR (0, 2) | _OUT (2), 23, pmp_area, want, &got);
  pmp_phys_max += got;
  return top <= pmp_phys_max;
}

/* Run a page list through OS_DynamicArea REASON (21 or 22).  */
/* The last error from the OS here, for tests and diagnostics.  */
char __pmp_mmap_error[96];

static int
pmp_list (int reason, unsigned (*list)[3], unsigned n)
{
  int *at = (int *) list;
  int left = n;
  while (left > 0)
    {
      _kernel_oserror *e = _swix (OS_DynamicArea, _INR (0, 3) | _OUTR (2, 3),
				  reason, pmp_area, at, left, &at, &left);
      if (e)
	{
	  snprintf (__pmp_mmap_error, sizeof (__pmp_mmap_error),
		    "OS_DynamicArea %d, page %d flags &%X: %s", reason, at[0],
		    at[2], e->errmess);
	  return 0;
	}
      if (left && at == (int *) list)
	return 0;
    }
  return 1;
}

/* Give pages FIRST..FIRST+N-1 memory, mapped with PROT, zeroed.  Pages
   already mapped keep their contents and take PROT.  */
static int
pmp_commit (unsigned first, unsigned n, int prot)
{
  if (!pmp_grow_phys (first + n))
    return 0;
  int ap_fill = pmp_access (prot | PROT_READ | PROT_WRITE);
  int ap = pmp_access (prot);
  if (ap_fill < 0 || ap < 0)
    {
      snprintf (__pmp_mmap_error, sizeof (__pmp_mmap_error),
		"no access privilege for prot %d", ap < 0 ? prot : prot | 3);
      return 0;
    }

  unsigned list[BATCH][3];
  unsigned i = 0;
  while (i < n)
    {
      /* A run of pages with nothing behind them: claim, map, zero.  */
      unsigned run = 0;
      while (i + run < n && run < BATCH
	     && (pmp_kind[first + i + run] == PG_RESERVED
		 || pmp_kind[first + i + run] == PG_FREE))
	run++;
      if (run)
	{
	  for (unsigned k = 0; k < run; k++)
	    {
	      list[k][0] = first + i + k;
	      list[k][1] = (unsigned) -2;
	      list[k][2] = 0;
	    }
	  if (!pmp_list (21, list, run))
	    return 0;
	  for (unsigned k = 0; k < run; k++)
	    {
	      list[k][0] = first + i + k;
	      list[k][1] = first + i + k;
	      list[k][2] = ap_fill;
	    }
	  if (!pmp_list (22, list, run))
	    return 0;
	  memset (pmp_base + (size_t) (first + i) * PAGE, 0, run * PAGE);
	  if (ap != ap_fill)
	    {
	      for (unsigned k = 0; k < run; k++)
		list[k][2] = ap;
	      if (!pmp_list (22, list, run))
		return 0;
	    }
	  for (unsigned k = 0; k < run; k++)
	    {
	      pmp_kind[first + i + k] = PG_MAPPED;
	      pmp_prot[first + i + k] = prot;
	    }
	  i += run;
	  continue;
	}
      /* A run of pages with memory (mapped, or hidden by PROT_NONE): mapped
	 in with the new access, contents kept.  */
      while (i + run < n && run < BATCH
	     && (pmp_kind[first + i + run] == PG_MAPPED
		 || pmp_kind[first + i + run] == PG_HIDDEN))
	run++;
      for (unsigned k = 0; k < run; k++)
	{
	  list[k][0] = first + i + k;
	  list[k][1] = first + i + k;
	  list[k][2] = ap;
	  pmp_prot[first + i + k] = prot;
	  pmp_kind[first + i + k] = PG_MAPPED;
	}
      if (!pmp_list (22, list, run))
	return 0;
      i += run;
    }
  return 1;
}

/* Take the memory from pages FIRST..FIRST+N-1; they become KIND
   (PG_RESERVED or PG_FREE).  */
static void
pmp_release (unsigned first, unsigned n, int kind)
{
  unsigned unmap[BATCH][3], give[BATCH][3];
  unsigned i = 0;
  while (i < n)
    {
      unsigned nu = 0, ng = 0;
      while (i < n && ng < BATCH)
	{
	  int was = pmp_kind[first + i];
	  if (was == PG_MAPPED)
	    {
	      unmap[nu][0] = first + i;
	      unmap[nu][1] = (unsigned) -1;
	      unmap[nu][2] = 0;
	      nu++;
	    }
	  if (was == PG_MAPPED || was == PG_HIDDEN)
	    {
	      give[ng][0] = first + i;
	      give[ng][1] = (unsigned) -1;
	      give[ng][2] = 0;
	      ng++;
	    }
	  pmp_kind[first + i] = kind;
	  pmp_prot[first + i] = PROT_NONE;
	  i++;
	}
      /* Unmap (22, page -1), then give the pages back (21, page -1).  */
      if (nu)
	pmp_list (22, unmap, nu);
      if (ng)
	pmp_list (21, give, ng);
    }
}

/* A free run of N pages, or -1.  */
static int
pmp_find (unsigned n)
{
  unsigned run = 0;
  for (unsigned p = 0; p < pmp_pages; p++)
    {
      run = pmp_kind[p] == PG_FREE ? run + 1 : 0;
      if (run == n)
	return (int) (p + 1 - n);
    }
  return -1;
}

/* mmap for an anonymous private mapping, or (void *) -2 if it isn't
   ours to do (UnixLib then uses ARMEABISupport as before).  */
void *
__pmp_mmap (void *addr, size_t len, int prot, int flags)
{
  if (!(flags & MAP_ANON) || (flags & MAP_SHARED) || !len)
    return (void *) -2;
  if ((flags & MAP_FIXED) && !pmp_holds (addr, len))
    return (void *) -2;
  if (!(flags & MAP_FIXED) && !pmp_open ())
    return (void *) -2;

  unsigned n = (len + PAGE - 1) / PAGE;
  void *result = (void *) -1;
  __pthread_disable_ints ();
  int first;
  if (flags & MAP_FIXED)
    {
      if ((size_t) addr & (PAGE - 1))
	{
	  __pthread_enable_ints ();
	  return (void *) __set_errno (EINVAL);
	}
      first = ((char *) addr - pmp_base) / PAGE;
      /* A new mapping replaces what was there: old contents go.  */
      pmp_release (first, n, PG_RESERVED);
    }
  else
    first = pmp_find (n);
  if (first >= 0)
    {
      for (unsigned k = 0; k < n; k++)
	if (pmp_kind[first + k] == PG_FREE)
	  pmp_kind[first + k] = PG_RESERVED;
      /* PROT_NONE: address space only, no memory behind it.  */
      if (prot == PROT_NONE || pmp_commit (first, n, prot))
	result = pmp_base + (size_t) first * PAGE;
      else
	{
	  pmp_release (first, n, PG_FREE);
	  errno = ENOMEM;
	}
    }
  else
    errno = ENOMEM;
  __pthread_enable_ints ();
  return result;
}

/* munmap, mprotect, madvise, msync, mremap on our mappings: 1 if handled
   (*RESULT set), 0 if not ours.  */
int
__pmp_munmap (void *addr, size_t len, int *result)
{
  if (!pmp_holds (addr, len))
    return 0;
  if ((size_t) addr & (PAGE - 1))
    {
      *result = __set_errno (EINVAL);
      return 1;
    }
  unsigned first = ((char *) addr - pmp_base) / PAGE;
  __pthread_disable_ints ();
  pmp_release (first, (len + PAGE - 1) / PAGE, PG_FREE);
  __pthread_enable_ints ();
  *result = 0;
  return 1;
}

int
__pmp_mprotect (void *addr, size_t len, int prot, int *result)
{
  if (!pmp_holds (addr, len))
    return 0;
  unsigned first = ((char *) addr - pmp_base) / PAGE;
  unsigned n = (len + PAGE - 1) / PAGE;
  __pthread_disable_ints ();
  for (unsigned k = 0; k < n; k++)
    if (pmp_kind[first + k] == PG_FREE)
      {
	__pthread_enable_ints ();
	*result = __set_errno (ENOMEM);
	return 1;
      }
  /* A page with nothing behind it gets memory (zeroed) when it is made
     accessible; one made PROT_NONE keeps its page and its contents.  */
  int ok = 1;
  if (prot == PROT_NONE)
    {
      /* Mapped out, page kept (see the top of this file).  */
      unsigned list[BATCH][3];
      unsigned run = 0;
      for (unsigned k = 0; k < n && ok; k++)
	{
	  if (pmp_kind[first + k] != PG_MAPPED)
	    continue;
	  list[run][0] = first + k;
	  list[run][1] = (unsigned) -1;
	  list[run][2] = 0;
	  pmp_prot[first + k] = PROT_NONE;
	  pmp_kind[first + k] = PG_HIDDEN;
	  if (++run == BATCH)
	    {
	      ok = pmp_list (22, list, run);
	      run = 0;
	    }
	}
      if (ok && run)
	ok = pmp_list (22, list, run);
    }
  else
    ok = pmp_commit (first, n, prot);
  __pthread_enable_ints ();
  *result = ok ? 0 : __set_errno (ENOMEM);
  return 1;
}

int
__pmp_madvise (void *addr, size_t len, int advice, int *result)
{
  if (!pmp_holds (addr, len))
    return 0;
  /* MADV_DONTNEED and the like: the pages are kept (and so are their
     contents).  Linux would hand back zeroed pages on the next touch,
     which needs pages mapped in on demand; nothing in the programs this
     library is for depends on the zeros.  */
  (void) advice;
  *result = 0;
  return 1;
}

int
__pmp_msync (void *addr, size_t len, int *result)
{
  if (!pmp_holds (addr, len))
    return 0;
  *result = 0;			/* nothing to write back */
  return 1;
}

int
__pmp_mremap (void *addr, size_t old_len, size_t new_len, int may_move,
	      void **result)
{
  if (!pmp_holds (addr, old_len))
    return 0;
  if ((size_t) addr & (PAGE - 1) || !new_len)
    {
      *result = (void *) __set_errno (EINVAL);
      return 1;
    }
  unsigned first = ((char *) addr - pmp_base) / PAGE;
  unsigned old_n = (old_len + PAGE - 1) / PAGE;
  unsigned new_n = (new_len + PAGE - 1) / PAGE;
  int prot = pmp_prot[first];
  __pthread_disable_ints ();
  if (new_n <= old_n)
    {
      pmp_release (first + new_n, old_n - new_n, PG_FREE);
      *result = addr;
      __pthread_enable_ints ();
      return 1;
    }
  /* Grow in place if the pages after it are free.  */
  unsigned k = old_n;
  while (k < new_n && first + k < pmp_pages && pmp_kind[first + k] == PG_FREE)
    k++;
  if (k == new_n)
    {
      for (k = old_n; k < new_n; k++)
	pmp_kind[first + k] = PG_RESERVED;
      if (prot == PROT_NONE || pmp_commit (first + old_n, new_n - old_n, prot))
	*result = addr;
      else
	{
	  pmp_release (first + old_n, new_n - old_n, PG_FREE);
	  *result = (void *) __set_errno (ENOMEM);
	}
      __pthread_enable_ints ();
      return 1;
    }
  __pthread_enable_ints ();
  if (!may_move)
    {
      *result = (void *) __set_errno (ENOMEM);
      return 1;
    }
  void *moved = __pmp_mmap (NULL, new_len, prot | PROT_READ | PROT_WRITE,
			    MAP_ANON | MAP_PRIVATE);
  if (moved == (void *) -1 || moved == (void *) -2)
    {
      *result = (void *) __set_errno (ENOMEM);
      return 1;
    }
  memcpy (moved, addr, old_n * PAGE);
  int dummy;
  if (!(prot & PROT_WRITE))
    __pmp_mprotect (moved, new_len, prot, &dummy);
  __pmp_munmap (addr, old_len, &dummy);
  *result = moved;
  return 1;
}

/* At exit (from __munmap_all): the area and its handler go.  */
void
__pmp_mmap_exit (void)
{
  if (pmp_state <= 0)
    return;
  pmp_state = -1;
  /* Removing a PMP releases its pages (OS_DynamicArea 1).  */
  _swix (OS_DynamicArea, _INR (0, 1), 1, pmp_area);
  pmp_area = -1;
  if (pmp_handler)
    _swix (OS_Module, _INR (0, 2), 7, 0, pmp_handler);
  pmp_handler = NULL;
}
