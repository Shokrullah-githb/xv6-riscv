#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"

struct cpu cpus[NCPU];

struct proc proc[NPROC];

struct proc *initproc;

int nextpid = 1;
struct spinlock pid_lock;

extern struct spinlock tickslock;
extern uint ticks;

extern void forkret(void);
static void freeproc(struct proc *p);

extern char trampoline[];

// Protects parent-child relationships.
struct spinlock wait_lock;

#ifdef SCHEDULER_MLFQ

// Protects scheduler decisions across CPUs.
static struct spinlock scheduler_lock;

// Last process selected from the RR queue.
static int rr_last_index;

// Linear Congruential Generator state.
static uint lcg_state = 1;

struct sjf_candidate {
  struct proc *p;
  int burst_time;
  int confidence;
};

// Generate a pseudo-random number between 0 and 99.
// LCG: X(n+1) = (a * X(n) + c) mod m
// a = 1103515245, c = 12345, m = 2^31
static uint
lcg_random_100(void)
{
  lcg_state = (uint)(((uint64)1103515245 * lcg_state + 12345)
                     % 2147483648ULL);

  return lcg_state % 100;
}

// Select the next runnable process from queue 1 using Round Robin.
// Returns with the selected process lock held.
static struct proc *
pick_rr_queue(void)
{
  struct proc *p;

  for (int step = 1; step <= NPROC; step++) {
    int index = (rr_last_index + step) % NPROC;

    p = &proc[index];
    acquire(&p->lock);

    if (p->state == RUNNABLE && p->queue == QUEUE_RR) {
      p->state = RUNNING;
      p->wait_ticks = 0;
      p->ticks_used = 0;

      rr_last_index = index;
      return p;
    }

    release(&p->lock);
  }

  return 0;
}

// Select a process from queue 2 using probabilistic SJF.
// Returns with the selected process lock held.
static struct proc *
pick_sjf_queue(void)
{
  struct proc *p;
  struct sjf_candidate candidates[NPROC];
  int count = 0;

  // Collect runnable processes from the SJF queue.
  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);

    if (p->state == RUNNABLE && p->queue == QUEUE_SJF) {
      candidates[count].p = p;
      candidates[count].burst_time = p->burst_time;
      candidates[count].confidence = p->confidence;
      count++;
    }

    release(&p->lock);
  }

  if (count == 0)
    return 0;

  // Sort candidates by Burst Time in ascending order.
  for (int i = 1; i < count; i++) {
    struct sjf_candidate key = candidates[i];
    int j = i - 1;

    while (j >= 0 &&
           candidates[j].burst_time > key.burst_time) {
      candidates[j + 1] = candidates[j];
      j--;
    }

    candidates[j + 1] = key;
  }

  // Check candidates in SJF order.
  // The last candidate is selected unconditionally.
  for (int i = 0; i < count; i++) {
    int confidence = candidates[i].confidence;

    if (confidence < 0)
      confidence = 0;

    if (confidence > 100)
      confidence = 100;

    if (i == count - 1 ||
        lcg_random_100() <= (uint)confidence) {

      p = candidates[i].p;
      acquire(&p->lock);

      if (p->state == RUNNABLE &&
          p->queue == QUEUE_SJF) {

        p->state = RUNNING;
        p->wait_ticks = 0;
        p->ticks_used = 0;

        return p;
      }

      release(&p->lock);
      return 0;
    }
  }

  return 0;
}

// Select the oldest runnable process from queue 3.
// Returns with the selected process lock held.
static struct proc *
pick_fcfs_queue(void)
{
  struct proc *p;
  struct proc *oldest = 0;
  uint oldest_entry_tick = 0;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);

    if (p->state == RUNNABLE && p->queue == QUEUE_FCFS) {
      if (oldest == 0 ||
          (int)(p->queue_entry_tick - oldest_entry_tick) < 0) {
        oldest = p;
        oldest_entry_tick = p->queue_entry_tick;
      }
    }

    release(&p->lock);
  }

  if (oldest == 0)
    return 0;

  acquire(&oldest->lock);

  if (oldest->state == RUNNABLE &&
      oldest->queue == QUEUE_FCFS) {

    oldest->state = RUNNING;
    oldest->wait_ticks = 0;

    return oldest;
  }

  release(&oldest->lock);
  return 0;
}

