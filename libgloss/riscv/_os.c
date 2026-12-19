// SPDX-License-Identifier: GPL-2.0-only
// 20260504 (c) William Fonkou Tambe

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>

#include "_os.h"
#include "_os_params.h"

#include <machine/syscall.h>
#include <machine/hwdrvirqctrl.h>

#define __hexdigit(D) ({ char d = (D); (d+((d>=10)?('a'-10):'0')); })
#define __printhex(I) ({ \
	typeof(I) Ival = (I); \
	unsigned Isz = sizeof(I); \
	for (unsigned i = 0; i < (2*Isz); ++i) \
		*(volatile char *)SERIAL0_ADDR = \
			__hexdigit((Ival>>(((8*Isz)-4)-(i*4)))&0xf); \
})
__attribute__((noinline)) static void __printdec (uintptr_t i) {
    if (i / 10)
        __printdec(i / 10);
    *(volatile char *)SERIAL0_ADDR = ((i % 10) + '0');
}
__attribute__((noinline)) static void __printstr (char *s) {
	for (char c; c = *s; ++s)
		*(volatile char *)SERIAL0_ADDR = c;
}

// The per-CPU trap stacks are written before being read, so they need
// no clearing at boot: .noinit keeps them out of the .bss memset; aligned
// as the psABI requires of sp, which crt0.S sets to a stack top.
uint8_t __trap_stacks[NCPU][TRAP_STACK_SIZE] __attribute__((noinit, aligned(16)));

// Halt the system, or break into the debugger when the gdbstub is linked-in.
__attribute__((noreturn)) static void __halt (void) {
	// When the gdbstub is linked-in, keep mtvec valid so that
	// the ebreak breaks into the debugger instead of shutting down.
	extern char _gdbstub_active __attribute__((weak));
	if (&_gdbstub_active)
		__asm__ __volatile__ ("ebreak\n" ::: "memory");
	else
		__asm__ __volatile__ ("csrw mtvec, x0; ebreak\n" ::: "memory");
	while(1);
}

bool __trap_exc_ecall_m (void) {
	_savedctx_t *savedctx = _trap_savedctx();
	switch (savedctx->a7) {
		case -1:
			__printstr("==== OOPS CPU"); __printdec(_cpuid());
			__printstr(" 0x"); __printhex(savedctx->epc);
			__printstr(" ====\n");
			__halt();
		default:
			savedctx->a0 = -1;
	}
	return true;
}

void _preempt_disable (void) {
	if (_trap_savedctx()) // Do nothing if handling a trap.
		return;
	if (_thread_cur->irq_disabled++)
		return;
	__asm__ __volatile__ ("csrc mstatus, 0x8\n" ::: "memory"); // Clear mstatus.mie.
}

void _preempt_enable (void) {
	if (_trap_savedctx()) // Do nothing if handling a trap.
		return;
	if (!_thread_cur->irq_disabled) {
		_oops();
		return;
	}
	if (--_thread_cur->irq_disabled)
		return;
	__asm__ __volatile__ ("csrs mstatus, 0x8\n" ::: "memory"); // Set mstatus.mie.
}

_date_t _clkcycles (void) {
#if __riscv_xlen == 64
	uint64_t lo;
	__asm__ __volatile__ ("csrr %0, cycle\n" : "=r"(lo) :: "memory");
	return lo;
#elif __riscv_xlen == 32
	inline uint32_t __clkcycles_hi (void) {
		uint32_t hi;
		__asm__ __volatile__ ("csrr %0, cycleh\n" : "=r"(hi) :: "memory");
		return hi;
	}
	uint32_t lo, hi;
	do {
		hi = __clkcycles_hi();
		__asm__ __volatile__ ("csrr %0, cycle\n" : "=r"(lo) :: "memory");
	} while (hi != __clkcycles_hi());
	return (((uint64_t)hi << 32) | lo);
#else
#error "Unexpected __riscv_xlen"
#endif
}

static void __settimecmp (_date_t e) {
#if __riscv_xlen == 64
	__asm__ __volatile__ (
		"csrw 0x34d, %0\n" /* mtimecmp */
		:: "r"(e)
		:  "memory");
#elif __riscv_xlen == 32
	__asm__ __volatile__ (
		// Set using ordering described in the priviledge isa manual.
		//"csrw 0x34d, %2\n" /* mtimecmp */ /* No smaller than old value */
		"csrw 0x35d, %1\n" /* mtimecmph */ /* No smaller than new value */
		"csrw 0x34d, %0\n" /* mtimecmp */ /* New value */
		:: "r"((uint32_t)e), "r"((uint32_t)(e >> 32))/*, "r"((uint32_t)-1)*/
		:  "memory");
#else
#error "Unexpected __riscv_xlen"
#endif
}

// Per CPU list of timers ordered from nearest to farthest.
// Each element of the array is to be used and modified only by the corresponding CPU.
// It must be modified with IRQs disabled.
static _timer_t *__timer_list[NCPU] = {[0 ... NCPU-1] = 0};

// Orderly insert or re-insert a _timer in __timer_list[_cpuid()].
void _timer_arm (_timer_t *t, _date_t e) {
	_preempt_disable();
	uintptr_t coreid = _cpuid();
	if (t->l.prev) {
		if (!t->l.next || t->cpu != coreid)
			_oops();
		if (t->l.next != &t->l) {
			if (t == __timer_list[coreid])
				__timer_list[coreid] = container_of(t->l.next, _timer_t, l);
			_dlist_del(t->l.prev, t->l.next);
		} else
			__timer_list[coreid] = 0;
	}
	t->cpu = coreid;
	t->e = e;
	if (__timer_list[coreid]) {
		uintptr_t uh = 1; // Determine whether to update __timer_list[coreid].
		_timer_t *th = __timer_list[coreid];
		while (e >= th->e) {
			th = container_of(th->l.next, _timer_t, l);
			if (th == __timer_list[coreid]) {
				uh = 0;
				break;
			}
		}
		_dlist_add(&t->l, th->l.prev, &th->l);
		if (uh && th == __timer_list[coreid])
			__timer_list[coreid] = t;
	} else {
		_dlist_init(&t->l);
		__timer_list[coreid] = t;
	}
	// Unconditionally program the compare value from the nearest _timer, because
	// the unlinking above can silently change which _timer is the nearest; it
	// insures the invariant (mtimecmp == __timer_list[coreid]->e), otherwise a
	// stale earlier compare value would storm this CPU with timer interrupts,
	// which find the nearest _timer un-expired, until it expires.
	__settimecmp(__timer_list[coreid]->e);
	__asm__ __volatile__ ("csrs mie, %0\n" :: "r"(0x80) : "memory"); // Set mie.mtie.
	_preempt_enable();
}

