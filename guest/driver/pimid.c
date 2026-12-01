// SPDX-License-Identifier: GPL-2.0
/*
 * pimid: the Linux driver of PIMID's PE device (QEMU's pimid-pe PCI device),
 * the character device /dev/pimid0 (interface: pimid.h).
 *
 * Every open file may hold one context. A context owns a fixed, contiguous
 * set of the device's PEs from its creation to its destruction (a static
 * partition: contexts never share a PE), so several processes use the device
 * at once, each seeing only its own PEs. A context belongs to the process
 * that created it: only that process (its memory map) launches, waits and
 * destroys; when it closes the file, execs or exits, a running launch is
 * aborted first.
 *
 * A launch runs PEs in the creating process's address space: the driver gives
 * the device the process's page-table root and the launch's declared ranges,
 * and the device confines the PEs to them (an access outside them ends the
 * launch with a page fault). For the launch's duration the driver
 * - holds the address space (mmget), so it cannot be torn down under the PEs;
 * - pins the declared ranges (FOLL_PIN; a "present" range pins the pages
 *   present now, hugetlb pages included), charged to the process's locked
 *   memory (RLIMIT_MEMLOCK, unless it may lock memory without limit). The pins
 *   are a cache, as GPU and RDMA drivers keep: they stay after the launch, and
 *   a later launch that declares the same range (start, end, write) reuses
 *   them without walking it again; a range the kernel invalidated meanwhile
 *   (the MMU notifier below), and a range the launch no longer declares, is
 *   unpinned and pinned afresh. The context's destruction, and its owner's
 *   close, exec or exit, unpin everything. A range declared "not pinned"
 *   (PIMID_RANGE_NOPIN) is in the device's ranges but is not pinned;
 * - and has the PEs drop their translations whenever the kernel invalidates
 *   the process's TLB entries (an MMU notifier, arch_invalidate_secondary_tlbs:
 *   munmap, mprotect, fork's write protection, migration, reclaim), before the
 *   kernel frees or reuses a frame.
 * A page that is declared and present but not pinned is therefore safe: the
 * PEs reach memory only through the process's page table, and the notifier
 * makes them drop a translation before its frame can be freed or reused, so a
 * PE never reaches a frame the process no longer owns, pinned or not. A pin
 * keeps a page where it is while a launch runs (in pin mode a PE does not
 * fault on it) and saves a later launch the walk; that is all it adds. If the
 * kernel takes an unpinned page away, the PE's next access to it faults, as
 * on any page that is not present: in pin mode the fault ends the launch, in
 * replay mode the driver brings the page back. The pages of local memory are
 * the driver's own (on no LRU list): the kernel never reclaims or migrates
 * them, so they go only with their mapping, after the notifier has run.
 * The device signals the end of a launch with its MSI-X vectors (contexts
 * share them when there are more contexts than vectors) or the shared INTx
 * line; WAIT sleeps on it, or polls the device when asked to. ABORT stops a
 * launch. The first PE that faults ends the launch: the device aborts the
 * others.
 *
 * A device in replay mode (its configuration's faults: replay) stalls a PE that
 * faults on a page of its declared ranges, records the fault in the context's
 * fault ring and raises the context's interrupt. The driver then resolves the
 * fault in the creating process's address space (pin_user_pages_remote on its
 * mm; the page stays pinned until the launch ends, as the declared ones),
 * places the page on the device's memory node when the device asks for it,
 * and tells the device to replay: the PE runs the access again. A fault no
 * mapping allows (no VMA, or an access its protection forbids) is cancelled
 * and ends the launch with the fault reported, as without replay. The service
 * runs in a work item, or in WAIT itself when WAIT polls.
 *
 * Local memory (LOCAL, then mmap): pages of the guest's device memory node
 * (the first node without CPUs) in the placement units of chosen PEs. The node
 * is laid out unit by unit (unit_pages pages each, from its first page), so a
 * page's unit is its frame's offset in the node over unit_pages. At the probe
 * every unit's pool takes up to a quarter of the unit (16 MiB at most) from
 * the page allocator; a fault takes a page from the pool of a unit of the PE
 * the mapping wants, the PE's own unit (its first) first and the next when
 * that pool is empty (else, the PE's pools empty, a page of the node
 * elsewhere), and a released mapping's pages go back to their pools.
 *
 * The device's launch model (its configuration; QUERY's launch_mode):
 * - driver: the above; every launch is a LAUNCH system call.
 * - user_ring: each context also gets a command ring (one page of coherent
 *   memory) and its own doorbell page (a page of the device's BAR 4), both
 *   given to the device and mapped into the creating process once, when the
 *   context is made (mmap at PIMID_MAP_RING and PIMID_MAP_DOORBELL). The
 *   process then launches with no system call: it writes a command into the
 *   ring and its count to the doorbell; the device runs the command's PEs on
 *   the process's page table and on the ranges the context's last LAUNCH
 *   (PIN_ONLY included) declared and pinned, and writes the completion record
 *   at the start of the ring page. The MMU notifier works as for a LAUNCH;
 *   the address space's release aborts a running ring launch first. With the
 *   device's ring interrupt (or a command's PIMID_RING_CMD_IRQ) a completion
 *   also raises the context's vector, and RING_WAIT sleeps on it.
 * - resident: launches are LAUNCH system calls as with the driver model; the
 *   library keeps one long launch per process (a team of PEs) and hands it
 *   its later launches in memory.
 */
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/mm.h>
#include <linux/sched/mm.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/interrupt.h>
#include <linux/wait.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/bitmap.h>
#include <linux/dma-mapping.h>
#include <linux/nodemask.h>
#include <linux/topology.h>
#include <linux/io-64-nonatomic-lo-hi.h>
#include <linux/pagewalk.h>
#include <linux/huge_mm.h>
#include <linux/hugetlb.h>
#include <linux/mempolicy.h>
#include <linux/workqueue.h>
#include <linux/mmu_notifier.h>
#include <linux/sort.h>
#include <linux/compat.h>
#include <linux/xarray.h>
#include <linux/kref.h>
#include <linux/highmem.h>
#include <linux/migrate.h>
#include <linux/mm_inline.h>
#include <linux/swap.h>
#include <linux/vmstat.h>
#include <linux/delay.h>
#include <asm/pgtable.h>
#include <asm/cpufeature.h>
#include <asm/trap_pf.h>

#include "pimid.h"
#include "pimid_pe_regs.h"

#define PIMID_NAME "pimid"

/* a declared range's pinned pages (FOLL_PIN), kept across launches (the pin cache) */
struct pimid_pin {
	struct page **pages;
	unsigned long n;
	bool dirty;
	unsigned long start, end;       /* the range, page aligned */
	unsigned int flags;             /* PIMID_RANGE_WRITE | PIMID_RANGE_PRESENT */
	bool used;                      /* declared by the launch being set up */
};

struct pimid_dev;

struct pimid_ctx {
	struct pimid_dev *dev;
	unsigned int id;
	bool used;
	unsigned int pe_first, pe_count;
	struct mm_struct *mm;           /* the process that created it (mmgrab) */
	pid_t owner_tgid;
	struct mmu_notifier mn;         /* its PEs drop their translations when the kernel invalidates the mm's */
	bool mn_on;
	bool mm_held;                   /* mmget for the launch in progress */
	struct pimid_pe_desc *desc;     /* the launch descriptor (coherent memory) */
	dma_addr_t desc_dma;
	struct pimid_pe_range *dranges; /* the launch's declared ranges, for the device (coherent memory) */
	dma_addr_t dranges_dma;
	wait_queue_head_t wq;
	spinlock_t slock;               /* ended and result, between the interrupt and WAIT */
	bool running;                   /* launched and not yet waited for */
	bool ended;                     /* the device reported the end */
	struct pimid_wait_req result;
	struct pimid_pin *pins;         /* the pin cache */
	unsigned int n_pins, pins_cap;
	u64 pinned_pages;               /* pages the launch holds (cached or new) */
	spinlock_t inval_lock;
	unsigned long inval_lo, inval_hi;       /* what the kernel invalidated since the last launch (lo >= hi: none) */
	u64 cache_hits, cache_misses;   /* over the context's life */
	u64 prepins;                    /* ranges pinned by PIN, before a launch, over the context's life */
	u32 launch_hits, launch_misses; /* the launch in progress */
	unsigned long locked;           /* pages charged to the mm's locked memory */
	unsigned long lock_limit;       /* the creating process's RLIMIT_MEMLOCK in pages, ULONG_MAX: none */
	u64 flushes;
	/* replay mode: the fault ring, the service, and the pages faulted in for the launch */
	struct pimid_pe_fault_rec *ring;
	dma_addr_t ring_dma;
	u32 ring_size, fault_get;
	struct work_struct fault_work;
	struct mutex fault_lock;        /* one service at a time */
	struct page **fpages;
	unsigned long n_fpages, fpages_cap;
	u32 faults, faults_on_node;
	/* user ring: the ring page (coherent memory, kept for the device's lifetime, reused by later contexts) */
	struct pimid_pe_ring_done *uring;
	dma_addr_t uring_dma;
	bool uring_on;                  /* this context's ring is given to the device */
};

struct pimid_dev {
	struct pci_dev *pdev;
	void __iomem *regs;
	unsigned int num_pes, num_ctx, version, placement, units, pes_per_unit;
	int nvec;
	bool ranges_ok, flush_ok;       /* the device enforces declared ranges; it has FLUSH */
	bool replay, place;             /* the device's fault mode */
	u32 launch_mode;                /* PIMID_LAUNCH_* (pimid.h) */
	resource_size_t db_phys;        /* user ring: BAR 4, a doorbell page per context */
	int dev_node;                   /* the device's memory node (the first without CPUs), NUMA_NO_NODE: none */
	struct mempolicy dev_pol;       /* "preferred: dev_node", for the pages a fault brings in */
	struct mutex lock;              /* the contexts and the PEs they own */
	unsigned long *pe_used;
	struct pimid_ctx *ctx;          /* num_ctx of them */
	struct pimid_vec *vec;          /* nvec of them (MSI-X) */
	/* local memory */
	int node1;                      /* the device memory node, -1 without one */
	unsigned long n1_pfn;           /* its first frame */
	unsigned int unit_pages;        /* pages per unit (0: the layout is not known) */
	struct mutex pool_lock;
	struct pimid_unitpool *pool;    /* units of them: free blocks of the node, by unit */
	struct list_head pool_other;    /* pages of the node outside the units */
	unsigned long harvested;        /* pages the pools took at the start */
	unsigned long fallback;         /* local pages that came from outside their PE's units */
	struct miscdevice misc;
};

/* an MSI-X vector: contexts v, v + nvec, v + 2 * nvec, ... signal it */
struct pimid_vec {
	struct pimid_dev *dev;
	unsigned int v;
};

struct pimid_file {
	struct mutex lock;              /* one call at a time on a file */
	struct pimid_ctx *ctx;
	spinlock_t local_lock;          /* local, local_set (mmap runs with the mm locked: not under lock) */
	struct pimid_local_req local;   /* LOCAL: for the next mmap */
	bool local_set;
};

/* a unit's free memory: blocks of the node (head pages, order in page_private), and the block being handed out */
struct pimid_unitpool {
	struct list_head blocks;
	struct page *cur;
	unsigned int next, n;
	unsigned long pages;            /* free pages held (blocks and the rest of cur) */
};

/* a local-memory mapping: its pages by page offset */
struct pimid_map {
	struct kref ref;
	struct pimid_dev *dev;
	unsigned int pe_first;
	unsigned long slot_pages;
	struct mutex lock;
	struct xarray pages;
};

static struct pimid_dev *pimid_dev;

static u64 pimid_user_pgd_pa(struct mm_struct *mm);