// Choose the highest-priority queue that has runnable processes.
// Returns with the selected process lock held.
static struct proc *
pick_mlfq_process(void)
{
  struct proc *p;
  int highest_queue = QUEUE_FCFS + 1;

  // Find the highest-priority queue with a runnable process.
  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);

    if (p->state == RUNNABLE &&
        p->queue >= QUEUE_RR &&
        p->queue <= QUEUE_FCFS &&
        p->queue < highest_queue) {
      highest_queue = p->queue;
    }

    release(&p->lock);
  }

  if (highest_queue == QUEUE_RR)
    return pick_rr_queue();

  if (highest_queue == QUEUE_SJF)
    return pick_sjf_queue();

  if (highest_queue == QUEUE_FCFS)
    return pick_fcfs_queue();

  return 0;
}

#endif

// Allocate a page for each process's kernel stack.
void
proc_mapstacks(pagetable_t kpgtbl)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    char *pa = kalloc();

    if (pa == 0)
      panic("kalloc");

    uint64 va = KSTACK((int)(p - proc));
    kvmmap(kpgtbl, va, (uint64)pa, PGSIZE, PTE_R | PTE_W);
  }
}

// Initialize the process table.
void
procinit(void)
{
  struct proc *p;

  initlock(&pid_lock, "nextpid");
  initlock(&wait_lock, "wait_lock");

#ifdef SCHEDULER_MLFQ
  initlock(&scheduler_lock, "scheduler");
  rr_last_index = NPROC - 1;
  lcg_state = 1;
#endif

  for (p = proc; p < &proc[NPROC]; p++) {
    initlock(&p->lock, "proc");
    p->state = UNUSED;
    p->kstack = KSTACK((int)(p - proc));
  }
}

// Must be called with interrupts disabled.
int
cpuid()
{
  int id = r_tp();
  return id;
}

// Return this CPU's cpu struct.
// Interrupts must be disabled.
struct cpu *
mycpu(void)
{
  int id = cpuid();
  struct cpu *c = &cpus[id];
  return c;
}

// Return the current struct proc *, or zero if none.
struct proc *
myproc(void)
{
  push_off();
  struct cpu *c = mycpu();
  struct proc *p = c->proc;
  pop_off();

  return p;
}

int
allocpid()
{
  int pid;

  acquire(&pid_lock);
  pid = nextpid;
  nextpid = nextpid + 1;
  release(&pid_lock);

  return pid;
}

// Allocate an UNUSED process.
static struct proc *
allocproc(void)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);

    if (p->state == UNUSED)
      goto found;

    release(&p->lock);
  }

  return 0;

found:
  p->pid = allocpid();

  // Legacy scheduler fields.
  p->priority = 0;
  p->ticks_used = 0;

  // Hybrid MLFQ fields.
  p->queue = QUEUE_FCFS;
  p->queue_entry_tick = 0;
  p->wait_ticks = 0;
  p->burst_time = 2;
  p->confidence = 50;

  p->state = USED;

  if ((p->trapframe = (struct trapframe *)kalloc()) == 0) {
    freeproc(p);
    release(&p->lock);
    return 0;
  }

  p->pagetable = proc_pagetable(p);

  if (p->pagetable == 0) {
    freeproc(p);
    release(&p->lock);
    return 0;
  }

  memset(&p->context, 0, sizeof(p->context));
  p->context.ra = (uint64)forkret;
  p->context.sp = p->kstack + PGSIZE;

  return p;
}

// Free a process structure and its resources.
// p->lock must be held.
static void
freeproc(struct proc *p)
{
  if (p->trapframe)
    kfree((void *)p->trapframe);

  p->trapframe = 0;

  if (p->pagetable)
    proc_freepagetable(p->pagetable, p->sz);

  p->pagetable = 0;
  p->sz = 0;
  p->pid = 0;
  p->name[0] = 0;
  p->chan = 0;
  p->killed = 0;
  p->xstate = 0;

  p->priority = 0;
  p->ticks_used = 0;

  p->queue = 0;
  p->queue_entry_tick = 0;
  p->wait_ticks = 0;
  p->burst_time = 0;
  p->confidence = 0;

  p->state = UNUSED;
}