// Remove a _timer from __timer_list[_cpuid()]; does nothing if already removed.
void _timer_disarm (_timer_t *t) {
	if (!t->l.prev)
		return;
	_preempt_disable();
	uintptr_t coreid = _cpuid();
	if (t->cpu != coreid)
		_oops();
	if (t->l.next != &t->l) {
		if (t == __timer_list[coreid]) {
			__timer_list[coreid] = container_of(t->l.next, _timer_t, l);
			__settimecmp(__timer_list[coreid]->e);
		}
		_dlist_del(t->l.prev, t->l.next);
	} else
		__timer_list[coreid] = 0;
	t->l = _DLIST_NIL;
	if (!__timer_list[coreid])
		__asm__ __volatile__ ("csrc mie, %0\n" :: "r"(0x80) : "memory"); // Clear mie.mtie.
	_preempt_enable();
}

// List of registered IRQs.
// A single circular linked-list shared by all CPUs is used,
// so that it is not necessary to register an _irq for each CPU.
static struct {
	uintptr_t lock;
	_irq_t *l;
} __irqs = {0, 0};

// Register an IRQ by adding its _irq to
// the circular linked-list pointed by __irqs.l.
void _irq_register (_irq_t *i) {
	_preempt_disable();
	while (_xchg(&__irqs.lock, 1));
	if (i->l.prev || i->l.next)
		_oops();
	if (__irqs.l) {
		_irq_t *h = __irqs.l;
		_dlist_add(&i->l, h->l.prev, &h->l);
	} else {
		_dlist_init(&i->l);
		__irqs.l = i;
	}
	_xchg(&__irqs.lock, 0);
	_preempt_enable();
}

// Unregister an IRQ by removing its _irq from
// the circular linked-list pointed by __irqs.l.
void _irq_unregister (_irq_t *i) {
	_preempt_disable();
	while (_xchg(&__irqs.lock, 1));
	if (i->l.next != &i->l) {
		if (i == __irqs.l)
			__irqs.l = container_of(i->l.next, _irq_t, l);
		_dlist_del(i->l.prev, i->l.next);
	} else
		__irqs.l = 0;
	i->l = _DLIST_NIL;
	_xchg(&__irqs.lock, 0);
	_preempt_enable();
}

static uintptr_t irqctrl_lock = 0; // Lock used to serialize access to the irqctrl device.

// Triggers an interrupt on the CPU given as argument.
// Returns the CPU number if valid, otherwise returns -1.
static uintptr_t __irq_ipi (uintptr_t cpu) {
	uintptr_t ret;
	do {
		while (_xchg(&irqctrl_lock, 1));
		ret = hwdrvirqctrl_int(cpu);
		_xchg(&irqctrl_lock, 0);
	} while (ret == -2);
	return ret;
}

// Acknowledge interrupt and return its number.
// The argument `en` enable/disable further interrupt delivery to _cpuid().
// Returns -2 if there are no pending interrupt, or -1 for an IPI.
static uintptr_t __irq_ack (uintptr_t en) {
	while (_xchg(&irqctrl_lock, 1));
	uintptr_t ret = hwdrvirqctrl_ack(_cpuid(), en);
	_xchg(&irqctrl_lock, 0);
	return ret;
}

// Enable/Disable the interrupt source given as argument.
// Returns the interrupt source number if valid, otherwise returns -1.
static uintptr_t __irq_ena (uintptr_t src, uintptr_t en) {
	while (_xchg(&irqctrl_lock, 1));
	uintptr_t ret = hwdrvirqctrl_ena(src, en);
	_xchg(&irqctrl_lock, 0);
	return ret;
}

// Default device interrupt, raised by an access to an unmapped address,
// which is reported through __irq_dfltdev() with the address that the device recorded.
__attribute__((weak)) void __irq_dfltdev (uintptr_t addr) {
	__printstr("==== OOPS CPU"); __printdec(_cpuid());
	__printstr(" 0x"); __printhex(_trap_savedctx()->epc);
	__printstr(" dfltdev 0x"); __printhex(addr);
	__printstr(" ====\n");
	__halt();
}

static void __dfltdev_irq (_irq_t *i) {
	__irq_dfltdev(*(volatile uint32_t *)(uintptr_t)DFLTDEV_ADDR);
}

static _IRQ_DEF(__dfltdev, DFLTDEV_IRQ, __dfltdev_irq);

bool __trap_irq (void) {
	_savedctx_t *savedctx = _trap_savedctx();
	uintptr_t coreid = _cpuid();
	switch (savedctx->cause) {
		case (7 /* Machine Timer */ | (1<<(__riscv_xlen-1))):
			_timer_t *t;
			while (t = __timer_list[coreid]) {
				if (_clkcycles() >= t->e) {
					// Unlink an expired _timer, before executing it.
					if (t->l.next != &t->l) {
						__timer_list[coreid] = container_of(t->l.next, _timer_t, l);
						__settimecmp(__timer_list[coreid]->e);
						_dlist_del(t->l.prev, t->l.next);
					} else {
						__timer_list[coreid] = 0;
						__asm__ __volatile__ ("csrc mie, %0\n" :: "r"(0x80) : "memory"); // Clear mie.mtie.
					}
					t->l = _DLIST_NIL;
					t->f(t);
				} else
					break;
			}
			break;
		case (11 /* Machine External */ | (1<<(__riscv_xlen-1))):
			while (_xchg(&__irqs.lock, 1));
			uintptr_t irqsrc = __irq_ack(1);
			if (irqsrc != -2) {
				_irq_t *i = __irqs.l;
				if (i) while (1) {
					if (irqsrc == i->n) {
						_xchg(&__irqs.lock, 0);
						i->f(i);
						while (_xchg(&__irqs.lock, 1));
						if (!i->l.next)
							break;
					}
					i = container_of(i->l.next, _irq_t, l);
					if (i == __irqs.l)
						break;
				}
			}
			_xchg(&__irqs.lock, 0);
			break;
	}
	return false;
}