static void __iomem *creg(struct pimid_ctx *c, unsigned int off)
{
	return c->dev->regs + PIMID_PE_CTX_BASE + c->id * PIMID_PE_CTX_STRIDE + off;
}

/* the device reported the launch's end: take its result and acknowledge it (slock held) */
static bool pimid_collect(struct pimid_ctx *c)
{
	u32 st, state;

	if (c->ended)
		return true;
	st = readl(creg(c, PIMID_PE_CTX_STATUS));
	state = st & 0xff;
	if (state < PIMID_ST_DONE)
		return false;
	memset(&c->result, 0, sizeof(c->result));
	c->result.status = state;
	c->result.reason = (st >> 8) & 0xff;
	c->result.seq = readl(creg(c, PIMID_PE_CTX_SEQ));
	if (state == PIMID_ST_FAULT) {
		c->result.fault_pe = readl(creg(c, PIMID_PE_CTX_FAULT_PE));
		c->result.fault_vector = readl(creg(c, PIMID_PE_CTX_FAULT_VECTOR));
		c->result.fault_error = readl(creg(c, PIMID_PE_CTX_FAULT_ERROR));
		c->result.fault_addr = lo_hi_readq(creg(c, PIMID_PE_CTX_FAULT_ADDR));
		c->result.fault_rip = lo_hi_readq(creg(c, PIMID_PE_CTX_FAULT_RIP));
	}
	writel(1, creg(c, PIMID_PE_CTX_ACK));
	WRITE_ONCE(c->ended, true);
	return true;
}

/* user ring: the device runs a launch of the context's ring */
static bool pimid_ring_running(struct pimid_ctx *c)
{
	return READ_ONCE(c->uring_on) && (readl(creg(c, PIMID_PE_CTX_STATUS)) & 0xff) == PIMID_ST_RUNNING;
}

static void pimid_check_ctx(struct pimid_ctx *c)
{
	unsigned long fl;
	bool woke = false;

	spin_lock_irqsave(&c->slock, fl);
	if (c->running && !c->ended)
		woke = pimid_collect(c);
	spin_unlock_irqrestore(&c->slock, fl);
	if (woke)
		wake_up(&c->wq);
	/* replay mode: fault records the service has not read */
	else if (c->dev->replay && c->ring && READ_ONCE(c->running) && !READ_ONCE(c->ended) &&
		 readl(creg(c, PIMID_PE_CTX_FAULT_PUT)) != READ_ONCE(c->fault_get))
		queue_work(system_highpri_wq, &c->fault_work);
	/* user ring: a completion record (RING_WAIT reads it) */
	if (READ_ONCE(c->uring_on))
		wake_up(&c->wq);
}

static irqreturn_t pimid_irq_vec(int irq, void *data)
{
	struct pimid_vec *pv = data;
	struct pimid_dev *d = pv->dev;
	unsigned int i;

	for (i = pv->v; i < d->num_ctx; i += d->nvec)
		pimid_check_ctx(&d->ctx[i]);
	return IRQ_HANDLED;
}

static irqreturn_t pimid_irq_shared(int irq, void *data)
{
	struct pimid_dev *d = data;
	unsigned int i;

	for (i = 0; i < d->num_ctx; i++)
		pimid_check_ctx(&d->ctx[i]);
	return IRQ_HANDLED;
}

/* ---- the PEs' translations follow the mm's (MMU notifier) ---- */

/* the launch's running PEs drop their translations; returns when every one has (or the launch has ended) */
static void pimid_pe_flush(struct pimid_ctx *c)
{
	writel(1, creg(c, PIMID_PE_CTX_FLUSH));
	while (readl(creg(c, PIMID_PE_CTX_FLUSH_PEND)))
		cpu_relax();
	c->flushes++;
}

/* called by the architecture's TLB flush of the mm, after the page table changed and before a frame is freed */
static void pimid_mn_invalidate(struct mmu_notifier *mn, struct mm_struct *mm, unsigned long start,
				unsigned long end)
{
	struct pimid_ctx *c = container_of(mn, struct pimid_ctx, mn);
	unsigned long fl;

	spin_lock_irqsave(&c->inval_lock, fl);      /* the pin cache drops these ranges at the next launch */
	if (c->inval_lo >= c->inval_hi) {
		c->inval_lo = start;
		c->inval_hi = end;
	} else {
		c->inval_lo = min(c->inval_lo, start);
		c->inval_hi = max(c->inval_hi, end);
	}
	spin_unlock_irqrestore(&c->inval_lock, fl);
	if (((READ_ONCE(c->running) && !READ_ONCE(c->ended)) || pimid_ring_running(c)) && c->dev->flush_ok)
		pimid_pe_flush(c);
}

/* the address space goes away (exit_mmap): a launch still running is aborted first (a backstop: a running launch
 * holds the mm, so this finds none in normal use) */
static void pimid_mn_release(struct mmu_notifier *mn, struct mm_struct *mm)
{
	struct pimid_ctx *c = container_of(mn, struct pimid_ctx, mn);

	if (pimid_ring_running(c)) {    /* user ring: its launch ends before the page tables go */
		writel(PIMID_PE_DB_ABORT, creg(c, PIMID_PE_CTX_DOORBELL));
		while (pimid_ring_running(c))
			cpu_relax();
	}
	if (!READ_ONCE(c->running) || READ_ONCE(c->ended))
		return;
	writel(PIMID_PE_DB_ABORT, creg(c, PIMID_PE_CTX_DOORBELL));
	while (!READ_ONCE(c->ended)) {
		pimid_check_ctx(c);
		cpu_relax();
	}
}

static const struct mmu_notifier_ops pimid_mn_ops = {
	.release = pimid_mn_release,
	.arch_invalidate_secondary_tlbs = pimid_mn_invalidate,
};

/* ---- pinning ---- */

/* the most pages one launch pins: the machine's memory */
static unsigned long pimid_pin_cap(void)
{
	return totalram_pages();
}

/* pages charged to the mm's locked memory, within the creating process's limit (the mmap lock is taken here) */
static int pimid_charge(struct pimid_ctx *c, unsigned long pages)
{
	int ret;

	if (!pages)
		return 0;
	mmap_write_lock(c->mm);
	if (c->lock_limit != ULONG_MAX && c->mm->locked_vm + pages > c->lock_limit)
		ret = -ENOMEM;
	else
		ret = __account_locked_vm(c->mm, pages, true, current, true);
	mmap_write_unlock(c->mm);
	if (!ret)
		c->locked += pages;
	return ret;
}

static void pimid_uncharge(struct pimid_ctx *c, unsigned long pages)
{
	pages = min(pages, c->locked);
	if (pages) {
		account_locked_vm(c->mm, pages, false);
		c->locked -= pages;
	}
}

/* one cached range: unpinned and uncharged */
static void pimid_pin_release(struct pimid_ctx *c, struct pimid_pin *p)
{
	if (p->pages) {
		unpin_user_pages_dirty_lock(p->pages, p->n, p->dirty);
		kvfree(p->pages);
		pimid_uncharge(c, p->n);
	}
	p->pages = NULL;
	p->n = 0;
}

/* the launch's own pins: the pages its replayed faults brought in */
static void pimid_unpin_faults(struct pimid_ctx *c)
{
	if (c->fpages) {
		unpin_user_pages_dirty_lock(c->fpages, c->n_fpages, true);
		kvfree(c->fpages);
		pimid_uncharge(c, c->n_fpages);
		c->fpages = NULL;
		c->n_fpages = c->fpages_cap = 0;
	}
}

/* the whole pin cache goes */
static void pimid_unpin(struct pimid_ctx *c)
{
	unsigned int i;

	for (i = 0; i < c->n_pins; i++)
		pimid_pin_release(c, &c->pins[i]);
	kvfree(c->pins);
	c->pins = NULL;
	c->n_pins = c->pins_cap = 0;
	c->pinned_pages = 0;
	pimid_unpin_faults(c);
}

/*
 * The present pages of a range, found by a walk of the page table (the walk skips what no table maps, so a large
 * reservation with few pages in it costs what is mapped, not its size), as runs of consecutive pages: counted first
 * (start == NULL), then recorded, then pinned. Transparent and hugetlb huge pages count as their 4 KiB pages.
 */
struct pimid_walk {
	unsigned long *start, *len;     /* the runs (len in pages) */
	unsigned long n, cap, last;     /* last: the end of the last run noted */
	unsigned long pages;
};

static void pimid_walk_note(struct pimid_walk *w, unsigned long addr, unsigned long npages)
{
	if (w->n && w->last == addr) {
		if (w->start)
			w->len[w->n - 1] += npages;
	} else {
		if (w->start) {
			if (w->n >= w->cap)
				return;
			w->start[w->n] = addr;
			w->len[w->n] = npages;
		}
		w->n++;
	}
	w->last = addr + (npages << PAGE_SHIFT);
	w->pages += npages;
}

static int pimid_walk_pmd(pmd_t *pmd, unsigned long addr, unsigned long next, struct mm_walk *walk)
{
	spinlock_t *ptl = pmd_trans_huge_lock(pmd, walk->vma);

	if (!ptl)
		return 0;       /* not a huge page: its entries come to pimid_walk_pte */
	if (pmd_present(*pmd))
		pimid_walk_note(walk->private, addr, (next - addr) >> PAGE_SHIFT);
	spin_unlock(ptl);
	walk->action = ACTION_CONTINUE;
	return 0;
}

static int pimid_walk_pte(pte_t *pte, unsigned long addr, unsigned long next, struct mm_walk *walk)
{
	pte_t e = ptep_get(pte);

	if (pte_present(e) && vm_normal_page(walk->vma, addr, e))
		pimid_walk_note(walk->private, addr, 1);
	return 0;
}

#ifdef CONFIG_HUGETLB_PAGE
static int pimid_walk_hugetlb(pte_t *pte, unsigned long hmask, unsigned long addr, unsigned long next,
			      struct mm_walk *walk)
{
	if (pte_present(huge_ptep_get(pte)))
		pimid_walk_note(walk->private, addr, (next - addr) >> PAGE_SHIFT);
	return 0;
}
#endif

static const struct mm_walk_ops pimid_walk_ops = {
	.pmd_entry = pimid_walk_pmd,
	.pte_entry = pimid_walk_pte,
#ifdef CONFIG_HUGETLB_PAGE
	.hugetlb_entry = pimid_walk_hugetlb,
#endif
	.walk_lock = PGWALK_RDLOCK,
};

static int pimid_pin_present(struct pimid_ctx *c, unsigned long start, unsigned long end, unsigned int flags,
			     struct pimid_pin *p)
{
	struct mm_struct *mm = c->mm;
	struct pimid_walk w = { NULL, NULL, 0, 0, 0, 0 };
	unsigned long i, got = 0, cap;
	int ret = 0;

	mmap_read_lock(mm);
	walk_page_range(mm, start, end, &pimid_walk_ops, &w);
	if (!w.n)
		goto out;
	cap = w.pages;
	if (c->pinned_pages + cap > pimid_pin_cap()) {
		ret = -E2BIG;
		goto out;
	}
	w.cap = w.n;
	w.start = kvmalloc_array(w.cap, sizeof(unsigned long), GFP_KERNEL_ACCOUNT | __GFP_NOWARN);
	w.len = kvmalloc_array(w.cap, sizeof(unsigned long), GFP_KERNEL_ACCOUNT | __GFP_NOWARN);
	p->pages = kvmalloc_array(cap, sizeof(struct page *), GFP_KERNEL_ACCOUNT | __GFP_NOWARN);
	if (!w.start || !w.len || !p->pages) {
		ret = -ENOMEM;
		goto out;
	}
	w.n = w.pages = w.last = 0;
	walk_page_range(mm, start, end, &pimid_walk_ops, &w);   /* the same lock section: at most the counted runs */
	for (i = 0; i < w.n && i < w.cap && got < cap; i++) {
		unsigned long done = 0, want = min(w.len[i], cap - got);

		while (done < want) {
			long k = pin_user_pages_remote(mm, w.start[i] + (done << PAGE_SHIFT),
						       min(want - done, 1024UL), flags, p->pages + got, NULL);

			if (k <= 0) {
				ret = k ? (int)k : -EFAULT;
				goto out;
			}
			got += k;
			done += k;
		}
	}
out:
	mmap_read_unlock(mm);
	kvfree(w.start);
	kvfree(w.len);
	if (ret) {
		if (p->pages)
			unpin_user_pages(p->pages, got);
		kvfree(p->pages);
		p->pages = NULL;
		return ret;
	}
	p->n = got;
	p->dirty = flags & FOLL_WRITE;
	return 0;
}