// Create a user page table.
pagetable_t
proc_pagetable(struct proc *p)
{
  pagetable_t pagetable;

  pagetable = uvmcreate();

  if (pagetable == 0)
    return 0;

  if (mappages(pagetable, TRAMPOLINE, PGSIZE,
               (uint64)trampoline, PTE_R | PTE_X) < 0) {
    uvmfree(pagetable, 0);
    return 0;
  }

  if (mappages(pagetable, TRAPFRAME, PGSIZE,
               (uint64)(p->trapframe), PTE_R | PTE_W) < 0) {
    uvmunmap(pagetable, TRAMPOLINE, 1, 0);
    uvmfree(pagetable, 0);
    return 0;
  }

  return pagetable;
}

// Free a process's page table.
void
proc_freepagetable(pagetable_t pagetable, uint64 sz)
{
  uvmunmap(pagetable, TRAMPOLINE, 1, 0);
  uvmunmap(pagetable, TRAPFRAME, 1, 0);
  uvmfree(pagetable, sz);
}

// Set up the first user process.
void
userinit(void)
{
  struct proc *p;
  uint now;

  acquire(&tickslock);
  now = ticks;
  release(&tickslock);

  p = allocproc();
  initproc = p;

  p->cwd = namei("/");

  p->queue = QUEUE_RR;
  p->queue_entry_tick = now;
  p->wait_ticks = 0;
  p->ticks_used = 0;

  p->state = RUNNABLE;

  release(&p->lock);
}

// Grow or shrink user memory.
int
growproc(int n)
{
  uint64 sz;
  struct proc *p = myproc();

  sz = p->sz;

  if (n > 0) {
    if (sz + n > TRAPFRAME)
      return -1;

    if ((sz = uvmalloc(p->pagetable, sz, sz + n, PTE_W)) == 0)
      return -1;

  } else if (n < 0) {
    sz = uvmdealloc(p->pagetable, sz, sz + n);
  }

  p->sz = sz;
  return 0;
}

// Create a child process.
int
kfork(void)
{
  int i, pid;
  uint now;

  struct proc *np;
  struct proc *p = myproc();

  if ((np = allocproc()) == 0)
    return -1;

  if (uvmcopy(p->pagetable, np->pagetable, p->sz) < 0) {
    freeproc(np);
    release(&np->lock);
    return -1;
  }

  np->sz = p->sz;

  *(np->trapframe) = *(p->trapframe);
  np->trapframe->a0 = 0;

  for (i = 0; i < NOFILE; i++) {
    if (p->ofile[i])
      np->ofile[i] = filedup(p->ofile[i]);
  }

  np->cwd = idup(p->cwd);
  safestrcpy(np->name, p->name, sizeof(p->name));

  pid = np->pid;

  release(&np->lock);

  acquire(&wait_lock);
  np->parent = p;
  release(&wait_lock);

  acquire(&tickslock);
  now = ticks;
  release(&tickslock);

  acquire(&np->lock);

  // Ordinary child processes start in FCFS.
  np->queue = QUEUE_FCFS;
  np->queue_entry_tick = now;
  np->wait_ticks = 0;
  np->ticks_used = 0;

  np->state = RUNNABLE;

  release(&np->lock);

  return pid;
}

// Pass abandoned children to init.
void
reparent(struct proc *p)
{
  struct proc *pp;

  for (pp = proc; pp < &proc[NPROC]; pp++) {
    if (pp->parent == p) {
      pp->parent = initproc;
      wakeup(initproc);
    }
  }
}

// Exit the current process.
void
kexit(int status)
{
  struct proc *p = myproc();

  if (p == initproc)
    panic("init exiting");

  for (int fd = 0; fd < NOFILE; fd++) {
    if (p->ofile[fd]) {
      struct file *f = p->ofile[fd];
      fileclose(f);
      p->ofile[fd] = 0;
    }
  }

  begin_op();
  iput(p->cwd);
  end_op();
  p->cwd = 0;

  acquire(&wait_lock);

  reparent(p);
  wakeup(p->parent);

  acquire(&p->lock);

  p->xstate = status;
  p->state = ZOMBIE;

  release(&wait_lock);

  sched();
  panic("zombie exit");
}