uintptr_t _mutex_lock (_mutex_t *m, _date_t timeout) {
	_preempt_disable();
	uintptr_t ret = 0;
	if (timeout) {
		while (_xchg(&m->lock, 1));
		if (m->acqcnt) {
			_date_t sleepstart, sleepduration = 0;
			sleeponwq:;
			if (timeout != _DATE_MAX)
				sleepstart = _clkcycles();
			// Plain increment within the wait-queue lock, so that all
			// accesses of the field p use plain loads and stores whose
			// cross-CPU ordering the dcache coherency guarantees.
			while (_xchg(&m->waitq.lock, 1));
			++m->waitq.p;
			_xchg(&m->waitq.lock, 0);
			_xchg(&m->lock, 0);
			// m->waitq.p gets incremented to avoid a race condition
			// after unlocking m->lock with m->acqcnt becoming null,
			// when _thread_schedone(&m->waitq) is called by another thread
			// _mutex_unlock() on another CPU while current thread is here
			// and has not yet put itself on the wait-queue; resulting in
			// current thread missing its wake-up call and never waking up.
			// _thread_sleeponwquntil() decrements it back once current
			// thread is on the wait-queue.
			_thread_sleeponwq(&m->waitq, timeout);
			if (timeout != _DATE_MAX)
				sleepduration = (_clkcycles() - sleepstart);
			while (_xchg(&m->lock, 1));
			if (m->acqcnt) {
				// Another thread acquired the mutex first;
				// sleep again if there is timeout left.
				if (sleepduration < timeout) {
					timeout -= sleepduration;
					goto sleeponwq;
				}
				goto unlock; // Return 0 because the timeout expired.
			}
		}
		goto acquire;
	}
	if (_xchg(&m->lock, 1))
		goto done;
	if (m->acqcnt)
		goto unlock;
	acquire: m->owner = _thread_cur;
	m->acqcnt = 1;
	ret = 1;
	unlock: _xchg(&m->lock, 0);
	done: _preempt_enable();
	return ret;
}

void _mutex_unlock (_mutex_t *m) {
	_preempt_disable();
	while (_xchg(&m->lock, 1));
	m->acqcnt = 0;
	m->owner = 0;
	_thread_schedone(&m->waitq);
	_xchg(&m->lock, 0);
	_preempt_enable();
}

uintptr_t _mutex_lock_recursive (_mutex_t *m, _date_t timeout) {
	if (m->owner == _thread_cur) {
		if (m->acqcnt == -1)
			_oops();
		++m->acqcnt;
		return 1;
	}
	if (_mutex_lock(m, timeout))
		return 1;
	return 0;
}

void _mutex_unlock_recursive (_mutex_t *m) {
	if (m->owner != _thread_cur)
		_oops();
	if (m->acqcnt > 1) {
		--m->acqcnt;
		return;
	}
	_mutex_unlock(m);
}

// Add data to a _fifo_t.
// The arguments buf and sz are respectively the data pointer and its size.
// The argument buf is ignored if null, or if the _fifo_t was _fifo_init() with buf null.
// This function sleeps until there is enough space in the _fifo_t.
// Null is returned if timeout occurred, otherwise the value of the argument sz is returned.
size_t _fifo_put (_fifo_t *f, void *buf, size_t sz, _date_t timeout) {
	_preempt_disable();
	size_t fsz = f->sz;
	if (sz > fsz)
		_oops();
	void put (void) {
		uintptr_t fwidx = f->widx;
		f->widx += sz; // Get adjusted by fsz when (f->ridx >= fsz) in _fifo_get().get().
		void *fbuf = f->buf;
		if (buf && fbuf) {
			if (fwidx >= fsz)
				fwidx -= fsz;
			size_t s = (fsz - fwidx);
			if (sz > s) {
				memcpy(fbuf + fwidx, buf, s);
				memcpy(fbuf, buf + s, (sz - s));
			} else
				memcpy(fbuf + fwidx, buf, sz);
		}
	}
	size_t ret = 0;
	if (timeout) {
		while (_xchg(&f->lock, 1));
		if (((f->widx - f->ridx) + sz) > fsz) {
			_date_t sleepstart, sleepduration = 0;
			sleeponwq:;
			if (timeout != _DATE_MAX)
				sleepstart = _clkcycles();
			// Plain increment within the wait-queue lock as in _mutex_lock().
			while (_xchg(&f->wwaitq.lock, 1));
			++f->wwaitq.p;
			_xchg(&f->wwaitq.lock, 0);
			_xchg(&f->lock, 0);
			// f->wwaitq.p gets incremented to avoid a race condition in a
			// similar manner that it is done and explained in _mutex_lock().
			_thread_sleeponwq(&f->wwaitq, timeout);
			if (timeout != _DATE_MAX)
				sleepduration = (_clkcycles() - sleepstart);
			while (_xchg(&f->lock, 1));
			if (((f->widx - f->ridx) + sz) > fsz) {
				_thread_schedone(&f->wwaitq);
				if (sleepduration < timeout) {
					timeout -= sleepduration;
					goto sleeponwq;
				}
				goto unlock; // Return 0 because it must be write-all or nothing.
			}
		}
		if (sz) {
			put();
			goto updated;
		} else
			goto unlock;
	}
	if (_xchg(&f->lock, 1))
		goto done;
	if (((f->widx - f->ridx) + sz) > fsz)
		goto unlock;
	if (sz)
		put();
	updated: ret = sz;
	_thread_schedone(&f->rwaitq);
	unlock: _xchg(&f->lock, 0);
	done: _preempt_enable();
	return ret;
}