static int pimid_pin_range(struct pimid_ctx *c, const struct pimid_range *r, struct pimid_pin *p)
{
	unsigned long start = r->addr & PAGE_MASK;
	unsigned long end = PAGE_ALIGN(r->addr + r->len);
	unsigned long n, got = 0;
	unsigned int flags = (r->flags & PIMID_RANGE_WRITE) ? FOLL_WRITE : 0;

	if (!r->len)
		return 0;
	if (r->addr + r->len < r->addr || end <= start || end > TASK_SIZE_MAX)
		return -EINVAL;
	if (r->flags & PIMID_RANGE_PRESENT)     /* the pages present now; a missing page stays missing */
		return pimid_pin_present(c, start, end, flags, p);
	n = (end - start) >> PAGE_SHIFT;
	if (c->pinned_pages + n > pimid_pin_cap())
		return -E2BIG;
	p->pages = kvmalloc_array(n, sizeof(struct page *), GFP_KERNEL_ACCOUNT | __GFP_NOWARN);
	if (!p->pages)
		return -ENOMEM;
	while (got < n) {
		int want = (int)min_t(unsigned long, n - got, 1024);
		int k = pin_user_pages_fast(start + (got << PAGE_SHIFT), want, flags, p->pages + got);

		if (k <= 0) {
			unpin_user_pages(p->pages, got);
			kvfree(p->pages);
			p->pages = NULL;
			return k ? k : -EFAULT;
		}
		got += k;
	}
	p->n = got;
	p->dirty = flags & FOLL_WRITE;
	return 0;
}

static const struct vm_operations_struct pimid_map_ops;

/* the creating process's private mappings now, as "present" ranges (PIMID_LAUNCH_MAPPED): what /proc/self/maps lists
 * with 'p', readable or writable, without the kernel's special mappings (vDSO, vvar) and I/O mappings; and its
 * mappings of this device (PE-local memory: LOCAL, then mmap), also as "present" ranges */
static int pimid_mapped_ranges(struct mm_struct *mm, struct pimid_range **out, unsigned int *n_out)
{
	struct vm_area_struct *vma;
	struct pimid_range *v;
	unsigned int n = 0, cap;
	VMA_ITERATOR(vmi, mm, 0);

	mmap_read_lock(mm);
	cap = mm->map_count;
	v = kvmalloc_array(max(cap, 1U), sizeof(*v), GFP_KERNEL_ACCOUNT | __GFP_NOWARN);
	if (!v) {
		mmap_read_unlock(mm);
		return -ENOMEM;
	}
	for_each_vma(vmi, vma) {
		if (n >= cap)
			break;
		if (vma->vm_ops == &pimid_map_ops) {    /* PE-local memory */
			v[n].addr = vma->vm_start;
			v[n].len = vma->vm_end - vma->vm_start;
			v[n].flags = PIMID_RANGE_PRESENT | ((vma->vm_flags & VM_WRITE) ? PIMID_RANGE_WRITE : 0);
			v[n].reserved = 0;
			n++;
			continue;
		}
		if (vma->vm_flags & (VM_MAYSHARE | VM_IO | VM_PFNMAP))
			continue;
		if (!(vma->vm_flags & (VM_READ | VM_WRITE)))
			continue;
		if (!vma->vm_file && vma->vm_ops)
			continue;
		v[n].addr = vma->vm_start;
		v[n].len = vma->vm_end - vma->vm_start;
		v[n].flags = PIMID_RANGE_PRESENT | ((vma->vm_flags & VM_WRITE) ? PIMID_RANGE_WRITE : 0);
		v[n].reserved = 0;
		n++;
	}
	mmap_read_unlock(mm);
	*out = v;
	*n_out = n;
	return 0;
}

struct pimid_span {
	u64 start, end;
};

static int pimid_cmp_range(const void *a, const void *b)
{
	const struct pimid_span *x = a, *y = b;

	return x->start < y->start ? -1 : x->start > y->start;
}

/* the device's copy of the declared ranges: page aligned, sorted, overlaps and neighbours merged; their count */
static int pimid_device_ranges(struct pimid_ctx *c, const struct pimid_range *r, unsigned int n,
			       const struct pimid_range *m, unsigned int nm)
{
	struct pimid_span *v;
	unsigned int i, k = 0, out = 0;

	v = kvmalloc_array(n + nm + 1, sizeof(*v), GFP_KERNEL | __GFP_NOWARN);
	if (!v)
		return -ENOMEM;
	for (i = 0; i < n + nm; i++) {
		const struct pimid_range *x = i < n ? &r[i] : &m[i - n];

		if (!x->len)
			continue;
		v[k].start = x->addr & PAGE_MASK;
		v[k].end = PAGE_ALIGN(x->addr + x->len);
		k++;
	}
	sort(v, k, sizeof(*v), pimid_cmp_range, NULL);
	for (i = 0; i < k; i++) {
		if (out && v[i].start <= v[out - 1].end) {
			if (v[i].end > v[out - 1].end)
				v[out - 1].end = v[i].end;
		} else {
			v[out++] = v[i];
		}
	}
	if (out == 0 || out > PIMID_PE_MAX_RANGES) {
		kvfree(v);
		return out ? -E2BIG : -EINVAL;
	}
	for (i = 0; i < out; i++) {
		c->dranges[i].start = cpu_to_le64(v[i].start);
		c->dranges[i].end = cpu_to_le64(v[i].end);
	}
	kvfree(v);
	return out;
}

/* the kernel's invalidations since the last launch or PIN: the cached ranges they touch go (nocache: every cached
 * range goes) */
static void pimid_cache_inval(struct pimid_ctx *c, bool nocache)
{
	unsigned long lo, hi, fl;
	unsigned int j, k;

	spin_lock_irqsave(&c->inval_lock, fl);
	lo = c->inval_lo;
	hi = c->inval_hi;
	c->inval_lo = 1;
	c->inval_hi = 0;
	spin_unlock_irqrestore(&c->inval_lock, fl);
	for (j = 0, k = 0; j < c->n_pins; j++) {
		struct pimid_pin *e = &c->pins[j];

		if (nocache || (lo < hi && e->start < hi && lo < e->end)) {
			pimid_pin_release(c, e);
			continue;
		}
		if (k != j)
			c->pins[k] = *e;
		k++;
	}
	c->n_pins = k;
}

/*
 * One declared range against the pin cache: for a launch, a cached range with the same start, end and flags that this
 * launch has not declared yet is reused as it is; for PIN, such a range is pinned afresh (the pages present now). Any
 * other is pinned and charged now. A launch marks it used. A range declared not pinned (PIMID_RANGE_NOPIN, a launch's
 * only) is left alone: the device gets it with the others, and the PEs reach its present pages through the page table.
 */
static int pimid_cache_add(struct pimid_ctx *c, const struct pimid_range *x, bool launch)
{
	const unsigned long s = x->addr & PAGE_MASK, e = PAGE_ALIGN(x->addr + x->len);
	const unsigned int f = x->flags & (PIMID_RANGE_WRITE | PIMID_RANGE_PRESENT);
	struct pimid_pin *p = NULL;
	unsigned int j;
	int ret;

	if (!x->len || (x->flags & PIMID_RANGE_NOPIN))
		return 0;
	for (j = 0; j < c->n_pins; j++) {
		struct pimid_pin *q = &c->pins[j];

		if ((!launch || !q->used) && q->start == s && q->end == e && q->end > q->start && q->flags == f) {
			p = q;
			break;
		}
	}
	if (p && launch) {
		p->used = true;
		c->pinned_pages += p->n;
		c->cache_hits++;
		c->launch_hits++;
		return 0;
	}
	if (p) {        /* PIN: the old pins go, the range is pinned again below */
		pimid_pin_release(c, p);
		c->pins[j] = c->pins[--c->n_pins];
	}
	if (c->n_pins == c->pins_cap) {
		unsigned int cap = c->pins_cap ? c->pins_cap * 2 : 64;
		struct pimid_pin *v = kvcalloc(cap, sizeof(*v), GFP_KERNEL_ACCOUNT | __GFP_NOWARN);

		if (!v)
			return -ENOMEM;
		if (c->pins) {
			memcpy(v, c->pins, c->n_pins * sizeof(*v));
			kvfree(c->pins);
		}
		c->pins = v;
		c->pins_cap = cap;
	}
	p = &c->pins[c->n_pins];
	memset(p, 0, sizeof(*p));
	ret = pimid_pin_range(c, x, p);
	if (ret)
		return ret;
	ret = pimid_charge(c, p->n);
	if (ret) {
		unpin_user_pages_dirty_lock(p->pages, p->n, p->dirty);
		kvfree(p->pages);
		p->pages = NULL;
		return ret;
	}
	p->start = s;
	p->end = e;
	p->flags = f;
	p->used = launch;
	c->n_pins++;
	if (launch) {
		c->pinned_pages += p->n;
		c->cache_misses++;
		c->launch_misses++;
	} else {
		c->prepins++;
	}
	return 0;
}

/*
 * The launch's declared ranges against the pin cache: a cached range the kernel invalidated since the last launch
 * goes (nocache: every cached range goes); a declared range the cache holds with the same start, end and flags is
 * reused as it is; any other is pinned and charged now; a cached range this launch does not declare goes.
 */
static int pimid_cache_pin(struct pimid_ctx *c, const struct pimid_range *r, unsigned int n,
			   const struct pimid_range *m, unsigned int nm, bool nocache)
{
	unsigned int i, j, k;
	int ret = 0;

	c->launch_hits = c->launch_misses = 0;
	pimid_cache_inval(c, nocache);
	for (j = 0; j < c->n_pins; j++)
		c->pins[j].used = false;
	c->pinned_pages = 0;
	for (i = 0; !ret && i < n + nm; i++)
		ret = pimid_cache_add(c, i < n ? &r[i] : &m[i - n], true);
	/* the cached ranges this launch did not declare (or could not keep) go; the array is compacted */
	for (j = 0, k = 0; j < c->n_pins; j++) {
		struct pimid_pin *e = &c->pins[j];

		if (!e->used || ret) {
			pimid_pin_release(c, e);
			continue;
		}
		if (k != j)
			c->pins[k] = *e;
		k++;
	}
	c->n_pins = k;
	if (ret)
		c->pinned_pages = 0;
	return ret;
}

