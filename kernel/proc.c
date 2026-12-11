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

static uint last_mlfq_boost_tick;

extern void forkret(void);
static void freeproc(struct proc *p);

extern char trampoline[]; // trampoline.S

// helps ensure that wakeups of wait()ing
// parents are not lost. helps obey the
// memory model when using p->parent.
// must be acquired before any p->lock.
struct spinlock wait_lock;

// Allocate a page for each process's kernel stack.
// Map it high in memory, followed by an invalid
// guard page.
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

// initialize the proc table.
void
procinit(void)
{
  struct proc *p;

  initlock(&pid_lock, "nextpid");
  initlock(&wait_lock, "wait_lock");

  for (p = proc; p < &proc[NPROC]; p++) {
    initlock(&p->lock, "proc");
    p->state = UNUSED;
    p->kstack = KSTACK((int)(p - proc));
  }
}

// Must be called with interrupts disabled,
// to prevent race with process being moved
// to a different CPU.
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

// Look in the process table for an UNUSED proc.
// If found, initialize state required to run in the kernel,
// and return with p->lock held.
// If there are no free procs, or a memory allocation fails, return 0.
static struct proc *
allocproc(void)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);

    if (p->state == UNUSED) {
      goto found;
    } else {
      release(&p->lock);
    }
  }

  return 0;

found:
  p->pid = allocpid();

  // Legacy MLFQ fields.
  p->priority = 0;
  p->ticks_used = 0;

  // Hybrid MLFQ fields.
  // New processes start in the third queue.
  p->queue = QUEUE_FCFS;
  p->queue_entry_tick = 0;
  p->wait_ticks = 0;
  p->burst_time = 2;
  p->confidence = 50;

  p->state = USED;

  // Allocate a trapframe page.
  if ((p->trapframe = (struct trapframe *)kalloc()) == 0) {
    freeproc(p);
    release(&p->lock);
    return 0;
  }

  // An empty user page table.
  p->pagetable = proc_pagetable(p);

  if (p->pagetable == 0) {
    freeproc(p);
    release(&p->lock);
    return 0;
  }

  // Set up new context to start executing at forkret,
  // which returns to user space.
  memset(&p->context, 0, sizeof(p->context));
  p->context.ra = (uint64)forkret;
  p->context.sp = p->kstack + PGSIZE;

  return p;
}

// free a proc structure and the data hanging from it,
// including user pages.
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

  // Reset legacy MLFQ fields.
  p->priority = 0;
  p->ticks_used = 0;

  // Reset hybrid MLFQ fields.
  p->queue = 0;
  p->queue_entry_tick = 0;
  p->wait_ticks = 0;
  p->burst_time = 0;
  p->confidence = 0;

  p->state = UNUSED;
}

// Create a user page table for a given process, with no user memory,
// but with trampoline and trapframe pages.
pagetable_t
proc_pagetable(struct proc *p)
{
  pagetable_t pagetable;

  // An empty user page table.
  pagetable = uvmcreate();

  if (pagetable == 0)
    return 0;

  // Map the trampoline code at the highest user virtual address.
  if (mappages(pagetable, TRAMPOLINE, PGSIZE, (uint64)trampoline,
               PTE_R | PTE_X) < 0) {
    uvmfree(pagetable, 0);
    return 0;
  }

  // Map the trapframe page just below the trampoline page.
  if (mappages(pagetable, TRAPFRAME, PGSIZE, (uint64)(p->trapframe),
               PTE_R | PTE_W) < 0) {
    uvmunmap(pagetable, TRAMPOLINE, 1, 0);
    uvmfree(pagetable, 0);
    return 0;
  }

  return pagetable;
}

// Free a process's page table, and free the physical memory it refers to.
void
proc_freepagetable(pagetable_t pagetable, uint64 sz)
{
  uvmunmap(pagetable, TRAMPOLINE, 1, 0);
  uvmunmap(pagetable, TRAPFRAME, 1, 0);
  uvmfree(pagetable, sz);
}

// Set up first user process.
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

  // Init starts in the first queue (Round Robin).
  p->queue = QUEUE_RR;
  p->queue_entry_tick = now;
  p->wait_ticks = 0;
  p->ticks_used = 0;

  p->state = RUNNABLE;

  release(&p->lock);
}