// Remove data from a _fifo_t.
// The arguments buf and sz are respectively the data destination pointer and its size.
// The argument buf is ignored if null, or if the _fifo_t was _fifo_init() with buf null.
// This function sleeps until there is enough data in the _fifo_t, unless (sz == -1), in
// which case whatever is available in the _fifo_t is removed returning the amount retrieved.
// If data can be retrieved from the _fifo_t, the argument peek prevents its removal if true.
// Null is returned if timeout occurred, otherwise the value of the argument sz is returned.
size_t _fifo_get (_fifo_t *f, void *buf, size_t sz, bool peek, _date_t timeout) {
	_preempt_disable();
	bool flush = (sz == -1);
	size_t fsz = f->sz;
	if (!flush && sz > fsz)
		_oops();
	void get (void) {
		uintptr_t fridx = f->ridx;
		if (!peek) {
			f->ridx += sz;
			if (f->ridx >= fsz) {
				// Adjust after modifying f->ridx.
				// (f->ridx <= f->widx) will always be true.
				f->ridx -= fsz;
				f->widx -= fsz;
			}
		}
		void *fbuf = f->buf;
		if (buf && fbuf) {
			if (fridx >= fsz)
				fridx -= fsz;
			size_t s = (fsz - fridx);
			if (sz > s) {
				memcpy(buf, fbuf + fridx, s);
				memcpy(buf + s, fbuf, (sz - s));
			} else
				memcpy(buf, fbuf + fridx, sz);
		}
	}
	size_t ret = 0;
	if (flush || timeout) {
		while (_xchg(&f->lock, 1));
		if (flush)
			sz = (f->widx - f->ridx);
		else if ((f->widx - f->ridx) < sz) {
			_date_t sleepstart, sleepduration = 0;
			sleeponwq:;
			if (timeout != _DATE_MAX)
				sleepstart = _clkcycles();
			// Plain increment within the wait-queue lock as in _mutex_lock().
			while (_xchg(&f->rwaitq.lock, 1));
			++f->rwaitq.p;
			_xchg(&f->rwaitq.lock, 0);
			_xchg(&f->lock, 0);
			// f->rwaitq.p gets incremented to avoid a race condition in a
			// similar manner that it is done and explained in _mutex_lock().
			_thread_sleeponwq(&f->rwaitq, timeout);
			if (timeout != _DATE_MAX)
				sleepduration = (_clkcycles() - sleepstart);
			while (_xchg(&f->lock, 1));
			if ((f->widx - f->ridx) < sz) {
				_thread_schedone(&f->rwaitq);
				if (sleepduration < timeout) {
					timeout -= sleepduration;
					goto sleeponwq;
				}
				goto unlock; // Return 0 because it must be read-all or nothing.
			}
		}
		if (sz) {
			get();
			goto updated;
		} else
			goto unlock;
	}
	if (_xchg(&f->lock, 1))
		goto done;
	if ((f->widx - f->ridx) < sz)
		goto unlock;
	if (sz)
		get();
	updated: ret = sz;
	_thread_schedone(&f->wwaitq);
	unlock: _xchg(&f->lock, 0);
	done: _preempt_enable();
	return ret;
}

size_t _fifo_usage (_fifo_t *f) {
	_preempt_disable();
	while (_xchg(&f->lock, 1));
	size_t ret = (f->widx - f->ridx);
	_xchg(&f->lock, 0);
	_preempt_enable();
	return ret;
}

// Reset a _fifo_t empty, waking up any writers and readers.
void _fifo_rst (_fifo_t *f) {
	_preempt_disable();
	while (_xchg(&f->lock, 1));
	f->widx = 0;
	f->ridx = 0;
	// Wakeup all writers before readers to try avoiding waits.
	_thread_schedall(&f->wwaitq);
	_thread_schedall(&f->rwaitq);
	_xchg(&f->lock, 0);
	_preempt_enable();
}

volatile uintptr_t __ncpu = 0;
// Releases the secondary harts from their boot spin, one at a time: hart i
// starts when it holds (i ^ RENDEZVOUS_MAGIC); see RENDEZVOUS_MAGIC.
volatile uintptr_t __ncpu_rendezvous = 0;
// Return number of CPUs that have booted.
uintptr_t _ncpu (void) {
	return __ncpu;
}

// Reset the system through the interrupt controller; it never returns.
// Interrupts are disabled first so that the local interrupt handlers do
// not interleave with the request, which is retried until the controller
// accepts it, as another cpu can have a transaction open at any moment;
// no lock is taken, a preempted thread may be holding irqctrl_lock.
// Retained through the linker garbage collection so that gdb can always
// set the pc to it; "used" alone does not keep a section from being
// garbage collected.
__attribute__((noreturn, used, retain)) void _sysreset (void) {
	__asm__ __volatile__ ("csrc mstatus, 0x8" ::: "memory");
	hwdrvirqctrl_reset();
}

// Per CPU runqueue.
static struct __runq {
	uintptr_t lock;
	_thread_t *l; // Points to a circular linked list of _thread_t;
	              // Points to the next _thread_t to own the cpu.
	volatile _thread_t *cur; // _thread_t currently owning the cpu.
	uintptr_t cnt; // Number of _thread_t in the circular linked list.
	_date_t scheddate; // Date of next timeslice preemption when non-null.
	_timer_t schedlr; // Used for timeslice preemption of _thread_cur.
} __runq[NCPU] = {[0 ... NCPU-1] = {0, 0, 0, 0, 0, _TIMER_NIL}};

static uintptr_t schedlrhz; // Get set to the value of SCHEDLRHZ.