/* PIN: the ranges pinned into the cache now, before a launch */
static long pimid_pin_ioctl(struct pimid_ctx *c, void __user *arg)
{
	struct pimid_pin_req req;
	struct pimid_range *ranges;
	unsigned int i;
	int ret = 0;

	if (copy_from_user(&req, arg, sizeof(req)))
		return -EFAULT;
	if (current->mm != c->mm)
		return -EPERM;
	if (c->running)
		return -EBUSY;
	if (!req.n_ranges || req.n_ranges > PIMID_MAX_RANGES || req.reserved)
		return -EINVAL;
	ranges = memdup_array_user(u64_to_user_ptr(req.ranges), req.n_ranges, sizeof(*ranges));
	if (IS_ERR(ranges))
		return PTR_ERR(ranges);
	for (i = 0; i < req.n_ranges; i++) {
		if ((ranges[i].flags & ~(PIMID_RANGE_WRITE | PIMID_RANGE_PRESENT)) || ranges[i].reserved) {
			kfree(ranges);
			return -EINVAL;
		}
	}
	c->lock_limit = capable(CAP_IPC_LOCK) ? ULONG_MAX : rlimit(RLIMIT_MEMLOCK) >> PAGE_SHIFT;
	pimid_cache_inval(c, false);    /* what the kernel changed before these pins does not touch them */
	for (i = 0; !ret && i < req.n_ranges; i++)
		ret = pimid_cache_add(c, &ranges[i], false);
	kfree(ranges);
	return ret;
}

/* sorted spans, overlaps and neighbours merged: their count */
static unsigned int pimid_spans_merge(struct pimid_span *v, unsigned int k)
{
	unsigned int i, out = 0;

	sort(v, k, sizeof(*v), pimid_cmp_range, NULL);
	for (i = 0; i < k; i++) {
		if (out && v[i].start <= v[out - 1].end) {
			if (v[i].end > v[out - 1].end)
				v[out - 1].end = v[i].end;
		} else {
			v[out++] = v[i];
		}
	}
	return out;
}

/*
 * The private mappings (PIMID_LAUNCH_MAPPED) less what the launch declares itself: a declared range is pinned as it
 * is declared (or not at all, PIMID_RANGE_NOPIN), so its pages are not pinned a second time as a mapping's present
 * pages. Only a writable declared range stands in for a writable mapping.
 */
static int pimid_mapped_trim(const struct pimid_range *r, unsigned int n, struct pimid_range **mp, unsigned int *nmp)
{
	struct pimid_range *m = *mp, *v;
	struct pimid_span *sa, *sw;
	unsigned int i, j, na = 0, nw = 0, out = 0;

	if (!n || !*nmp)
		return 0;
	sa = kvmalloc_array(2 * (size_t)n, sizeof(*sa), GFP_KERNEL | __GFP_NOWARN);
	v = kvmalloc_array((size_t)*nmp + n + 1, sizeof(*v), GFP_KERNEL_ACCOUNT | __GFP_NOWARN);
	if (!sa || !v) {
		kvfree(sa);
		kvfree(v);
		return -ENOMEM;
	}
	sw = sa + n;
	for (i = 0; i < n; i++) {
		if (!r[i].len)
			continue;
		sa[na].start = r[i].addr & PAGE_MASK;
		sa[na].end = PAGE_ALIGN(r[i].addr + r[i].len);
		if (r[i].flags & PIMID_RANGE_WRITE)
			sw[nw++] = sa[na];
		na++;
	}
	na = pimid_spans_merge(sa, na);
	nw = pimid_spans_merge(sw, nw);
	for (i = 0; i < *nmp; i++) {
		const struct pimid_span *sp = (m[i].flags & PIMID_RANGE_WRITE) ? sw : sa;
		const unsigned int ns = (m[i].flags & PIMID_RANGE_WRITE) ? nw : na;
		u64 cur = m[i].addr;
		const u64 end = m[i].addr + m[i].len;

		for (j = 0; j < ns && cur < end; j++) {
			if (sp[j].end <= cur)
				continue;
			if (sp[j].start >= end)
				break;
			if (sp[j].start > cur) {
				v[out] = m[i];
				v[out].addr = cur;
				v[out].len = sp[j].start - cur;
				out++;
			}
			cur = sp[j].end;
		}
		if (cur < end) {
			v[out] = m[i];
			v[out].addr = cur;
			v[out].len = end - cur;
			out++;
		}
	}
	kvfree(sa);
	kvfree(m);
	*mp = v;
	*nmp = out;
	return 0;
}

/* ---- replayable page faults ---- */

/*
 * One PE fault, in the context's mm (its mmap lock is taken here): 0 when the page is there now and pinned for the
 * launch, else an error (the fault is cancelled). With placement on, an anonymous mapping without a policy of its own
 * takes the device node's policy while its page is faulted in, so the page is allocated on that node (only the data
 * page: the page-table pages come from the task's policy).
 */
static int pimid_fault_one(struct pimid_ctx *c, struct mm_struct *mm, u64 addr, u32 err)
{
	struct pimid_dev *d = c->dev;
	const bool write = err & X86_PF_WRITE, fetch = err & X86_PF_INSTR;
	const bool place = d->place && d->dev_node != NUMA_NO_NODE;
	const unsigned int flags = write ? FOLL_WRITE : 0;
	struct vm_area_struct *vma;
	struct page *pg = NULL;
	long n = -EFAULT;

	if (!(err & X86_PF_USER) || (err & (X86_PF_RSVD | X86_PF_PK | X86_PF_SHSTK | X86_PF_SGX | PIMID_PE_FERR_RANGE)) ||
	    addr >= TASK_SIZE_MAX || ((err & X86_PF_PROT) && !write))
		return -EFAULT;
	if (c->pinned_pages + c->n_fpages + 1 > pimid_pin_cap())
		return -E2BIG;
	if (c->n_fpages == c->fpages_cap) {
		unsigned long cap = c->fpages_cap ? c->fpages_cap * 2 : 256;
		struct page **v = kvmalloc_array(cap, sizeof(*v), GFP_KERNEL_ACCOUNT | __GFP_NOWARN);

		if (!v)
			return -ENOMEM;
		if (c->fpages) {
			memcpy(v, c->fpages, c->n_fpages * sizeof(*v));
			kvfree(c->fpages);
		}
		c->fpages = v;
		c->fpages_cap = cap;
	}
	if (place)
		mmap_write_lock(mm);
	else
		mmap_read_lock(mm);
	vma = vma_lookup(mm, addr);
	if (vma && (!write || (vma->vm_flags & VM_WRITE)) && (!fetch || (vma->vm_flags & VM_EXEC)) &&
	    (write || fetch || (vma->vm_flags & VM_READ))) {
		if (place && vma_is_anonymous(vma) && !vma->vm_policy &&
		    !(vma->vm_ops && vma->vm_ops->get_policy)) {
			vma_start_write(vma);
			vma->vm_policy = &d->dev_pol;
			n = pin_user_pages_remote(mm, addr & PAGE_MASK, 1, flags, &pg, NULL);
			vma->vm_policy = NULL;
		} else {
			n = pin_user_pages_remote(mm, addr & PAGE_MASK, 1, flags, &pg, NULL);
		}
	}
	if (place)
		mmap_write_unlock(mm);
	else
		mmap_read_unlock(mm);
	if (n != 1)
		return -EFAULT;
	if (pimid_charge(c, 1)) {
		unpin_user_page(pg);
		return -ENOMEM;
	}
	c->fpages[c->n_fpages++] = pg;
	c->faults++;
	if (d->dev_node != NUMA_NO_NODE && page_to_nid(pg) == d->dev_node)
		c->faults_on_node++;
	return 0;
}

/* the context's fault records: each resolved or cancelled, then the replay of the resolved ones */
static void pimid_fault_service(struct pimid_ctx *c)
{
	struct mm_struct *mm = c->mm;
	u32 put;

	mutex_lock(&c->fault_lock);
	if (!c->ring || !READ_ONCE(c->running) || READ_ONCE(c->ended) || !c->mm_held) {
		mutex_unlock(&c->fault_lock);
		return;
	}
	for (;;) {
		put = readl(creg(c, PIMID_PE_CTX_FAULT_PUT));
		if (put == c->fault_get || put - c->fault_get > c->ring_size)
			break;
		for (; c->fault_get != put; c->fault_get++) {
			const struct pimid_pe_fault_rec *r = &c->ring[c->fault_get % c->ring_size];
			const u64 addr = le64_to_cpu(READ_ONCE(r->addr));
			const u32 pe = le32_to_cpu(READ_ONCE(r->pe)), err = le32_to_cpu(READ_ONCE(r->error));

			if (pimid_fault_one(c, mm, addr, err))
				writel(pe, creg(c, PIMID_PE_CTX_CANCEL));
		}
		writel(put, creg(c, PIMID_PE_CTX_FAULT_GET));
		writel(PIMID_PE_RP_REPLAY, creg(c, PIMID_PE_CTX_REPLAY));
	}
	mutex_unlock(&c->fault_lock);
}

static void pimid_fault_work(struct work_struct *w)
{
	pimid_fault_service(container_of(w, struct pimid_ctx, fault_work));
}

/* the launch has ended: no service runs any more, and records it did not read are dropped */
static void pimid_fault_settle(struct pimid_ctx *c)
{
	if (!c->ring)
		return;
	flush_work(&c->fault_work);
	mutex_lock(&c->fault_lock);
	c->fault_get = readl(creg(c, PIMID_PE_CTX_FAULT_PUT));
	writel(c->fault_get, creg(c, PIMID_PE_CTX_FAULT_GET));
	mutex_unlock(&c->fault_lock);
}

/* ---- contexts ---- */

/* an ended launch: its fault service settled, its pages unpinned and uncharged, the address space released */
static void pimid_reap(struct pimid_ctx *c)
{
	pimid_fault_settle(c);
	pimid_unpin_faults(c);  /* the declared ranges' pins stay, as the pin cache */
	c->running = false;
	if (c->mm_held) {
		c->mm_held = false;
		mmput(c->mm);
	}
}