// Grow or shrink user memory by n bytes.
// Return 0 on success, -1 on failure.
int
growproc(int n)
{
  uint64 sz;
  struct proc *p = myproc();

  sz = p->sz;

  if (n > 0) {
    if (sz + n > TRAPFRAME) {
      return -1;
    }

    if ((sz = uvmalloc(p->pagetable, sz, sz + n, PTE_W)) == 0) {
      return -1;
    }

  } else if (n < 0) {
    sz = uvmdealloc(p->pagetable, sz, sz + n);
  }

  p->sz = sz;
  return 0;
}

// Create a new process, copying the parent.
// Sets up child kernel stack to return as if from fork() system call.
int
kfork(void)
{
  int i, pid;
  uint now;

  struct proc *np;
  struct proc *p = myproc();

  // Allocate process.
  if ((np = allocproc()) == 0) {
    return -1;
  }

  // Copy user memory from parent to child.
  if (uvmcopy(p->pagetable, np->pagetable, p->sz) < 0) {
    freeproc(np);
    release(&np->lock);
    return -1;
  }

  np->sz = p->sz;

  // Copy saved user registers.
  *(np->trapframe) = *(p->trapframe);

  // Cause fork to return 0 in the child.
  np->trapframe->a0 = 0;

  // Increment reference counts on open file descriptors.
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

  // Read current global tick.
  acquire(&tickslock);
  now = ticks;
  release(&tickslock);

  acquire(&np->lock);

  // New child processes start in the third queue (FCFS).
  np->queue = QUEUE_FCFS;
  np->queue_entry_tick = now;
  np->wait_ticks = 0;
  np->ticks_used = 0;

  np->state = RUNNABLE;

  release(&np->lock);

  return pid;
}

// Pass p's abandoned children to init.
// Caller must hold wait_lock.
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

// Exit the current process. Does not return.
// An exited process remains in the zombie state until its parent calls wait().
void
kexit(int status)
{
  struct proc *p = myproc();

  if (p == initproc)
    panic("init exiting");

  // Close all open files.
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

  // Give any children to init.
  reparent(p);

  // Parent might be sleeping in wait().
  wakeup(p->parent);

  acquire(&p->lock);

  p->xstate = status;
  p->state = ZOMBIE;

  release(&wait_lock);

  // Jump into the scheduler, never to return.
  sched();
  panic("zombie exit");
}