static void __thread_removefromwq (_thread_t *thrd) {
	_waitq_t *wq = thrd->wq;
	while (_xchg(&wq->lock, 1));
	// Re-check thrd->wq within the lock, as a concurrent
	// remover may have already removed thrd from the _waitq_t.
	if (thrd->wq == wq) {
		if (thrd->l.next != &thrd->l) {
			if (thrd == wq->l)
				wq->l = container_of(thrd->l.next, _thread_t, l);
			_dlist_del(thrd->l.prev, thrd->l.next);
		} else
			wq->l = 0;
		// Cleared within the lock so that concurrent removers re-check reliably.
		thrd->wq = 0;
	}
	_xchg(&wq->lock, 0);
}

void __switchctx (_thread_t *to);

// Callback to wakeup a _thread_t put to sleep by _thread_sleeponwquntil().
static void __thread_wakeup (_timer_t *t) {
	// IRQs are disabled since this function runs in a trap handling.
	_thread_t *thrd = container_of(t, _thread_t, z);
	if (_xchg(&thrd->claim, 1))
		return; // A concurrent _thread_schedoncpu() owns waking up the thread.
	if (_is_thread_running(thrd)) {
		// The thread was already woken up early through _thread_schedoncpu()
		// and has not yet disarmed its _timer in _thread_sleeponwquntil().
		_xchg(&thrd->claim, 0);
		return;
	}
	if (thrd->wq) // If the thread is on a _waitq_t, it gets removed from it.
		__thread_removefromwq(thrd);
	uintptr_t cpu = thrd->cpu;
	if (cpu != _cpuid())
		_oops();
	struct __runq *runq = &__runq[cpu];
	while (_xchg(&runq->lock, 1));
	if (runq->l)
		_dlist_add(&thrd->l, runq->l->l.prev, &runq->l->l);
	else
		_dlist_init(&thrd->l);
	runq->l = container_of(thrd->l.next, _thread_t, l);
	runq->cnt += 1;
	thrd->state = _THREAD_RUNNING;
	_thread_t *curthrd = (_thread_t *)runq->cur;
	runq->cur = thrd;
	_date_t curscheddate = runq->scheddate;
	_date_t clkcycles = _clkcycles();
	if (curthrd && curscheddate > clkcycles)
		curthrd->timeleft = (curscheddate - clkcycles);
	if (runq->cnt > 1) {
		_date_t scheddate = (clkcycles + (schedlrhz / runq->cnt));
		_timer_arm(&runq->schedlr, scheddate);
		runq->scheddate = scheddate;
	} else {
		_timer_disarm(&runq->schedlr);
		runq->scheddate = 0;
	}
	_xchg(&runq->lock, 0);
	_xchg(&thrd->claim, 0);
	__switchctx(thrd);
}

static void __timeslice_preempt (_timer_t *);

// Callback for preempting _thread_cur when receiving an IPI.
void __ipi_preempt (_irq_t *) {
	__timeslice_preempt(0);
}

_irq_t __ipi;

// To be used only by _start().
void __init_multithreading (_thread_t *thrd) {
	_dlist_init(&thrd->l);
	thrd->state = _THREAD_RUNNING;
	thrd->wq = 0;
	// Atomically manipulated variables must always be initialized using an
	// atomic instruction when in runtime-allocated memory, as atomics do not
	// participate in the coherency protocol and would otherwise read the
	// stale value present at their coherency point.
	_xchg(&thrd->claim, 0);
	thrd->ctxsaved = 0; // Currently running; set when first switched-out.
	_timer_init(&thrd->z, __thread_wakeup);
	thrd->timeleft = 0;
	thrd->stack = 0;
	thrd->cpu = 0;
	thrd->pin = false;
	thrd->irq_disabled = 0;
	thrd->savedctx = (_savedctx_t *)-1; // Set so thread is not seen as terminated.
	_irq_init(&__ipi, -1, __ipi_preempt);
	_irq_register(&__ipi);
	_irq_register(&__dfltdev);
	__irq_ack(1); // Enable interrupt delivery.
	_preempt_disable(); // Insure the irqctrl transaction is not interrupted.
	__irq_ena(DFLTDEV_IRQ, 1); // Enable reporting accesses to unmapped addresses.
	_preempt_enable();
	__ncpu += 1;
	__ncpu_rendezvous = (__ncpu ^ RENDEZVOUS_MAGIC); // Release hart 1.
	// Send IPIs to start the other CPUs.
	for (uintptr_t i = 1;; ++i) {
		if (i >= NCPU) // Harts for which (mhartid >= NCPU) park in _start(). TODO: To be removed once percpu support is complete.
			break;
		uintptr_t ncpu = __ncpu;
		if (__irq_ipi(i) == -1)
			break;
		while (ncpu == __ncpu); // Wait for CPU to increment __ncpu.
	}
	// TODO: Initialize percpu data here before using them below.
	// TODO: The number of CPUs needs to be determined here early
	// TODO: and used to allocated just enough percpu data.
	__runq[0].l = thrd;
	__runq[0].cur = thrd;
	__runq[0].cnt = 1;
	for (uintptr_t i = 0; i < __ncpu; ++i)
		_timer_init(&__runq[i].schedlr, __timeslice_preempt);
	schedlrhz = SCHEDLRHZ;
}

// To be used only by _start().
// Cannot use percpu data, as they have not yet been setup.
void __init_secondary_cpu (void) {
	__irq_ack(1); // Acknowledge IPI and enable interrupt delivery.
}