static int pimid_ctx_create(struct pimid_file *pf, struct pimid_context_req *req)
{
	struct pimid_dev *d = pimid_dev;
	struct pimid_ctx *c = NULL;
	unsigned int i, n = req->n_pes, first = 0;
	int ret = 0;

	if (pf->ctx)
		return -EEXIST;
	if (!current->mm)
		return -EINVAL;
	mutex_lock(&d->lock);
	for (i = 0; i < d->num_ctx; i++) {
		if (!d->ctx[i].used) {
			c = &d->ctx[i];
			break;
		}
	}
	if (!c) {
		ret = -EBUSY;
		goto out;
	}
	if (req->flags & ~PIMID_CTX_AT) {
		ret = -EINVAL;
		goto out;
	}
	if (req->flags & PIMID_CTX_AT) {
		/* the n PEs from pe_first */
		first = req->pe_first;
		if (n == 0 || first >= d->num_pes || n > d->num_pes - first) {
			ret = -EINVAL;
			goto out;
		}
		if (find_next_bit(d->pe_used, first + n, first) < first + n) {
			ret = -EBUSY;
			goto out;
		}
	} else if (n == 0) {
		/* every free PE: the longest free run */
		unsigned int s = 0, best = 0, bestlen = 0;

		while (s < d->num_pes) {
			unsigned int e;

			s = find_next_zero_bit(d->pe_used, d->num_pes, s);
			if (s >= d->num_pes)
				break;
			e = find_next_bit(d->pe_used, d->num_pes, s);
			if (e - s > bestlen) {
				best = s;
				bestlen = e - s;
			}
			s = e;
		}
		if (!bestlen) {
			ret = -EBUSY;
			goto out;
		}
		first = best;
		n = bestlen;
	} else {
		unsigned long s;

		if (n > d->num_pes) {
			ret = -EINVAL;
			goto out;
		}
		s = bitmap_find_next_zero_area(d->pe_used, d->num_pes, 0, n, 0);
		if (s >= d->num_pes) {
			ret = -EBUSY;
			goto out;
		}
		first = s;
	}
	if (d->ranges_ok && !c->dranges) {      /* kept for the device's lifetime, reused by later contexts */
		c->dranges = dma_alloc_coherent(&d->pdev->dev, PIMID_PE_MAX_RANGES * sizeof(*c->dranges),
						&c->dranges_dma, GFP_KERNEL);
		if (!c->dranges) {
			ret = -ENOMEM;
			goto out;
		}
	}
	if ((d->launch_mode & PIMID_LAUNCH_MODE_MASK) == PIMID_LAUNCH_USER_RING && !c->uring) {   /* kept for the device's lifetime, as dranges */
		c->uring = dma_alloc_coherent(&d->pdev->dev, PAGE_SIZE, &c->uring_dma, GFP_KERNEL);
		if (!c->uring) {
			ret = -ENOMEM;
			goto out;
		}
	}
	if (d->replay) {        /* the fault ring: a PE has one fault at most in it, so one entry per PE */
		c->ring = dma_alloc_coherent(&d->pdev->dev, (size_t)n * sizeof(*c->ring), &c->ring_dma, GFP_KERNEL);
		if (!c->ring) {
			ret = -ENOMEM;
			goto out;
		}
		c->ring_size = n;
	}
	c->mn.ops = &pimid_mn_ops;
	ret = mmu_notifier_register(&c->mn, current->mm);
	if (ret) {
		if (c->ring) {
			dma_free_coherent(&d->pdev->dev, (size_t)n * sizeof(*c->ring), c->ring, c->ring_dma);
			c->ring = NULL;
			c->ring_size = 0;
		}
		goto out;
	}
	c->mn_on = true;
	bitmap_set(d->pe_used, first, n);
	c->used = true;
	c->pe_first = first;
	c->pe_count = n;
	c->running = false;
	c->ended = false;
	c->mm = current->mm;
	mmgrab(c->mm);
	c->inval_lo = 1;
	c->inval_hi = 0;
	c->cache_hits = c->cache_misses = c->prepins = 0;
	c->owner_tgid = task_tgid_nr(current);
	writel(first, creg(c, PIMID_PE_CTX_PE_FIRST));
	writel(n, creg(c, PIMID_PE_CTX_PE_COUNT));
	if (c->ring) {
		c->fault_get = 0;
		lo_hi_writeq(c->ring_dma, creg(c, PIMID_PE_CTX_FAULT_RING));
		writel(n, creg(c, PIMID_PE_CTX_FAULT_SIZE));
	}
	if (c->uring) {         /* user ring: the ring and the process's page table, given to the device once */
		memset(c->uring, 0, PAGE_SIZE);
		writel(0, creg(c, PIMID_PE_CTX_RING_NRANGES));
		lo_hi_writeq(pimid_user_pgd_pa(c->mm), creg(c, PIMID_PE_CTX_RING_CR3));
		lo_hi_writeq(c->uring_dma, creg(c, PIMID_PE_CTX_RING_BASE));
		c->uring_on = true;
	}
	pf->ctx = c;
	req->ctx = c->id;
	req->pe_first = first;
	req->pe_count = n;
out:
	mutex_unlock(&d->lock);
	return ret;
}

/* the launch in progress ends (abort, then wait for the device), and is reaped */
static void pimid_ctx_quiesce(struct pimid_ctx *c)
{
	if (pimid_ring_running(c)) {    /* user ring: its launch ends where its PEs are */
		unsigned int i;

		writel(PIMID_PE_DB_ABORT, creg(c, PIMID_PE_CTX_DOORBELL));
		for (i = 0; i < 10000 && pimid_ring_running(c); i++)
			msleep(1);
	}
	if (!c->running)
		return;
	if (!READ_ONCE(c->ended)) {
		writel(PIMID_PE_DB_ABORT, creg(c, PIMID_PE_CTX_DOORBELL));
		while (!wait_event_timeout(c->wq, READ_ONCE(c->ended), HZ))
			pimid_check_ctx(c);
	}
	pimid_reap(c);
}

/* the context's owner lets go of it (close, exec, exit) or it is destroyed: the launch ends and the pin cache goes */
static void pimid_ctx_release_pins(struct pimid_ctx *c)
{
	pimid_ctx_quiesce(c);
	if (c->n_pins || c->pins)
		pimid_unpin(c);
}

static void pimid_ctx_destroy(struct pimid_file *pf)
{
	struct pimid_dev *d = pimid_dev;
	struct pimid_ctx *c = pf->ctx;

	if (!c)
		return;
	pimid_ctx_release_pins(c);
	if (c->mn_on) {
		mmu_notifier_unregister(&c->mn, c->mm);
		c->mn_on = false;
	}
	mutex_lock(&d->lock);
	if (c->uring_on) {      /* user ring: the device lets go of it (the page stays for a later context) */
		c->uring_on = false;
		lo_hi_writeq(0, creg(c, PIMID_PE_CTX_RING_BASE));
		writel(0, creg(c, PIMID_PE_CTX_RING_NRANGES));
	}
	if (c->ring) {
		cancel_work_sync(&c->fault_work);
		writel(0, creg(c, PIMID_PE_CTX_FAULT_SIZE));
		lo_hi_writeq(0, creg(c, PIMID_PE_CTX_FAULT_RING));
		dma_free_coherent(&d->pdev->dev, (size_t)c->ring_size * sizeof(*c->ring), c->ring, c->ring_dma);
		c->ring = NULL;
		c->ring_size = 0;
	}
	writel(0, creg(c, PIMID_PE_CTX_PE_COUNT));
	bitmap_clear(d->pe_used, c->pe_first, c->pe_count);
	mmdrop(c->mm);
	c->mm = NULL;
	c->used = false;
	mutex_unlock(&d->lock);
	pf->ctx = NULL;
}

/* ---- local memory ---- */

#define PIMID_HARVEST_ORDER MAX_PAGE_ORDER

/* the unit of a frame of the device memory node, -1 outside the units */
static long pimid_unit_of(struct pimid_dev *d, unsigned long pfn)
{
	unsigned long f;

	if (pfn < d->n1_pfn)
		return -1;
	f = (pfn - d->n1_pfn) / d->unit_pages;
	return f < d->units ? (long)f : -1;
}

/* a block of the node from the page allocator (the largest order free), or NULL when the node has none. No reclaim
 * and no compaction: a pass over the whole node for every page fault made a 64-PE start take many minutes. */
static struct page *pimid_take_block(struct pimid_dev *d, unsigned int *order_out)
{
	const gfp_t gfp = (GFP_HIGHUSER | __GFP_THISNODE | __GFP_NOWARN | __GFP_NORETRY) & ~__GFP_RECLAIM;
	int order;

	for (order = PIMID_HARVEST_ORDER; order >= 0; order--) {
		struct page *p = alloc_pages_node(d->node1, gfp, order);

		if (p) {
			*order_out = (unsigned int)order;
			return p;
		}
	}
	return NULL;
}

/* At the probe: every unit's pool takes up to a quarter of the unit (at most 16 MiB) in one pass over the node. The
 * page allocator hands the node out from its top, so the pass may take the whole node before the lowest units fill;
 * whatever no pool keeps goes back to the allocator at the end, and the rest of the node stays free for others. */
#define PIMID_UNIT_RESERVE_PAGES 4096
static void pimid_reserve(struct pimid_dev *d)
{
	unsigned long want = min_t(unsigned long, PIMID_UNIT_RESERVE_PAGES, d->unit_pages / 4), full = 0;
	struct page *head, *q, *n;
	unsigned int order;
	LIST_HEAD(spare);

	while (want && full < d->units) {
		unsigned long pfn, k;
		long u0, u1;

		head = pimid_take_block(d, &order);
		if (!head)
			break;
		pfn = page_to_pfn(head);
		u0 = pimid_unit_of(d, pfn);
		u1 = pimid_unit_of(d, pfn + (1ul << order) - 1);
		if (u0 >= 0 && u0 == u1 && d->pool[u0].pages + (1ul << order) <= want) {
			set_page_private(head, order);
			list_add_tail(&head->lru, &d->pool[u0].blocks);
			d->pool[u0].pages += 1ul << order;
			d->harvested += 1ul << order;
			full += d->pool[u0].pages + 1 > want;
			continue;
		}
		if (order)
			split_page(head, order);
		for (k = 0; k < (1ul << order); k++) {
			long u = pimid_unit_of(d, pfn + k);

			set_page_private(head + k, 0);
			if (u >= 0 && d->pool[u].pages < want) {
				list_add_tail(&head[k].lru, &d->pool[u].blocks);
				d->pool[u].pages++;
				d->harvested++;
				full += d->pool[u].pages == want;
			} else {
				list_add_tail(&head[k].lru, &spare);
			}
		}
	}
	list_for_each_entry_safe(q, n, &spare, lru) {
		order = (unsigned int)page_private(q);
		list_del_init(&q->lru);
		set_page_private(q, 0);
		__free_pages(q, order);
	}
}

/* a page of unit u from its pool (pool_lock held), NULL when the pool is empty */
static struct page *pimid_unit_page(struct pimid_dev *d, unsigned long u)
{
	struct pimid_unitpool *up = &d->pool[u];
	struct page *head;
	unsigned int order;

	if (up->cur && up->next < up->n) {
		up->pages--;
		return up->cur + up->next++;
	}
	if (list_empty(&up->blocks))
		return NULL;
	head = list_first_entry(&up->blocks, struct page, lru);
	list_del_init(&head->lru);
	order = (unsigned int)page_private(head);
	set_page_private(head, 0);
	if (order)
		split_page(head, order);
	up->cur = head;
	up->n = 1u << order;
	up->next = 1;
	up->pages--;
	return head;
}

/* a zeroed page of the device memory node in the units of PE pe; NULL when the PE's units have no free page left. The
 * PE's pages fill its units in order, as the simulator fills a PE's memory in SE mode: the PE's own unit (its first,
 * where the PE sits) until that unit's pool is empty, then the next unit. */
static struct page *pimid_local_page(struct pimid_dev *d, unsigned int pe)
{
	unsigned long lo, hi, n, k;
	struct page *pg = NULL;

	if (pe >= d->num_pes)
		return NULL;
	lo = (unsigned long)pe * d->units / d->num_pes;
	hi = (unsigned long)(pe + 1) * d->units / d->num_pes;
	if (hi <= lo)
		hi = lo + 1;
	n = hi - lo;
	mutex_lock(&d->pool_lock);
	for (k = 0; k < n && !pg; k++)
		pg = pimid_unit_page(d, lo + k);
	if (!pg) {   /* the PE's pools are empty: a page of the node elsewhere */
		pg = alloc_pages_node(d->node1, GFP_HIGHUSER | __GFP_THISNODE | __GFP_NOWARN, 0);
		if (pg)
			d->fallback++;
	}
	mutex_unlock(&d->pool_lock);
	if (pg)
		clear_highpage(pg);
	return pg;
}

static void pimid_map_free(struct kref *ref)
{
	struct pimid_map *m = container_of(ref, struct pimid_map, ref);
	struct page *pg;
	unsigned long i;

	mutex_lock(&m->dev->pool_lock);
	xa_for_each(&m->pages, i, pg) {
		long u = pimid_unit_of(m->dev, page_to_pfn(pg));

		if (u >= 0 && page_ref_count(pg) == 1) {   /* no other holder: back to its unit's pool */
			set_page_private(pg, 0);
			list_add(&pg->lru, &m->dev->pool[u].blocks);
			m->dev->pool[u].pages++;
		} else {
			put_page(pg);
		}
	}
	mutex_unlock(&m->dev->pool_lock);
	xa_destroy(&m->pages);
	kfree(m);
}

static void pimid_map_open(struct vm_area_struct *vma)
{
	struct pimid_map *m = vma->vm_private_data;

	kref_get(&m->ref);
}

static void pimid_map_close(struct vm_area_struct *vma)
{
	struct pimid_map *m = vma->vm_private_data;

	kref_put(&m->ref, pimid_map_free);
}

