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
   read in, and written back when shared and writable), and (W34)
   MAP_SHARED|MAP_ANON.  Not here (still ARMEABISupport's): shared memory
   between tasks (shm_open; UnixLib's own shared area serves that, W31)
   and ARMEABISupport's own shared files.  Thread stacks are here too (W30,
   pthread/ownstack.c), except the main and signal handler stacks.

   *Set UnixLib$MMap armeabi before a program starts gives the old way, to
   compare.  A program may set its area's largest size with
   `int __unixlib_mmap_area_mb = <megabytes>;' (default 96).

   W34: when the area is full, or a mapping is bigger than it, another
   area is made ("<name> mmap 2", ...: up to PMP_AREAS, each the default
   size or the mapping's, whichever is bigger), instead of going to
   ARMEABISupport.  ARMEABISupport's areas can't be removed once made (its
   handler refuses), so each one a program caused stayed until a restart
   (Octane's zlib test asks for 128 MB at once).  All of ours go when the
   program exits, also after a fatal signal (__exit_status ->
   __dynamic_area_exit -> __munmap_all).  */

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

#define PMP_AREAS 8

struct pmp
{
  int area;
  char *base;
  unsigned pages;		/* logical size in pages */
  unsigned phys_max;		/* the pool's maximum physical size */
  unsigned char *kind;		/* per page: PG_* */
  unsigned char *prot;		/* per page: the PROT_* given */
};

static int pmp_state;		/* 0 not tried, 1 in use, -1 not available */
static struct pmp pmps[PMP_AREAS];
static int pmp_count;
static unsigned pmp_default_pages;
static unsigned *pmp_handler;	/* the areas' handler, in the RMA */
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

/* Another area of at least PAGES pages, or NULL.  */
static struct pmp *
pmp_add (unsigned pages)
{
  if (pmp_count >= PMP_AREAS)
    return NULL;
  if (pages < pmp_default_pages)
    pages = pmp_default_pages;

  /* W37: bookkeeping, two bytes a page, from the RMA, not the heap.
     malloc comes here (sysmalloc -> mmap) when its heap is full; a
     calloc here then went back into malloc -> mmap -> pmp_add until the
     stack overflowed (WebKit 2.52's jsc at ~520 MB on ROL).  The guard
     stops any other way back in: that mmap fails with ENOMEM.  */
  static int adding;
  if (adding)
    return NULL;
  unsigned char *kind;
  if (_swix (OS_Module, _IN (0) | _IN (3) | _OUT (2), 6, pages * 2, &kind))
    return NULL;
  memset (kind, 0, pages * 2);
  adding = 1;

  char name[40];
  if (pmp_count)
    snprintf (name, sizeof (name), "%s %d", pmp_name, pmp_count + 1);
  else
    strcpy (name, pmp_name);

  /* Flags: bit 7 (not draggable), bit 8 (requires specific pages), bit
     20 (physical memory pool).  The area's own access bits (0-3) don't
     matter for a PMP: each page has its own.  */
  int area;
  void *base;
  int max;
  unsigned phys = 256;
  if (_swix (OS_DynamicArea, _INR (0, 9) | _OUT (1) | _OUT (3) | _OUT (5),
	     0, -1, 0, -1, (1 << 7) | (1 << 8) | (1 << 20), pages * PAGE,
	     pmp_handler, 0, name, phys, &area, &base, &max))
    {
      _swix (OS_Module, _INR (0, 2), 7, 0, kind);
      adding = 0;
      return NULL;
    }
  if (!base || (unsigned) max < PAGE)
    {
      _swix (OS_DynamicArea, _INR (0, 1), 1, area);
      _swix (OS_Module, _INR (0, 2), 7, 0, kind);
      adding = 0;
      return NULL;
    }

  struct pmp *a = &pmps[pmp_count++];
  a->area = area;
  a->base = base;
  a->pages = (unsigned) max / PAGE;
  if (a->pages > pages)
    a->pages = pages;
  a->phys_max = phys;
  a->kind = kind;
  a->prot = kind + pages;
  adding = 0;
  return a;
}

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
  pmp_default_pages = mb * (1024 * 1024 / PAGE);

  void *code;
  if (_swix (OS_Module, _IN (0) | _IN (3) | _OUT (2), 6,
	     sizeof (pmp_handler_code), &code))
    return 0;
  memcpy (code, pmp_handler_code, sizeof (pmp_handler_code));
  _swix (OS_SynchroniseCodeAreas, _INR (0, 2), 1, code,
	 (char *) code + sizeof (pmp_handler_code) - 4);
  pmp_handler = code;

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

  if (!pmp_add (pmp_default_pages))
    {
      _swix (OS_Module, _INR (0, 2), 7, 0, code);
      pmp_handler = NULL;
      return 0;
    }
  pmp_state = 1;
  return 1;
}

/* W42: for malloc (stdlib/alloc.c): 1 if anonymous mmap is served from
   this program's own area, so that large blocks can be mapped there and
   given back when freed.  */
int
__pmp_available (void)
{
  __pthread_disable_ints ();
  int ok = pmp_open ();
  __pthread_enable_ints ();
  return ok;
}

/* The area that holds [ADDR, ADDR+LEN), or NULL.  */
static struct pmp *
pmp_holds (const void *addr, size_t len)
{
  if (pmp_state <= 0)
    return NULL;
  const char *p = addr;
  for (int i = 0; i < pmp_count; i++)
    {
      struct pmp *a = &pmps[i];
      char *end = a->base + (size_t) a->pages * PAGE;
      if (p >= a->base && p < end && len <= (size_t) (end - p))
	return a;
    }
  return NULL;
}

int
__pmp_mmap_holds (const void *addr, size_t len)
{
  return pmp_holds (addr, len) != NULL;
}

/* Let page indices up to TOP (exclusive) be used.  */
static int
pmp_grow_phys (struct pmp *a, unsigned top)
{
  if (top <= a->phys_max)
    return 1;
  unsigned want = ((top + 255) & ~255u) - a->phys_max;
  unsigned got = 0;
  _swix (OS_DynamicArea, _INR (0, 2) | _OUT (2), 23, a->area, want, &got);
  a->phys_max += got;
  return top <= a->phys_max;
}

/* Run a page list through OS_DynamicArea REASON (21 or 22).  */
/* The last error from the OS here, for tests and diagnostics.  */
char __pmp_mmap_error[96];

static int
pmp_list (struct pmp *a, int reason, unsigned (*list)[3], unsigned n)
{
  int *at = (int *) list;
  int left = n;
  while (left > 0)
    {
      int *was = at;
      _kernel_oserror *e = _swix (OS_DynamicArea, _INR (0, 3) | _OUTR (2, 3),
				  reason, a->area, at, left, &at, &left);
      if (e)
	{
	  snprintf (__pmp_mmap_error, sizeof (__pmp_mmap_error),
		    "OS_DynamicArea %d, page %d flags &%X: %s", reason, at[0],
		    at[2], e->errmess);
	  return 0;
	}
      /* W47c: no progress on this call (not only the first) ends it; it
	 looped for ever before.  */
      if (left && at == was)
	return 0;
    }
  return 1;
}

/* Give pages FIRST..FIRST+N-1 memory, mapped with PROT, zeroed.  Pages
   already mapped keep their contents and take PROT.  */
static int
pmp_commit (struct pmp *a, unsigned first, unsigned n, int prot)
{
  if (!pmp_grow_phys (a, first + n))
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
	     && (a->kind[first + i + run] == PG_RESERVED
		 || a->kind[first + i + run] == PG_FREE))
	run++;
      if (run)
	{
	  for (unsigned k = 0; k < run; k++)
	    {
	      list[k][0] = first + i + k;
	      list[k][1] = (unsigned) -2;
	      list[k][2] = 0;
	    }
	  if (!pmp_list (a, 21, list, run))
	    return 0;
	  for (unsigned k = 0; k < run; k++)
	    {
	      list[k][0] = first + i + k;
	      list[k][1] = first + i + k;
	      list[k][2] = ap_fill;
	    }
	  if (!pmp_list (a, 22, list, run))
	    return 0;
	  memset (a->base + (size_t) (first + i) * PAGE, 0, run * PAGE);
	  if (ap != ap_fill)
	    {
	      for (unsigned k = 0; k < run; k++)
		list[k][2] = ap;
	      if (!pmp_list (a, 22, list, run))
		return 0;
	    }
	  for (unsigned k = 0; k < run; k++)
	    {
	      a->kind[first + i + k] = PG_MAPPED;
	      a->prot[first + i + k] = prot;
	    }
	  i += run;
	  continue;
	}
      /* A run of pages with memory (mapped, or hidden by PROT_NONE): mapped
	 in with the new access, contents kept.  */
      while (i + run < n && run < BATCH
	     && (a->kind[first + i + run] == PG_MAPPED
		 || a->kind[first + i + run] == PG_HIDDEN))
	run++;
      for (unsigned k = 0; k < run; k++)
	{
	  list[k][0] = first + i + k;
	  list[k][1] = first + i + k;
	  list[k][2] = ap;
	  a->prot[first + i + k] = prot;
	  a->kind[first + i + k] = PG_MAPPED;
	}
      if (!pmp_list (a, 22, list, run))
	return 0;
      i += run;
    }
  return 1;
}

/* Take the memory from pages FIRST..FIRST+N-1; they become KIND
   (PG_RESERVED or PG_FREE).  */
static void
pmp_release (struct pmp *a, unsigned first, unsigned n, int kind)
{
  unsigned unmap[BATCH][3], give[BATCH][3];
  unsigned i = 0;
  while (i < n)
    {
      unsigned nu = 0, ng = 0;
      while (i < n && ng < BATCH)
	{
	  int was = a->kind[first + i];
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
	  a->kind[first + i] = kind;
	  a->prot[first + i] = PROT_NONE;
	  i++;
	}
      /* Unmap (22, page -1), then give the pages back (21, page -1).  */
      if (nu)
	pmp_list (a, 22, unmap, nu);
      if (ng)
	pmp_list (a, 21, give, ng);
    }
}

/* A free run of N pages, or -1.  */
static int
pmp_find (struct pmp *a, unsigned n)
{
  unsigned run = 0;
  for (unsigned p = 0; p < a->pages; p++)
    {
      run = a->kind[p] == PG_FREE ? run + 1 : 0;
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
  /* W34: MAP_SHARED|MAP_ANON too.  Nothing else can reach an anonymous
     mapping (there is no descriptor to open it by, and RISC OS has no
     fork that would share it), so it is the same as a private one here;
     in ARMEABISupport it left a "mmap#N" area behind for good.  */
  if (!(flags & MAP_ANON) || !len)
    return (void *) -2;
  flags &= ~MAP_SHARED;
  struct pmp *a = NULL;
  if ((flags & MAP_FIXED) && !(a = pmp_holds (addr, len)))
    return (void *) -2;
  if (!(flags & MAP_FIXED) && !pmp_open ())
    return (void *) -2;

  unsigned n = (len + PAGE - 1) / PAGE;
  void *result = (void *) -1;
  __pthread_disable_ints ();
  int first = -1;
  if (flags & MAP_FIXED)
    {
      if ((size_t) addr & (PAGE - 1))
	{
	  __pthread_enable_ints ();
	  return (void *) __set_errno (EINVAL);
	}
      first = ((char *) addr - a->base) / PAGE;
      /* A new mapping replaces what was there: old contents go.  */
      pmp_release (a, first, n, PG_RESERVED);
    }
  else
    {
      for (int i = 0; i < pmp_count && first < 0; i++)
	{
	  a = &pmps[i];
	  first = pmp_find (a, n);
	}
      /* W34: full, or bigger than an area: another area.  */
      if (first < 0 && (a = pmp_add (n + 256)) != NULL)
	first = pmp_find (a, n);
    }
  if (first >= 0)
    {
      for (unsigned k = 0; k < n; k++)
	if (a->kind[first + k] == PG_FREE)
	  a->kind[first + k] = PG_RESERVED;
      /* PROT_NONE: address space only, no memory behind it.  */
      if (prot == PROT_NONE || pmp_commit (a, first, n, prot))
	result = a->base + (size_t) first * PAGE;
      else
	{
	  pmp_release (a, first, n, PG_FREE);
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
  struct pmp *a = pmp_holds (addr, len);
  if (!a)
    return 0;
  if ((size_t) addr & (PAGE - 1))
    {
      *result = __set_errno (EINVAL);
      return 1;
    }
  unsigned first = ((char *) addr - a->base) / PAGE;
  __pthread_disable_ints ();
  pmp_release (a, first, (len + PAGE - 1) / PAGE, PG_FREE);
  __pthread_enable_ints ();
  *result = 0;
  return 1;
}

int
__pmp_mprotect (void *addr, size_t len, int prot, int *result)
{
  struct pmp *a = pmp_holds (addr, len);
  if (!a)
    return 0;
  unsigned first = ((char *) addr - a->base) / PAGE;
  unsigned n = (len + PAGE - 1) / PAGE;
  __pthread_disable_ints ();
  for (unsigned k = 0; k < n; k++)
    if (a->kind[first + k] == PG_FREE)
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
	  if (a->kind[first + k] != PG_MAPPED)
	    continue;
	  list[run][0] = first + k;
	  list[run][1] = (unsigned) -1;
	  list[run][2] = 0;
	  a->prot[first + k] = PROT_NONE;
	  a->kind[first + k] = PG_HIDDEN;
	  if (++run == BATCH)
	    {
	      ok = pmp_list (a, 22, list, run);
	      run = 0;
	    }
	}
      if (ok && run)
	ok = pmp_list (a, 22, list, run);
    }
  else
    ok = pmp_commit (a, first, n, prot);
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
  struct pmp *a = pmp_holds (addr, old_len);
  if (!a)
    return 0;
  if ((size_t) addr & (PAGE - 1) || !new_len)
    {
      *result = (void *) __set_errno (EINVAL);
      return 1;
    }
  unsigned first = ((char *) addr - a->base) / PAGE;
  unsigned old_n = (old_len + PAGE - 1) / PAGE;
  unsigned new_n = (new_len + PAGE - 1) / PAGE;
  int prot = a->prot[first];
  __pthread_disable_ints ();
  if (new_n <= old_n)
    {
      pmp_release (a, first + new_n, old_n - new_n, PG_FREE);
      *result = addr;
      __pthread_enable_ints ();
      return 1;
    }
  /* Grow in place if the pages after it are free.  */
  unsigned k = old_n;
  while (k < new_n && first + k < a->pages && a->kind[first + k] == PG_FREE)
    k++;
  if (k == new_n)
    {
      for (k = old_n; k < new_n; k++)
	a->kind[first + k] = PG_RESERVED;
      if (prot == PROT_NONE || pmp_commit (a, first + old_n, new_n - old_n, prot))
	*result = addr;
      else
	{
	  pmp_release (a, first + old_n, new_n - old_n, PG_FREE);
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

/* At exit (from __munmap_all, also after a fatal signal): the areas and
   their handler go.  */
void
__pmp_mmap_exit (void)
{
  if (pmp_state <= 0)
    return;
  pmp_state = -1;
  /* W36: every page is mapped out and given back (OS_DynamicArea 22 and
     21, page -1), and the pool's size taken back to 0 (23), before the
     area is removed.  Removing a PMP that still had pages didn't give
     them back on RISC OS on Linux (ROM 5.31-30): each run of a program
     lost all the memory its mappings held (a Pi went from 784 MB free to
     2 MB in a few runs of a test claiming 340 MB).  */
  for (int i = 0; i < pmp_count; i++)
    {
      extern void __unixlib_exit_trace (const char *, int);	/* W47 temporary */
      struct pmp *a = &pmps[i];
      __unixlib_exit_trace ("pmp release, pages", (int) a->pages);
      pmp_release (a, 0, a->pages, PG_FREE);
      __unixlib_exit_trace ("pmp shrink, phys_max", (int) a->phys_max);
      if (a->phys_max)
	_swix (OS_DynamicArea, _INR (0, 2), 23, a->area, -(int) a->phys_max);
      __unixlib_exit_trace ("pmp remove area", a->area);
      _swix (OS_DynamicArea, _INR (0, 1), 1, a->area);
      _swix (OS_Module, _INR (0, 2), 7, 0, a->kind);
      a->kind = a->prot = NULL;
    }
  pmp_count = 0;
  if (pmp_handler)
    _swix (OS_Module, _INR (0, 2), 7, 0, pmp_handler);
  pmp_handler = NULL;
}