// Create a new _thread_t and initialize its TLS and _thread_t areas.
// The newly created _thread_t state is initially _THREAD_STOPPED
// until used with _thread_sched() or _thread_schedoncpu().
// If stack is null, it gets allocated using stacksz.
_thread_t *_thread_create (void* stack, uintptr_t stacksz, void (*entry)(void *arg), void *arg) {
	bool is_stack_given = (stack ? true : false);
	if (!is_stack_given) {
		stack = malloc(stacksz);
		if (!stack)
			_oops();
	}
	extern char __tdata_start[], __tdata_end[], __tbss_start[], __tbss_end[];
	void* tp = ((stack + stacksz) - (__tbss_end - __tdata_start));
	uintptr_t tdatasz = (__tdata_end - __tdata_start);
	memcpy (tp, __tdata_start, tdatasz);
	memset ((tp + tdatasz), 0, (__tbss_end - __tbss_start));
	_thread_t *thrd = (tp - sizeof(_thread_t));
	thrd->l = _DLIST_NIL;
	thrd->state = _THREAD_STOPPED;
	thrd->wq = 0;
	// Atomic initialization as explained in __init_multithreading().
	_xchg(&thrd->claim, 0);
	thrd->ctxsaved = 1; // The initial context below is ready to be restored.
	_timer_init(&thrd->z, __thread_wakeup);
	thrd->timeleft = 0;
	thrd->stack = (is_stack_given ? 0 : stack);
	thrd->cpu = -(_cpuid() + 1); // Negate to signal __switchctx().
	thrd->pin = false;
	thrd->irq_disabled = 0;
	thrd->savedctx = (((_savedctx_t *)((uintptr_t)thrd &/* RISC-V required stack alignment */~(uintptr_t)15))-1);
	thrd->savedctx->ra = (uintptr_t)_thread_exit;
	thrd->savedctx->s0 = (uintptr_t)arg;
	thrd->savedctx->s1 = (uintptr_t)entry;
	thrd->savedctx->scratch = 0;
	thrd->savedctx->status = 0x8; // Set mstatus.mie to have IRQs initially enabled.
	thrd->savedctx->ucsr = 0; // fcsr and vxsat initially null.
	return thrd;
}

// Move a thread to a cpu, and make it runnable; does nothing if the thread
// is already running: its wake-up is then already accomplished, and moving
// a running thread to another runq is not supported, because the thread
// could be spinning with IRQs disabled on a lock that the caller holds, in
// which case the spinwait that removing a running thread from its runq
// requires would deadlock, as the thread CPU could never take the IPIs
// preempting it; to migrate a running thread, use _thread_stop() first.
// If the thread is on a _waitq_t, it gets removed from it.
// The argument pin, when true, prevents load-balancing from migrating the thread.
// The thread being moved cannot be _thread_cur.
// Note that it does not preempt _thread_cur.
void _thread_schedoncpu (_thread_t *thrd, uintptr_t cpu, bool pin) {
	_preempt_disable();
	// The thread being moved cannot be _thread_cur, because it needs
	// its resume context to already have been saved.
	if (thrd == _thread_cur || _is_thread_terminated(thrd) || cpu >= __ncpu)
		_oops();
	// Serialize with __thread_wakeup() which could concurrently
	// be waking up the thread on the CPU that armed its sleep _timer.
	while (_xchg(&thrd->claim, 1));
	if (thrd->state == _THREAD_RUNNING)
		goto done; // Already running, as described above.
	// While the thread sleep _timer is armed, the thread must resume on the
	// CPU that armed it, so that _thread_sleeponwquntil() disarms it there.
	if (thrd->z.l.prev)
		cpu = thrd->z.cpu;
	if (thrd->wq)
		__thread_removefromwq(thrd);
	if ((intptr_t)thrd->cpu < 0)
		thrd->cpu = -(cpu + 1); // Negate to signal __switchctx().
	else
		thrd->cpu = cpu;
	thrd->pin = pin;
	struct __runq *runq = &__runq[cpu];
	while (_xchg(&runq->lock, 1));
	if (runq->l)
		_dlist_add(&thrd->l, runq->l->l.prev, &runq->l->l);
	else
		_dlist_init(&thrd->l);
	runq->l = thrd;
	runq->cnt += 1;
	thrd->state = _THREAD_RUNNING;
	_thread_t *curthrd = (_thread_t *)runq->cur;
	_date_t curscheddate = runq->scheddate;
	_date_t clkcycles = _clkcycles();
	if (curthrd && curscheddate > clkcycles)
		curthrd->timeleft = (curscheddate - clkcycles);
	if (cpu != _cpuid())
		__irq_ipi(cpu);
	else {
		_timer_arm(&runq->schedlr, clkcycles);
		runq->scheddate = clkcycles;
	}
	_xchg(&runq->lock, 0);
	done: _xchg(&thrd->claim, 0);
	_preempt_enable();
}

// Schedule a thread to run; does nothing if the thread is already running.
// If the thread is on a _waitq_t, it gets removed from it.
// Note that it does not preempt _thread_cur.
void _thread_sched (_thread_t *thrd) {
	uintptr_t cpu;
	if (thrd->z.l.prev) {
		// While the thread sleep _timer is armed, the thread must resume on
		// the CPU that armed it; _thread_schedoncpu() insures that it does.
		_thread_schedoncpu(thrd, thrd->z.cpu, thrd->pin);
	} else if (__ncpu < 2 || thrd->pin) {
		cpu = thrd->cpu;
		_thread_schedoncpu(thrd, (((intptr_t)cpu < 0)?(-cpu-1):cpu), thrd->pin);
	} else { // Find runq with the least number of threads.
		static uintptr_t pnd[NCPU] = {[0 ... NCPU-1] = 0};
		static uintptr_t lock = 0;
		_preempt_disable();
		while (_xchg(&lock, 1)); { // Block executed by one CPU at a time.
			cpu = 0;
			for (uintptr_t i = 0, cnt = -1; i < __ncpu; ++i) {
				uintptr_t n = (__runq[i].cnt + pnd[i]);
				if (!n) {
					cpu = i;
					break;
				}
				if (n < cnt) {
					cnt = n;
					cpu = i;
				}
			}
			++pnd[cpu]; // Compensate until __runq[cpu].cnt gets incremented.
		} _xchg(&lock, 0);
		_thread_schedoncpu(thrd, cpu, thrd->pin);
		// pnd[] is only ever accessed within the lock using plain loads and
		// stores, as atomics do not participate in the coherency protocol
		// and plain reads would not observe atomic writes.
		while (_xchg(&lock, 1));
		--pnd[cpu];
		_xchg(&lock, 0);
		_preempt_enable();
	}
}