static vm_fault_t pimid_map_fault(struct vm_fault *vmf)
{
	struct pimid_map *m = vmf->vma->vm_private_data;
	unsigned long i = vmf->pgoff;
	struct page *pg;

	mutex_lock(&m->lock);
	pg = xa_load(&m->pages, i);
	if (!pg) {
		unsigned long pe = m->pe_first + (m->slot_pages ? i / m->slot_pages : 0);

		pg = pe < m->dev->num_pes ? pimid_local_page(m->dev, (unsigned int)pe) : NULL;
		if (!pg || xa_err(xa_store(&m->pages, i, pg, GFP_KERNEL))) {
			if (pg)
				put_page(pg);
			mutex_unlock(&m->lock);
			return VM_FAULT_OOM;
		}
	}
	get_page(pg);
	mutex_unlock(&m->lock);
	vmf->page = pg;
	return 0;
}

static const struct vm_operations_struct pimid_map_ops = {
	.open = pimid_map_open,
	.close = pimid_map_close,
	.fault = pimid_map_fault,
};

/* user ring: the context's ring page (PIMID_MAP_RING) or its doorbell page (PIMID_MAP_DOORBELL), one page, shared */
static int pimid_mmap_ring(struct pimid_file *pf, struct vm_area_struct *vma, bool doorbell)
{
	struct pimid_dev *d = pimid_dev;
	struct pimid_ctx *c = READ_ONCE(pf->ctx);

	if (!d || !c || !READ_ONCE(c->uring_on) || !(vma->vm_flags & VM_SHARED) ||
	    vma->vm_end - vma->vm_start != PAGE_SIZE)
		return -EINVAL;
	if (current->mm != c->mm)
		return -EPERM;
	vm_flags_set(vma, VM_DONTEXPAND | VM_DONTDUMP | VM_DONTCOPY);
	if (doorbell) {
		vma->vm_page_prot = pgprot_noncached(vma->vm_page_prot);
		return io_remap_pfn_range(vma, vma->vm_start, (d->db_phys >> PAGE_SHIFT) + c->id, PAGE_SIZE,
					  vma->vm_page_prot);
	}
	vma->vm_pgoff = 0;
	return dma_mmap_coherent(&d->pdev->dev, vma, c->uring, c->uring_dma, PAGE_SIZE);
}

static int pimid_mmap(struct file *f, struct vm_area_struct *vma)
{
	struct pimid_file *pf = f->private_data;
	struct pimid_dev *d = pimid_dev;
	struct pimid_map *m;

	if (vma->vm_pgoff == (PIMID_MAP_RING >> PAGE_SHIFT) || vma->vm_pgoff == (PIMID_MAP_DOORBELL >> PAGE_SHIFT))
		return pimid_mmap_ring(pf, vma, vma->vm_pgoff == (PIMID_MAP_DOORBELL >> PAGE_SHIFT));
	if (!d || !d->pool)
		return -ENODEV;
	if (!(vma->vm_flags & VM_SHARED) || vma->vm_pgoff)
		return -EINVAL;
	m = kzalloc(sizeof(*m), GFP_KERNEL);
	if (!m)
		return -ENOMEM;
	spin_lock(&pf->local_lock);
	if (!pf->local_set) {
		spin_unlock(&pf->local_lock);
		kfree(m);
		return -EINVAL;
	}
	m->pe_first = pf->local.pe_first;
	m->slot_pages = pf->local.slot_pages;
	pf->local_set = false;
	spin_unlock(&pf->local_lock);
	kref_init(&m->ref);
	m->dev = d;
	mutex_init(&m->lock);
	xa_init(&m->pages);
	vm_flags_set(vma, VM_DONTEXPAND | VM_DONTDUMP);
	vma->vm_private_data = m;
	vma->vm_ops = &pimid_map_ops;
	return 0;
}

/*
 * PLACE: the calling process's pages in the given ranges moved into the units of a PE (its pool pages, its own unit
 * first), as SE mode keeps a PE's data in the PE's own memory: before a region, for the memory the PE will use. Only
 * the present pages of anonymous memory that this process alone maps, that nothing pins and that are not huge pages
 * move (the kernel's page migration); the others stay where they are and are counted, as are the pages that are in
 * the PE's units already. A page the PE's pools cannot give stays too.
 */
bool folio_isolate_lru(struct folio *folio);    /* mm/internal.h (the driver is built in) */

struct pimid_place {
	struct pimid_dev *dev;
	unsigned long lo, hi;   /* the PE's units */
	struct list_head list;
	unsigned long queued, there, left;
};

static int pimid_place_pte(pte_t *pte, unsigned long addr, unsigned long next, struct mm_walk *walk)
{
	struct pimid_place *pl = walk->private;
	pte_t ptent = ptep_get(pte);
	struct folio *folio;
	long u;

	if (!pte_present(ptent))
		return 0;
	folio = vm_normal_folio(walk->vma, addr, ptent);
	if (!folio || folio_is_zone_device(folio) || folio_test_reserved(folio) || !folio_test_anon(folio) ||
	    folio_test_large(folio) || folio_mapcount(folio) != 1 || folio_maybe_dma_pinned(folio)) {
		pl->left++;
		return 0;
	}
	u = pimid_unit_of(pl->dev, folio_pfn(folio));
	if (u >= 0 && (unsigned long)u >= pl->lo && (unsigned long)u < pl->hi) {
		pl->there++;
		return 0;
	}
	if (!folio_isolate_lru(folio)) {
		pl->left++;
		return 0;
	}
	list_add_tail(&folio->lru, &pl->list);
	node_stat_mod_folio(folio, NR_ISOLATED_ANON + folio_is_file_lru(folio), folio_nr_pages(folio));
	pl->queued++;
	return 0;
}

static const struct mm_walk_ops pimid_place_ops = {
	.pte_entry = pimid_place_pte,
	.walk_lock = PGWALK_RDLOCK,
};

/* the new page of a moved one: a page of the PE's pools, its own unit first; NULL when they are empty */
static struct folio *pimid_place_new(struct folio *src, unsigned long private)
{
	struct pimid_place *pl = (struct pimid_place *)private;
	struct page *pg = NULL;
	unsigned long k;

	mutex_lock(&pl->dev->pool_lock);
	for (k = pl->lo; k < pl->hi && !pg; k++)
		pg = pimid_unit_page(pl->dev, k);
	mutex_unlock(&pl->dev->pool_lock);
	return pg ? page_folio(pg) : NULL;
}

static long pimid_place_ioctl(void __user *arg)
{
	struct pimid_dev *d = pimid_dev;
	struct mm_struct *mm = current->mm;
	struct pimid_place_req req;
	struct pimid_range *r;
	struct pimid_place pl;
	unsigned int i, moved = 0;
	long ret = 0;

	if (copy_from_user(&req, arg, sizeof(req)))
		return -EFAULT;
	if (!d->pool)
		return -ENODEV;
	if (!mm || req.pe >= d->num_pes || !req.n_ranges || req.n_ranges > PIMID_MAX_RANGES || req.reserved)
		return -EINVAL;
	r = memdup_array_user(u64_to_user_ptr(req.ranges), req.n_ranges, sizeof(*r));
	if (IS_ERR(r))
		return PTR_ERR(r);
	memset(&pl, 0, sizeof(pl));
	pl.dev = d;
	pl.lo = (unsigned long)req.pe * d->units / d->num_pes;
	pl.hi = (unsigned long)(req.pe + 1) * d->units / d->num_pes;
	if (pl.hi <= pl.lo)
		pl.hi = pl.lo + 1;
	INIT_LIST_HEAD(&pl.list);
	lru_add_drain_all();    /* pages still in a CPU's LRU batch cannot be isolated */
	mmap_read_lock(mm);
	for (i = 0; i < req.n_ranges && !ret; i++) {
		const unsigned long s = r[i].addr & PAGE_MASK, e = PAGE_ALIGN(r[i].addr + r[i].len);

		if (!r[i].len)
			continue;
		if (e <= s || e > TASK_SIZE_MAX) {
			ret = -EINVAL;
			break;
		}
		ret = walk_page_range(mm, s, e, &pimid_place_ops, &pl);
	}
	mmap_read_unlock(mm);
	kfree(r);
	if (!list_empty(&pl.list)) {
		int rc = migrate_pages(&pl.list, pimid_place_new, NULL, (unsigned long)&pl, MIGRATE_SYNC, MR_SYSCALL,
				       &moved);

		if (rc)
			putback_movable_pages(&pl.list);
	}
	req.moved = moved;
	req.there = pl.there;
	req.left = pl.left + (pl.queued - min_t(unsigned long, pl.queued, moved));
	if (copy_to_user(arg, &req, sizeof(req)))
		return -EFAULT;
	return ret;
}

/* LOCAL: the next mmap's placement */
static long pimid_local(struct pimid_file *pf, void __user *arg)
{
	struct pimid_dev *d = pimid_dev;
	struct pimid_local_req req;

	if (copy_from_user(&req, arg, sizeof(req)))
		return -EFAULT;
	if (!d->pool)
		return -ENODEV;
	if (req.pe_first >= d->num_pes || req.reserved)
		return -EINVAL;
	spin_lock(&pf->local_lock);
	pf->local = req;
	pf->local_set = true;
	spin_unlock(&pf->local_lock);
	return 0;
}

/* ---- calls ---- */

static long pimid_query(void __user *arg)
{
	struct pimid_dev *d = pimid_dev;
	struct pimid_query q;
	int nid, k = 0;

	memset(&q, 0, sizeof(q));
	q.abi_version = PIMID_ABI_VERSION;
	q.device_version = d->version;
	q.num_pes = d->num_pes;
	q.num_contexts = d->num_ctx;
	mutex_lock(&d->lock);
	q.free_pes = d->num_pes - bitmap_weight(d->pe_used, d->num_pes);
	mutex_unlock(&d->lock);
	q.placement = d->placement;
	q.units = d->units;
	q.pes_per_unit = d->pes_per_unit;
	for (k = 0; k < ARRAY_SIZE(q.mem_node); k++)
		q.mem_node[k] = -1;
	k = 0;
	for_each_node_state(nid, N_MEMORY) {
		if (!node_state(nid, N_CPU) && k < ARRAY_SIZE(q.mem_node))
			q.mem_node[k++] = nid;
	}
	q.host_node = numa_node_id();
	q.fault_mode = (d->replay ? PIMID_FAULTS_REPLAY : 0) | (d->place ? PIMID_FAULTS_PLACE_DEVICE : 0);
	q.unit_pages = d->pool ? d->unit_pages : 0;
	q.local_pfn_lo = (u32)d->n1_pfn;
	q.local_pfn_hi = (u32)((u64)d->n1_pfn >> 32);
	q.local_elsewhere = (u32)d->fallback;
	q.launch_mode = d->launch_mode;
	return copy_to_user(arg, &q, sizeof(q)) ? -EFAULT : 0;
}

static u64 pimid_user_pgd_pa(struct mm_struct *mm)
{
	pgd_t *pgd = mm->pgd;

#ifdef CONFIG_PAGE_TABLE_ISOLATION
	/* with page-table isolation the user's own copy (the kernel's maps user pages no-execute) */
	if (boot_cpu_has(X86_FEATURE_PTI))
		pgd = kernel_to_user_pgdp(pgd);
#endif
	return __pa(pgd);
}