// Wait for a child process to exit and return its pid.
// Return -1 if this process has no children.
int
kwait(uint64 addr)
{
  struct proc *pp;
  int havekids, pid;
  struct proc *p = myproc();

  acquire(&wait_lock);

  for (;;) {
    // Scan through table looking for exited children.
    havekids = 0;

    for (pp = proc; pp < &proc[NPROC]; pp++) {
      if (pp->parent == p) {
        // Make sure the child isn't still in exit() or swtch().
        acquire(&pp->lock);

        havekids = 1;

        if (pp->state == ZOMBIE) {
          // Found one.
          pid = pp->pid;

          if (addr != 0 &&
              copyout(p->pagetable, p->sz, addr, (char *)&pp->xstate,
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

    // No point waiting if this process has no children.
    if (!havekids || killed(p)) {
      release(&wait_lock);
      return -1;
    }

    // Wait for a child to exit.
    sleep_prepare(p); // DOC: wait-sleep
    release(&wait_lock);
    sleep();
    acquire(&wait_lock);
  }
}

// Per-CPU process scheduler using the current MLFQ implementation.
void
scheduler(void)
{
  struct proc *p;
  struct cpu *c = mycpu();
  int last_index = -1;

  c->proc = 0;

  for (;;) {
    intr_on();
    intr_off();

    int highest_priority = MLFQ_LEVELS;

    // Find the highest priority among runnable processes.
    for (p = proc; p < &proc[NPROC]; p++) {
      acquire(&p->lock);

      if (p->state == RUNNABLE &&
          p->priority >= 0 &&
          p->priority < highest_priority) {
        highest_priority = p->priority;
      }

      release(&p->lock);
    }

    int found = 0;

    // Search circularly to give runnable processes a fair turn.
    if (highest_priority < MLFQ_LEVELS) {
      for (int step = 1; step <= NPROC; step++) {
        int index = (last_index + step) % NPROC;
        p = &proc[index];

        acquire(&p->lock);

        if (p->state == RUNNABLE &&
            p->priority == highest_priority) {

          p->state = RUNNING;
          c->proc = p;

          swtch(&c->context, &p->context);

          mycpu()->intena = 0;
          c->proc = 0;

          last_index = index;
          found = 1;

          release(&p->lock);
          break;
        }

        release(&p->lock);
      }
    }

    if (found == 0) {
      asm volatile("wfi");
    }
  }
}

// Switch to scheduler. Must hold only p->lock
// and have changed proc->state.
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

// Give up the CPU for one scheduling round.
void
yield(void)
{
  struct proc *p = myproc();

  acquire(&p->lock);
  p->state = RUNNABLE;
  sched();
  release(&p->lock);
}

// Promote all active processes to the highest MLFQ priority.
static void
mlfq_boost(void)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);

    if (p->state != UNUSED) {
      p->priority = 0;
      p->ticks_used = 0;
    }

    release(&p->lock);
  }
}

// Account for CPU time and perform periodic priority boosting.
void
mlfq_tick(void)
{
  struct proc *p = myproc();
  int boost = 0;

  acquire(&tickslock);

  if (ticks >= last_mlfq_boost_tick + MLFQ_BOOST_INTERVAL) {
    last_mlfq_boost_tick =
        ticks - (ticks % MLFQ_BOOST_INTERVAL);
    boost = 1;
  }

  release(&tickslock);

  if (boost) {
    mlfq_boost();
    return;
  }

  if (p == 0)
    return;

  acquire(&p->lock);

  if (p->state == RUNNING) {
    if (p->priority < 0 || p->priority >= MLFQ_LEVELS) {
      p->priority = 0;
      p->ticks_used = 0;
    }

    p->ticks_used++;

    int quantum = 1 << p->priority;

    if (p->ticks_used >= quantum) {
      if (p->priority < MLFQ_LEVELS - 1)
        p->priority++;

      p->ticks_used = 0;
    }
  }

  release(&p->lock);
}

// A fork child's very first scheduling by scheduler()
// will swtch to forkret.
void
forkret(void)
{
  extern char userret[];
  static int first = 1;
  struct proc *p = myproc();

  // Still holding p->lock from scheduler.
  release(&p->lock);

  if (first) {
    first = 0;

    // File system initialization must be run in the context of a
    // regular process (e.g., because it calls sleep), and thus cannot
    // be run from main().
    fsinit(ROOTDEV);

    // We can invoke kexec() now that the file system is initialized.
    // Put the return value (argc) of kexec into a0.
    p->trapframe->a0 = kexec("/init", (char *[]){"/init", 0});

    if (p->trapframe->a0 == -1) {
      panic("exec");
    }
  }

  // Return to user space, mimicking usertrap()'s return.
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

// Put the thread to sleep.
// Assumes sleep_prepare() was called before.
void
sleep(void)
{
  struct proc *p = myproc();

  acquire(&p->lock);

  if (p->chan != 0) {
    p->state = SLEEPING;
    sched();
  }

  release(&p->lock);
}

// Wake up all processes sleeping on channel chan.
void
wakeup(void *chan)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);

    if (p->chan == chan) {
      // If the process is waiting for wakeups on this channel,
      // signal that the wakeup happened by clearing p->chan.
      p->chan = 0;

      // If this waiting process has gotten so far as to actually
      // go to sleep, also set it back to RUNNABLE.
      if (p->state == SLEEPING) {
        p->state = RUNNABLE;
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

  if (pid == 0)
    return -1;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);

    if (p->pid == pid) {
      p->killed = 1;

      if (p->state == SLEEPING) {
        // Wake process from sleep().
        p->state = RUNNABLE;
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

// Copy to either a user address, or kernel address,
// depending on usr_dst.
// Returns 0 on success, -1 on error.
int
either_copyout(int user_dst, uint64 dst, void *src, uint64 len)
{
  struct proc *p = myproc();

  if (user_dst) {
    return copyout(p->pagetable, p->sz, dst, src, len);
  } else {
    memmove((char *)dst, src, len);
    return 0;
  }
}

// Copy from either a user address, or kernel address,
// depending on usr_src.
// Returns 0 on success, -1 on error.
int
either_copyin(void *dst, int user_src, uint64 src, uint64 len)
{
  struct proc *p = myproc();

  if (user_src) {
    // Correct argument order: kernel destination before user source.
    return copyin(p->pagetable, p->sz, dst, src, len);
  } else {
    memmove(dst, (char *)src, len);
    return 0;
  }
}

// Print a process listing to console.
// Runs when user types ^P on console.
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