// Force-stop a thread if it is running.
// Note that it does not preempt _thread_cur.
// _thread_sched() or _thread_schedoncpu() can resume the thread.
void _thread_stop (_thread_t *thrd) {
	_preempt_disable();
	if (thrd->wq)
		__thread_removefromwq(thrd);
	// If thrd state is already _THREAD_RUNNING, remove it from its runq.
	if (thrd->state == _THREAD_RUNNING) {
		uintptr_t cpu = thrd->cpu;
		struct __runq *runq = &__runq[cpu];
		while (_xchg(&runq->lock, 1));
		if (thrd->l.next != &thrd->l) {
			if (thrd == runq->l)
				runq->l = container_of(thrd->l.next, _thread_t, l);
			_dlist_del(thrd->l.prev, thrd->l.next);
		} else
			runq->l = 0;
		runq->cnt -= 1;
		_xchg(&runq->lock, 0);
		if (cpu != _cpuid()) while (thrd == runq->cur) {
			// Send IPI and spinwait until thrd is no longer running on the CPU.
			__irq_ipi(cpu);
		}
		thrd->state = _THREAD_STOPPED;
		thrd->l = _DLIST_NIL;
	} else if (thrd->state != _THREAD_STOPPED)
		_oops();
	_preempt_enable();
}

// Terminate a thread by calling _thread_stop() on it and preparing it for _thread_dispose().
// _thread_sched() or _thread_schedoncpu() can no longer resume the thread.
void _thread_kill (_thread_t *thrd) {
	_preempt_disable();
	_thread_stop(thrd);
	thrd->savedctx = 0; // Set null to signal terminated.
	_preempt_enable();
}

// Free memory used by a terminated _thread_t returned by _thread_create().
void _thread_dispose (_thread_t *thrd) {
	if (!_is_thread_terminated(thrd))
		_oops();
	// When the gdbstub is linked-in, let it purge its references to
	// the thread (ie: its parked bookkeeping and the __gdbstub_tp
	// selection), as the memory holding the _thread_t is freed below.
	extern void _gdbstub_thread_disposed (_thread_t *thrd) __attribute__((weak));
	if (_gdbstub_thread_disposed)
		_gdbstub_thread_disposed(thrd);
	if (thrd->stack)
		free(thrd->stack);
}

// Sleep until the expiration date given as argument.
// If the expiration date given is -1, _thread_cur sleeps
// indefinitely until it is woken up by _thread_sched().
// Put _thread_cur on _waitq_t if wq is non-null.
void _thread_sleeponwquntil (_waitq_t *wq, _date_t e) {
	_preempt_disable();
	if (!_thread_cur)
		_oops();
	if (e != _DATE_MAX)
		_timer_arm(&_thread_cur->z, e);
	uintptr_t cpu = _thread_cur->cpu;
	if (cpu != _cpuid())
		_oops();
	struct __runq *runq = &__runq[cpu];
	while (_xchg(&runq->lock, 1));
	_thread_t *nxtthrd;
	if (_thread_cur->l.next != &_thread_cur->l) {
		if (_thread_cur == runq->l || runq->cnt < 2)
			_oops(); // runq->l should be pointing to the next _thread_t and not _thread_cur.
		nxtthrd = runq->l;
		_dlist_del(_thread_cur->l.prev, _thread_cur->l.next);
		runq->l = container_of(nxtthrd->l.next, _thread_t, l);
	} else {
		if (_thread_cur != runq->l || runq->cnt != 1)
			_oops();
		nxtthrd = 0;
		runq->l = 0;
	}
	runq->cnt -= 1;
	runq->cur = nxtthrd;
	_thread_cur->state = _THREAD_STOPPED;
	if (runq->cnt > 1) {
		// The next thread runs for the time it had left when a thread woken up
		// preempted it, bounded by a slice, otherwise for a slice; adding the time
		// left to a slice instead would let it grow at every such preemption, and
		// delay the other threads beyond SCHEDLRHZ.
		_date_t slice = (schedlrhz / runq->cnt);
		if (nxtthrd->timeleft && nxtthrd->timeleft < slice)
			slice = nxtthrd->timeleft;
		_date_t scheddate = (_clkcycles() + slice);
		nxtthrd->timeleft = 0;
		_timer_arm(&runq->schedlr, scheddate);
		runq->scheddate = scheddate;
	} else {
		_timer_disarm(&runq->schedlr);
		runq->scheddate = 0;
	}
	_xchg(&runq->lock, 0);
	if (wq) {
		_thread_cur->wq = wq; // Must be set before wq->l.
		while (_xchg(&wq->lock, 1));
		if (wq->l)
			_dlist_add(&_thread_cur->l, ((_thread_t *)wq->l)->l.prev, &((_thread_t *)wq->l)->l);
		else {
			_dlist_init(&_thread_cur->l);
			wq->l = _thread_cur;
		}
		// Current thread is now on the wait-queue; decrement wq->p which was
		// incremented before calling this function, as explained in _mutex_lock().
		// The decrement is guarded so that users of a custom _waitq_t which
		// do not use the wq->p protocol cannot make it wrap around.
		if (wq->p)
			--wq->p; // Plain decrement; wq->lock is held.
		_xchg(&wq->lock, 0);
	} else
		_thread_cur->l = _DLIST_NIL;
	__switchctx(nxtthrd); // Will halt if nxtthrd is null.
	// Executed when the thread resumes; IRQs are still disabled, and the
	// thread is running on the CPU that armed its sleep _timer, either
	// because that CPU woke it up through __thread_wakeup(), or because
	// _thread_schedoncpu() insures that a thread resumes on that CPU
	// while its sleep _timer is armed.
	if (e != _DATE_MAX)
		_timer_disarm(&_thread_cur->z); // Does nothing if it already expired.
	_preempt_enable();
}