static long pimid_launch(struct pimid_ctx *c, void __user *arg)
{
	struct pimid_launch_req req;
	struct pimid_range *ranges = NULL, *mapped = NULL;
	unsigned int n_mapped = 0, nr = 0;
	struct pimid_pe_desc *desc = c->desc;
	unsigned int i;
	int ndr = 0;
	long ret;

	if (copy_from_user(&req, arg, sizeof(req)))
		return -EFAULT;
	if (c->running || pimid_ring_running(c))
		return -EBUSY;
	if (current->mm != c->mm)
		return -EPERM;
	if (in_compat_syscall())        /* the PEs run 64-bit code */
		return -EINVAL;
	if (req.n_pes == 0 || req.n_pes > c->pe_count || req.n_ranges > PIMID_MAX_RANGES ||
	    req.stack_stride == 0 || req.entry >= TASK_SIZE_MAX || req.exit_rip >= TASK_SIZE_MAX ||
	    req.stack_base >= TASK_SIZE_MAX ||
	    (req.flags & ~(PIMID_LAUNCH_PER_PE_FS | PIMID_LAUNCH_MAPPED | PIMID_LAUNCH_NO_PIN_CACHE |
			   PIMID_LAUNCH_PIN_ONLY)) ||
	    req.reserved)
		return -EINVAL;
	if (req.n_ranges) {
		ranges = memdup_array_user(u64_to_user_ptr(req.ranges), req.n_ranges, sizeof(*ranges));
		if (IS_ERR(ranges))
			return PTR_ERR(ranges);
		for (i = 0; i < req.n_ranges; i++) {
			if ((ranges[i].flags & ~(PIMID_RANGE_WRITE | PIMID_RANGE_PRESENT | PIMID_RANGE_NOPIN)) ||
			    ranges[i].reserved) {
				kfree(ranges);
				return -EINVAL;
			}
		}
	}
	if (req.flags & PIMID_LAUNCH_MAPPED) {
		ret = pimid_mapped_ranges(c->mm, &mapped, &n_mapped);
		if (!ret)
			ret = pimid_mapped_trim(ranges, req.n_ranges, &mapped, &n_mapped);
		if (ret) {
			kfree(ranges);
			kvfree(mapped);
			return ret;
		}
	}
	if (!mmget_not_zero(c->mm)) {   /* the address space stays until the launch is reaped */
		kfree(ranges);
		kvfree(mapped);
		return -ESRCH;
	}
	c->mm_held = true;
	c->lock_limit = capable(CAP_IPC_LOCK) ? ULONG_MAX : rlimit(RLIMIT_MEMLOCK) >> PAGE_SHIFT;
	nr = req.n_ranges + n_mapped;
	ret = pimid_cache_pin(c, ranges, req.n_ranges, mapped, n_mapped, req.flags & PIMID_LAUNCH_NO_PIN_CACHE);
	if (!ret && c->dev->ranges_ok) {
		ndr = pimid_device_ranges(c, ranges, req.n_ranges, mapped, n_mapped);
		if (ndr < 0)
			ret = ndr;
	}
	if (!ret && ndr > 0 && c->uring_on) {   /* user ring: its launches run on the ranges declared last */
		lo_hi_writeq(c->dranges_dma, creg(c, PIMID_PE_CTX_RING_RANGES));
		writel(ndr, creg(c, PIMID_PE_CTX_RING_NRANGES));
	}
	kfree(ranges);
	kvfree(mapped);
	if (ret) {
		pimid_unpin(c);
		c->mm_held = false;
		mmput(c->mm);
		return ret;
	}
	if (req.flags & PIMID_LAUNCH_PIN_ONLY) {        /* the pins stay in the cache; no PE starts */
		c->pinned_pages = 0;
		c->mm_held = false;
		mmput(c->mm);
		return 0;
	}
	(void)nr;
	memset(desc, 0, sizeof(*desc));
	desc->magic = cpu_to_le32(PIMID_PE_DESC_MAGIC);
	desc->version = cpu_to_le32(PIMID_PE_VERSION);
	desc->n_pes = cpu_to_le32(req.n_pes);
	desc->flags = cpu_to_le32(((req.flags & PIMID_LAUNCH_PER_PE_FS) ? PIMID_PE_DESC_PER_PE_FS : 0) |
				  (ndr > 0 ? PIMID_PE_DESC_RANGES : 0));
	desc->cr3 = cpu_to_le64(pimid_user_pgd_pa(c->mm));
	desc->entry = cpu_to_le64(req.entry);
	desc->arg = cpu_to_le64(req.arg);
	desc->exit_rip = cpu_to_le64(req.exit_rip);
	desc->stack_base = cpu_to_le64(req.stack_base);
	desc->stack_stride = cpu_to_le64(req.stack_stride);
	desc->stack_pad = cpu_to_le64(req.stack_pad);
	desc->fs_base = cpu_to_le64(req.fs_base);
	desc->fs_stride = cpu_to_le64(req.fs_stride);
	desc->gs_base = cpu_to_le64(req.gs_base);
	if (ndr > 0) {
		desc->reserved[0] = cpu_to_le64(c->dranges_dma);
		desc->reserved[1] = cpu_to_le64(ndr);
	}
	c->faults = c->faults_on_node = 0;
	c->ended = false;
	c->running = true;
	dma_wmb();
	lo_hi_writeq(c->desc_dma, creg(c, PIMID_PE_CTX_DESC));
	writel(PIMID_PE_DB_LAUNCH, creg(c, PIMID_PE_CTX_DOORBELL));
	return 0;
}

static long pimid_wait(struct pimid_ctx *c, void __user *arg)
{
	struct pimid_wait_req req;
	long ret;

	if (copy_from_user(&req, arg, sizeof(req)))
		return -EFAULT;
	if (current->mm != c->mm)
		return -EPERM;
	if (req.flags & ~(PIMID_WAIT_POLL | PIMID_WAIT_PEEK))
		return -EINVAL;
	if (!c->running) {
		memset(&req, 0, sizeof(req));
		req.status = PIMID_ST_IDLE;
		return copy_to_user(arg, &req, sizeof(req)) ? -EFAULT : 0;
	}
	if (req.flags & PIMID_WAIT_PEEK) {      /* the launch runs on: nothing is reaped */
		if (!READ_ONCE(c->ended))
			pimid_check_ctx(c);
		if (!READ_ONCE(c->ended)) {
			memset(&req, 0, sizeof(req));
			req.status = PIMID_ST_RUNNING;
			return copy_to_user(arg, &req, sizeof(req)) ? -EFAULT : 0;
		}
	}
	if (req.flags & PIMID_WAIT_POLL) {
		while (!READ_ONCE(c->ended)) {
			pimid_check_ctx(c);
			if (READ_ONCE(c->ended))
				break;
			if (c->ring)    /* replay mode: the poller serves the faults (a work item may not get the CPU) */
				pimid_fault_service(c);
			if (signal_pending(current))
				return -ERESTARTSYS;
			cond_resched();
			cpu_relax();
		}
	} else {
		ret = wait_event_interruptible(c->wq, READ_ONCE(c->ended));
		if (ret)
			return ret;     /* the launch goes on; WAIT again */
	}
	req.status = c->result.status;
	req.reason = c->result.reason;
	req.fault_pe = c->result.fault_pe;
	req.fault_vector = c->result.fault_vector;
	req.fault_error = c->result.fault_error;
	req.fault_addr = c->result.fault_addr;
	req.fault_rip = c->result.fault_rip;
	req.seq = c->result.seq;
	pimid_fault_settle(c);
	req.pinned_pages = c->pinned_pages;
	req.faults = c->faults;
	req.fault_pages_on_node = c->faults_on_node;
	req.ranges_cached = c->launch_hits;
	req.ranges_pinned = c->launch_misses;
	pimid_reap(c);
	return copy_to_user(arg, &req, sizeof(req)) ? -EFAULT : 0;
}

/* user ring: until seq commands have completed (the completion interrupt wakes the wait), then the completion record */
static long pimid_ring_wait(struct pimid_ctx *c, void __user *arg)
{
	struct pimid_ring_wait req;
	struct pimid_pe_ring_done *dn = c->uring;
	long ret;

	if (copy_from_user(&req, arg, sizeof(req)))
		return -EFAULT;
	if (current->mm != c->mm)
		return -EPERM;
	if (!c->uring_on)
		return -EINVAL;
#define PIMID_RING_DONE(c, s) ((s32)(le32_to_cpu(READ_ONCE((c)->uring->seq)) - (s)) >= 0)
	while (!PIMID_RING_DONE(c, req.seq)) {  /* a second's timeout: the record is read again (a missed interrupt) */
		ret = wait_event_interruptible_timeout(c->wq, PIMID_RING_DONE(c, req.seq), HZ);
		if (ret < 0)
			return ret;
	}
#undef PIMID_RING_DONE
	rmb();
	req.seq = le32_to_cpu(READ_ONCE(dn->seq));
	req.status = le32_to_cpu(READ_ONCE(dn->status));
	req.fault_pe = le32_to_cpu(READ_ONCE(dn->fault_pe));
	req.fault_vector = le32_to_cpu(READ_ONCE(dn->fault_vector));
	req.fault_error = le32_to_cpu(READ_ONCE(dn->fault_error));
	req.reserved = 0;
	req.fault_addr = le64_to_cpu(READ_ONCE(dn->fault_addr));
	req.fault_rip = le64_to_cpu(READ_ONCE(dn->fault_rip));
	return copy_to_user(arg, &req, sizeof(req)) ? -EFAULT : 0;
}

/* the launch in progress ends where its PEs are; WAIT returns PIMID_ST_ABORTED (or how it ended before) */
static long pimid_abort(struct pimid_ctx *c)
{
	if (!c->running && pimid_ring_running(c)) {     /* user ring: the ring's launch, its record then says so */
		writel(PIMID_PE_DB_ABORT, creg(c, PIMID_PE_CTX_DOORBELL));
		return 0;
	}
	if (!c->running)
		return -ENOENT;
	if (!READ_ONCE(c->ended))
		writel(PIMID_PE_DB_ABORT, creg(c, PIMID_PE_CTX_DOORBELL));
	return 0;
}

static long pimid_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	struct pimid_file *pf = f->private_data;
	void __user *up = (void __user *)arg;
	long ret;

	mutex_lock(&pf->lock);
	switch (cmd) {
	case PIMID_IOC_QUERY:
		ret = pimid_query(up);
		break;
	case PIMID_IOC_CREATE_CONTEXT: {
		struct pimid_context_req req;

		if (copy_from_user(&req, up, sizeof(req))) {
			ret = -EFAULT;
			break;
		}
		ret = pimid_ctx_create(pf, &req);
		if (!ret && copy_to_user(up, &req, sizeof(req)))
			ret = -EFAULT;
		break;
	}
	case PIMID_IOC_DESTROY_CONTEXT:
		ret = !pf->ctx ? -ENOENT : current->mm != pf->ctx->mm ? -EPERM : 0;
		if (!ret)
			pimid_ctx_destroy(pf);
		break;
	case PIMID_IOC_LAUNCH:
		ret = pf->ctx ? pimid_launch(pf->ctx, up) : -ENOENT;
		break;
	case PIMID_IOC_WAIT:
		ret = pf->ctx ? pimid_wait(pf->ctx, up) : -ENOENT;
		break;
	case PIMID_IOC_ABORT:
		ret = pf->ctx ? pimid_abort(pf->ctx) : -ENOENT;
		break;
	case PIMID_IOC_LOCAL:
		ret = pimid_local(pf, up);
		break;
	case PIMID_IOC_PLACE:
		ret = pimid_place_ioctl(up);
		break;
	case PIMID_IOC_PIN:
		ret = pf->ctx ? pimid_pin_ioctl(pf->ctx, up) : -ENOENT;
		break;
	case PIMID_IOC_RING_WAIT:
		ret = pf->ctx ? pimid_ring_wait(pf->ctx, up) : -ENOENT;
		break;
	default:
		ret = -ENOTTY;
	}
	mutex_unlock(&pf->lock);
	return ret;
}

static int pimid_open(struct inode *inode, struct file *f)
{
	struct pimid_file *pf;

	if (!pimid_dev)
		return -ENODEV;
	pf = kzalloc(sizeof(*pf), GFP_KERNEL);
	if (!pf)
		return -ENOMEM;
	mutex_init(&pf->lock);
	spin_lock_init(&pf->local_lock);
	f->private_data = pf;
	return 0;
}