// Wait for a child process to exit.
int
kwait(uint64 addr)
{
  struct proc *pp;
  int havekids, pid;
  struct proc *p = myproc();

  acquire(&wait_lock);

  for (;;) {
    havekids = 0;

    for (pp = proc; pp < &proc[NPROC]; pp++) {
      if (pp->parent == p) {
        acquire(&pp->lock);
        havekids = 1;

        if (pp->state == ZOMBIE) {
          pid = pp->pid;

          if (addr != 0 &&
              copyout(p->pagetable, p->sz, addr,
                      (char *)&pp->xstate,
                      sizeof(pp->xstate)) < 0) {
            release(&pp->lock);
            release(&wait_lock);
            return -1;
          }

          pp->parent = 0;
          freeproc(pp);

          release(&pp->lock);
          release(&wait_lock);

          return pid;
        }

        release(&pp->lock);
      }
    }

    if (!havekids || killed(p)) {
      release(&wait_lock);
      return -1;
    }

    sleep_prepare(p);
    release(&wait_lock);
    sleep();
    acquire(&wait_lock);
  }
}

// Per-CPU process scheduler.
void
scheduler(void)
{
  struct proc *p;
  struct cpu *c = mycpu();

  c->proc = 0;

  for (;;) {
    intr_on();
    intr_off();

#ifdef SCHEDULER_MLFQ

    // Serialize scheduling decisions across CPUs.
    acquire(&scheduler_lock);

    p = pick_mlfq_process();

    if (p != 0) {
      // p->lock is still held here.
      c->proc = p;

      release(&scheduler_lock);

      swtch(&c->context, &p->context);

      mycpu()->intena = 0;
      c->proc = 0;

      release(&p->lock);
    } else {
      release(&scheduler_lock);
      asm volatile("wfi");
    }

#else

    // Default xv6 Round Robin scheduler.
    int found = 0;

    for (p = proc; p < &proc[NPROC]; p++) {
      acquire(&p->lock);

      if (p->state == RUNNABLE) {
        p->state = RUNNING;
        c->proc = p;

        swtch(&c->context, &p->context);

        mycpu()->intena = 0;
        c->proc = 0;

        found = 1;
      }

      release(&p->lock);
    }

    if (found == 0)
      asm volatile("wfi");

#endif
  }
}

// Switch to scheduler.
// Must hold only p->lock and have changed proc->state.
void
sched(void)
{
  int intena;
  struct proc *p = myproc();

  if (!holding(&p->lock))
    panic("sched p->lock");

  if (mycpu()->noff != 1)
    panic("sched locks");

  if (p->state == RUNNING)
    panic("sched RUNNING");

  if (intr_get())
    panic("sched interruptible");

  intena = mycpu()->intena;
  swtch(&p->context, &mycpu()->context);
  mycpu()->intena = intena;
}

// Safely read the global clock.
static uint
get_ticks_snapshot(void)
{
  uint now;

  // clockintr may already hold tickslock when calling wakeup().
  if (holding(&tickslock))
    return ticks;

  acquire(&tickslock);
  now = ticks;
  release(&tickslock);

  return now;
}

// Give up the CPU.
void
yield(void)
{
  struct proc *p = myproc();
  uint now = get_ticks_snapshot();

  acquire(&p->lock);

  // If an FCFS process voluntarily releases the CPU,
  // update its arrival time in the ready queue.
  if (p->queue == QUEUE_FCFS)
    p->queue_entry_tick = now;

  p->wait_ticks = 0;
  p->state = RUNNABLE;

  sched();
  release(&p->lock);
}

// Account for timer ticks and perform aging.
// Return 1 when the current process must yield.
int
mlfq_tick(void)
{
  struct proc *p;
  struct proc *current = myproc();
  uint now;
  int should_yield = 0;

  acquire(&tickslock);
  now = ticks;
  release(&tickslock);

  // The global clock is advanced by CPU 0.
  // Therefore only CPU 0 updates process waiting times.
  if (cpuid() == 0) {
    for (p = proc; p < &proc[NPROC]; p++) {
      acquire(&p->lock);

      if (p->state == RUNNABLE &&
          (p->queue == QUEUE_SJF ||
           p->queue == QUEUE_FCFS)) {

        p->wait_ticks++;

        if (p->wait_ticks >= MLFQ_AGING_TICKS) {
          // Promote one queue level.
          p->queue--;

          p->wait_ticks = 0;
          p->queue_entry_tick = now;
        }
      }

      release(&p->lock);
    }
  }

  // Only queue 1 uses a time quantum.
  if (current != 0) {
    acquire(&current->lock);

    if (current->state == RUNNING &&
        current->queue == QUEUE_RR) {

      current->ticks_used++;

      if (current->ticks_used >= MLFQ_RR_QUANTUM) {
        current->ticks_used = 0;
        should_yield = 1;
      }
    }

    release(&current->lock);
  }

  return should_yield;
}