// Call _thread_sched() on the thread that was first added to the waitq.
// Note that it does not preempt _thread_cur.
void _thread_schedone (_waitq_t *wq) {
	_preempt_disable();
	_thread_t *thrd;
	while (1) { // Avoid a race condition until wq->l is true.
		// wq->p must be read before wq->l using ordered (volatile) reads:
		// a thread about to wait (see _mutex_lock()) adds itself to the
		// wait-queue before decrementing wq->p, hence, when wq->p reads
		// null, the read of wq->l that follows is conclusive; reading in
		// the opposite order could miss a thread which added itself to
		// the wait-queue and decremented wq->p between the two reads.
		uintptr_t p = *(volatile uintptr_t *)&wq->p;
		if ((thrd = *(_thread_t *volatile *)&wq->l) || !p)
			break;
		asm volatile("" ::: "memory");
	}
	if (thrd) // _thread_sched() removes the _thread_t from the _waitq_t.
		_thread_sched(thrd);
	_preempt_enable();
}

// Call _thread_sched() on all threads in the waitq,
// starting with the thread that was first added to the waitq.
// Note that it does not preempt _thread_cur.
void _thread_schedall (_waitq_t *wq) {
	_preempt_disable();
	_thread_t *thrd;
	while (1) { // Avoid a race condition until wq->l is true.
		// wq->p read before wq->l as explained in _thread_schedone().
		uintptr_t p = *(volatile uintptr_t *)&wq->p;
		if ((thrd = *(_thread_t *volatile *)&wq->l) || !p)
			break;
		asm volatile("" ::: "memory");
	}
	while (thrd) // _thread_sched() removes the _thread_t from the _waitq_t.
		_thread_sched(thrd), thrd = wq->l;
	_preempt_enable();
}

static void __thread_cur_preempt (uintptr_t cpu) {
	void ___switchctx (_thread_t *to) {
		if (!_thread_cur)
			__asm__ __volatile__ ("csrw mscratch, x0\n" ::: "memory");
		else if (_is_thread_terminated(_thread_cur))
			__asm__ __volatile__ ("li tp, 0\n" ::: "memory");
		__switchctx(to);
	}
	struct __runq *runq = &__runq[cpu];
	while (_xchg(&runq->lock, 1));
	_thread_t *nxtthrd = runq->l;
	if (!nxtthrd) {
		runq->cur = 0;
		if (runq->scheddate) {
			_timer_disarm(&runq->schedlr);
			runq->scheddate = 0;
		}
		_xchg(&runq->lock, 0);
		___switchctx(0);
		goto done;
	}
	runq->l = container_of(nxtthrd->l.next, _thread_t, l);
	runq->cur = nxtthrd;
	if (nxtthrd != _thread_cur) {
		if (runq->cnt > 1) {
			// As in _thread_sleeponwquntil(): the time left, bounded by a slice.
			_date_t slice = (schedlrhz / runq->cnt);
			if (nxtthrd->timeleft && nxtthrd->timeleft < slice)
				slice = nxtthrd->timeleft;
			_date_t scheddate = (_clkcycles() + slice);
			nxtthrd->timeleft = 0;
			_timer_arm(&runq->schedlr, scheddate);
			runq->scheddate = scheddate;
		} else {
			_timer_disarm(&runq->schedlr);
			runq->scheddate = 0;
		}
		_xchg(&runq->lock, 0);
		___switchctx(nxtthrd);
	} else {
		_timer_disarm(&runq->schedlr);
		runq->scheddate = 0;
		_xchg(&runq->lock, 0);
	}
	done:;
}

// Preempt thread currently running on a cpu.
void _thread_preempt (uintptr_t cpu) {
	_preempt_disable();
	if (cpu >= __ncpu)
		_oops();
	if (cpu != _cpuid()) {
		// Send IPI to preempt thread running on the CPU.
		__irq_ipi(cpu);
		// No need to wait, because it could still
		// be the same thread running on the CPU.
		goto done;
	}
	__thread_cur_preempt(cpu);
	done: _preempt_enable();
}

// Callback for timeslice preemption of _thread_cur.
static void __timeslice_preempt (_timer_t *) {
	// IRQs are disabled since this function runs in a trap handling.
	__thread_cur_preempt(_cpuid());
}

// Terminate _thread_cur by calling _thread_stop() on it and preparing it for _thread_dispose().
// _thread_sched() or _thread_schedoncpu() can no longer resume the thread.
void _thread_exit (void) {
	_preempt_disable();
	_thread_kill(_thread_cur);
	_thread_yield();
	_oops();
}

// unimplemented exceptions.
// Weak so that a library (ie: libgdbstub.a) can override them.
__attribute__((weak)) bool __trap_exc_insn_misaligned (void) { while(1); }
__attribute__((weak)) bool __trap_exc_insn_afault (void) { while(1); }
__attribute__((weak)) bool __trap_exc_insn_illegal (void) { while(1); }
__attribute__((weak)) bool __trap_exc_break (void) { while(1); }
__attribute__((weak)) bool __trap_exc_load_misaligned (void) { while(1); }
__attribute__((weak)) bool __trap_exc_load_afault (void) { while(1); }
__attribute__((weak)) bool __trap_exc_store_misaligned (void) { while(1); }
__attribute__((weak)) bool __trap_exc_store_afault (void) { while(1); }
__attribute__((weak)) bool __trap_exc_ecall_u (void) { while(1); }
__attribute__((weak)) bool __trap_exc_ecall_s (void) { while(1); }
__attribute__((weak)) bool __trap_exc_insn_pfault (void) { while(1); }
__attribute__((weak)) bool __trap_exc_load_pfault (void) { while(1); }
__attribute__((weak)) bool __trap_exc_store_pfault (void) { while(1); }
__attribute__((weak)) bool __trap_exc_inv (void) { while(1); }

// Boot hook, called by _start() once .data has been saved or restored and
// before .bss gets cleared; weak so that a library (ie: libgdbstub.a) can
// override it. Register tp is not yet set when it runs.
__attribute__((weak)) void __gdbstub_boot (void) {}