/* a close of the file by the context's owner (its close, exec or exit) ends a running launch: the PEs never run on
 * after the process that started them has let go of its context */
static int pimid_flush(struct file *f, fl_owner_t id)
{
	struct pimid_file *pf = f->private_data;

	mutex_lock(&pf->lock);
	if (pf->ctx && task_tgid_nr(current) == pf->ctx->owner_tgid)
		pimid_ctx_release_pins(pf->ctx);
	mutex_unlock(&pf->lock);
	return 0;
}

static int pimid_release(struct inode *inode, struct file *f)
{
	struct pimid_file *pf = f->private_data;

	pimid_ctx_destroy(pf);
	kfree(pf);
	return 0;
}

static const struct file_operations pimid_fops = {
	.owner = THIS_MODULE,
	.open = pimid_open,
	.flush = pimid_flush,
	.release = pimid_release,
	.unlocked_ioctl = pimid_ioctl,
	.mmap = pimid_mmap,
	.compat_ioctl = compat_ptr_ioctl,
};

/* ---- PCI ---- */

static int pimid_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct pimid_dev *d;
	struct pimid_pe_desc *descs;
	dma_addr_t descs_dma;
	unsigned int i, dvec;
	u32 feat;
	int ret;

	if (pimid_dev)
		return -EBUSY;  /* one device: /dev/pimid0 */
	d = devm_kzalloc(&pdev->dev, sizeof(*d), GFP_KERNEL);
	if (!d)
		return -ENOMEM;
	d->pdev = pdev;
	mutex_init(&d->lock);
	ret = pcim_enable_device(pdev);
	if (ret)
		return ret;
	ret = pcim_iomap_regions(pdev, BIT(0), PIMID_NAME);
	if (ret)
		return ret;
	d->regs = pcim_iomap_table(pdev)[0];
	if (readl(d->regs + PIMID_PE_REG_ID) != PIMID_PE_ID) {
		dev_err(&pdev->dev, "not a pimid-pe device\n");
		return -ENODEV;
	}
	d->version = readl(d->regs + PIMID_PE_REG_VERSION);
	if (d->version != PIMID_PE_VERSION) {
		dev_err(&pdev->dev, "device interface %u, this driver knows %u\n", d->version, PIMID_PE_VERSION);
		return -ENODEV;
	}
	d->num_pes = readl(d->regs + PIMID_PE_REG_NUM_PES);
	d->num_ctx = min_t(unsigned int, readl(d->regs + PIMID_PE_REG_NUM_CTX), PIMID_PE_MAX_CONTEXTS);
	d->placement = readl(d->regs + PIMID_PE_REG_PLACEMENT);
	d->units = readl(d->regs + PIMID_PE_REG_UNITS);
	d->pes_per_unit = readl(d->regs + PIMID_PE_REG_PES_PER_UNIT);
	d->unit_pages = readl(d->regs + PIMID_PE_REG_UNIT_PAGES);
	if (!d->num_pes || !d->num_ctx)
		return -ENODEV;
	feat = readl(d->regs + PIMID_PE_REG_FEATURES);
	d->ranges_ok = feat & PIMID_PE_FEAT_RANGES;
	d->flush_ok = feat & PIMID_PE_FEAT_FLUSH;
	/* replayable page faults: the device's mode, and the memory node a faulted page goes to when it asks */
	d->dev_node = NUMA_NO_NODE;
	if (feat & PIMID_PE_FEAT_REPLAY) {
		u32 fm = readl(d->regs + PIMID_PE_REG_FAULT_MODE);
		int nid;

		d->replay = fm & PIMID_PE_FM_REPLAY;
		d->place = d->replay && (fm & PIMID_PE_FM_PLACE_DEVICE);
		for_each_node_state(nid, N_MEMORY) {
			if (!node_state(nid, N_CPU)) {
				d->dev_node = nid;
				break;
			}
		}
		if (d->dev_node != NUMA_NO_NODE) {
			atomic_set(&d->dev_pol.refcnt, 1);
			d->dev_pol.mode = MPOL_PREFERRED;
			d->dev_pol.flags = 0;
			d->dev_pol.nodes = nodemask_of_node(d->dev_node);
			d->dev_pol.home_node = NUMA_NO_NODE;
		}
	}
	/* the launch model; the user ring needs the device's rings and its doorbell pages (BAR 4) */
	d->launch_mode = readl(d->regs + PIMID_PE_REG_LAUNCH_MODE) &
			 (PIMID_LAUNCH_MODE_MASK | PIMID_LAUNCH_RING_IRQ);
	if ((d->launch_mode & PIMID_LAUNCH_MODE_MASK) == PIMID_LAUNCH_USER_RING) {
		if (!(feat & PIMID_PE_FEAT_RING) || !(pci_resource_flags(pdev, 4) & IORESOURCE_MEM) ||
		    pci_resource_len(pdev, 4) < (resource_size_t)d->num_ctx * PAGE_SIZE) {
			dev_err(&pdev->dev, "pimid0: user ring without the device's rings or doorbell pages; launches by system call\n");
			d->launch_mode = PIMID_LAUNCH_DRIVER;
		} else {
			d->db_phys = pci_resource_start(pdev, 4);
		}
	} else if ((d->launch_mode & PIMID_LAUNCH_MODE_MASK) != PIMID_LAUNCH_RESIDENT) {
		d->launch_mode = PIMID_LAUNCH_DRIVER;
	}
	dvec = readl(d->regs + PIMID_PE_REG_VECTORS);
	/* local memory: the first memory node without CPUs, laid out unit by unit from its first frame */
	{
		int nid;

		d->node1 = -1;
		mutex_init(&d->pool_lock);
		INIT_LIST_HEAD(&d->pool_other);
		for_each_node_state(nid, N_MEMORY) {
			if (!node_state(nid, N_CPU)) {
				d->node1 = nid;
				break;
			}
		}
		if (d->node1 >= 0 && d->units && d->unit_pages) {
			unsigned int u;

			d->n1_pfn = node_start_pfn(d->node1);
			d->pool = devm_kcalloc(&pdev->dev, d->units, sizeof(*d->pool), GFP_KERNEL);
			if (!d->pool)
				return -ENOMEM;
			for (u = 0; u < d->units; u++)
				INIT_LIST_HEAD(&d->pool[u].blocks);
			pimid_reserve(d);
		}
	}
	d->pe_used = devm_bitmap_zalloc(&pdev->dev, d->num_pes, GFP_KERNEL);
	d->ctx = devm_kcalloc(&pdev->dev, d->num_ctx, sizeof(*d->ctx), GFP_KERNEL);
	if (!d->pe_used || !d->ctx)
		return -ENOMEM;
	pci_set_master(pdev);
	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(64));
	if (ret)
		return ret;
	/* the descriptors, one coherent array */
	descs = dmam_alloc_coherent(&pdev->dev, d->num_ctx * sizeof(*descs), &descs_dma, GFP_KERNEL);
	if (!descs)
		return -ENOMEM;
	for (i = 0; i < d->num_ctx; i++) {
		struct pimid_ctx *c = &d->ctx[i];

		c->dev = d;
		c->id = i;
		init_waitqueue_head(&c->wq);
		spin_lock_init(&c->slock);
		spin_lock_init(&c->inval_lock);
		mutex_init(&c->fault_lock);
		INIT_WORK(&c->fault_work, pimid_fault_work);
		c->desc = &descs[i];
		c->desc_dma = descs_dma + (dma_addr_t)i * sizeof(*descs);
		writel(1, creg(c, PIMID_PE_CTX_ACK));
	}
	/* every MSI-X vector of the device (context c signals vector c % vectors), else INTx for all (managed: pcim) */
	d->nvec = 0;
	if (dvec >= 1 && dvec <= d->num_ctx)
		d->nvec = pci_alloc_irq_vectors(pdev, dvec, dvec, PCI_IRQ_MSIX);
	if (d->nvec > 0 && d->nvec == dvec) {
		d->vec = devm_kcalloc(&pdev->dev, d->nvec, sizeof(*d->vec), GFP_KERNEL);
		if (!d->vec)
			return -ENOMEM;
		for (i = 0; i < d->nvec; i++) {
			d->vec[i].dev = d;
			d->vec[i].v = i;
			ret = devm_request_irq(&pdev->dev, pci_irq_vector(pdev, i), pimid_irq_vec, 0,
					       PIMID_NAME, &d->vec[i]);
			if (ret)
				return ret;
		}
	} else {
		if (d->nvec > 0)
			pci_free_irq_vectors(pdev);
		d->nvec = pci_alloc_irq_vectors(pdev, 1, 1, PCI_IRQ_LEGACY);
		if (d->nvec < 1)
			return d->nvec ? d->nvec : -ENODEV;
		d->nvec = 0;    /* INTx: every context checked */
		ret = devm_request_irq(&pdev->dev, pci_irq_vector(pdev, 0), pimid_irq_shared, IRQF_SHARED,
				       PIMID_NAME, d);
		if (ret)
			return ret;
	}
	d->misc.minor = MISC_DYNAMIC_MINOR;
	d->misc.name = "pimid0";
	d->misc.fops = &pimid_fops;
	d->misc.mode = 0666;
	d->misc.parent = &pdev->dev;
	pci_set_drvdata(pdev, d);
	pimid_dev = d;
	ret = misc_register(&d->misc);
	if (ret) {
		pimid_dev = NULL;
		return ret;
	}
	if (d->pool)
		dev_info(&pdev->dev, "pimid0: local memory on node %d, %u units of %u pages from frame 0x%lx; %lu pages held for the PEs\n",
			 d->node1, d->units, d->unit_pages, d->n1_pfn, d->harvested);
	if (d->nvec)
		dev_info(&pdev->dev, "pimid0: %u PEs, %u contexts, %d MSI-X vectors\n", d->num_pes, d->num_ctx, d->nvec);
	else
		dev_info(&pdev->dev, "pimid0: %u PEs, %u contexts, one shared interrupt\n", d->num_pes, d->num_ctx);
	if ((d->launch_mode & PIMID_LAUNCH_MODE_MASK) == PIMID_LAUNCH_USER_RING)
		dev_info(&pdev->dev, "pimid0: launches by a user ring and doorbell per context%s\n",
			 (d->launch_mode & PIMID_LAUNCH_RING_IRQ) ? ", completions also by interrupt" : "");
	else if ((d->launch_mode & PIMID_LAUNCH_MODE_MASK) == PIMID_LAUNCH_RESIDENT)
		dev_info(&pdev->dev, "pimid0: launches by system call; the library keeps a resident team of PEs\n");
	if (d->replay)
		dev_info(&pdev->dev, "pimid0: PE page faults replayed%s\n",
			 !d->place ? "" : d->dev_node != NUMA_NO_NODE ? ", faulted pages on the device's memory node" :
			 "; no memory node without CPUs, faulted pages where the kernel puts them");
	return 0;
}

static void pimid_remove(struct pci_dev *pdev)
{
	struct pimid_dev *d = pci_get_drvdata(pdev);

	misc_deregister(&d->misc);
	pimid_dev = NULL;
}

static const struct pci_device_id pimid_ids[] = {
	{ PCI_DEVICE(PIMID_PE_VENDOR_ID, PIMID_PE_DEVICE_ID) },
	{ }
};
MODULE_DEVICE_TABLE(pci, pimid_ids);

static struct pci_driver pimid_driver = {
	.name = PIMID_NAME,
	.id_table = pimid_ids,
	.probe = pimid_probe,
	.remove = pimid_remove,
	.driver.suppress_bind_attrs = true,
};
module_pci_driver(pimid_driver);

MODULE_DESCRIPTION("PIMID PIM processing elements (pimid-pe)");
MODULE_LICENSE("GPL");