// A fork child's first scheduling switches to forkret.
void
forkret(void)
{
  extern char userret[];
  static int first = 1;
  struct proc *p = myproc();

  release(&p->lock);

  if (first) {
    first = 0;

    fsinit(ROOTDEV);

    p->trapframe->a0 =
        kexec("/init", (char *[]){"/init", 0});

    if (p->trapframe->a0 == -1)
      panic("exec");
  }

  prepare_return();

  uint64 satp = MAKE_SATP(p->pagetable);
  uint64 trampoline_userret = TRAMPOLINE + (userret - trampoline);

  ((void (*)(uint64))trampoline_userret)(satp);
}

// Register current process as waiting for wakeups on chan.
void
sleep_prepare(void *chan)
{
  struct proc *p = myproc();

  acquire(&p->lock);

  if (chan == 0)
    panic("sleep_prepare: zero chan");

  p->chan = chan;

  release(&p->lock);
}

// Put the current process to sleep.
void
sleep(void)
{
  struct proc *p = myproc();

  acquire(&p->lock);

  if (p->chan != 0) {
    p->state = SLEEPING;
    p->wait_ticks = 0;
    sched();
  }

  release(&p->lock);
}

// Wake up all processes sleeping on chan.
void
wakeup(void *chan)
{
  struct proc *p;
  uint now = get_ticks_snapshot();

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);

    if (p->chan == chan) {
      p->chan = 0;

      if (p->state == SLEEPING) {
        p->state = RUNNABLE;

        // A process re-enters its current queue here.
        p->queue_entry_tick = now;
        p->wait_ticks = 0;
      }
    }

    release(&p->lock);
  }
}

// Kill the process with the given pid.
int
kkill(int pid)
{
  struct proc *p;
  uint now;

  if (pid == 0)
    return -1;

  now = get_ticks_snapshot();

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);

    if (p->pid == pid) {
      p->killed = 1;

      if (p->state == SLEEPING) {
        p->state = RUNNABLE;
        p->queue_entry_tick = now;
        p->wait_ticks = 0;
      }

      release(&p->lock);
      return 0;
    }

    release(&p->lock);
  }

  return -1;
}

void
setkilled(struct proc *p)
{
  acquire(&p->lock);
  p->killed = 1;
  release(&p->lock);
}

int
killed(struct proc *p)
{
  int k;

  acquire(&p->lock);
  k = p->killed;
  release(&p->lock);

  return k;
}

// Copy to either a user address or kernel address.
int
either_copyout(int user_dst, uint64 dst, void *src, uint64 len)
{
  struct proc *p = myproc();

  if (user_dst)
    return copyout(p->pagetable, p->sz, dst, src, len);

  memmove((char *)dst, src, len);
  return 0;
}

// Copy from either a user address or kernel address.
int
either_copyin(void *dst, int user_src, uint64 src, uint64 len)
{
  struct proc *p = myproc();

  if (user_src)
    return copyin(p->pagetable, p->sz, dst, src, len);

  memmove(dst, (char *)src, len);
  return 0;
}

// Print a process listing for debugging.
void
procdump(void)
{
  static char *states[] = {
    // clang-format off
    [UNUSED]    = "unused",
    [USED]      = "used",
    [SLEEPING]  = "sleep ",
    [RUNNABLE]  = "runble",
    [RUNNING]   = "run   ",
    [ZOMBIE]    = "zombie"
    // clang-format on
  };

  struct proc *p;
  char *state;

  printk("\n");

  for (p = proc; p < &proc[NPROC]; p++) {
    if (p->state == UNUSED)
      continue;

    if (p->state >= 0 &&
        p->state < NELEM(states) &&
        states[p->state]) {
      state = states[p->state];
    } else {
      state = "???";
    }

    printk("%d %s %s", p->pid, state, p->name);
    printk("\n");
  }
}
