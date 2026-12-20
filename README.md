# User-Level Thread Scheduler

A preemptive user-level thread scheduler in C++. It uses `ucontext.h` for context switching and `SIGALRM`/`setitimer` for timer-driven preemption. Several "threads" run on one OS thread, and the scheduler interrupts them every 10 ms, the way a kernel scheduler does, but entirely in user space.

![ci](https://github.com/Vaishu2524/thread-scheduler/actions/workflows/ci.yml/badge.svg)

## Results

Measured on a 2-core Linux VM. Run `make test` and `make bench` to reproduce them.

| Test | Result |
| --- | --- |
| 3 threads × 200 increments of a shared counter, preempted every 10 ms | **600/600 correct, 10 out of 10 runs** |
| Same run **without** the critical section (`./scheduler unsafe`) | **10 out of 10 runs lose updates** (about 360/600): the race is real and the fix is what prevents it |
| Cost of one context switch inside the scheduler | **about 0.3–0.4 µs** (median) |
| `swapcontext` ping-pong vs two kernel threads (mutex + condition variable) | **205 ns vs 2.0 µs on the same core (about 10x cheaper)**, and 10 µs across cores (about 50x) |

## How it works

1. Each thread is a `ucontext_t` with its own 64 KB stack, created by `getcontext` and `makecontext`.
2. `setitimer` raises `SIGALRM` every 10 ms.
3. The signal handler **only sets a flag** (`sig_atomic_t`), because `swapcontext` is not async-signal-safe.
4. Threads reach safe checkpoints (`checkPreempt`). If the flag is set and the thread is not inside a critical section, it switches round-robin to the next unfinished thread.
5. Critical sections block `SIGALRM` with `sigprocmask`. A `std::mutex` would be wrong here: there is no second OS thread to block against, and mutexes are not signal-safe.

```bash
make                 # build
./scheduler          # run, verify the counter, print switch cost
./scheduler unsafe   # same without the critical section: watch updates get lost
make test            # safe must be correct 10/10, unsafe must lose updates
make bench           # ucontext vs kernel thread switch
```

## Bugs I found and fixed

1. **Switch latency was measured wrong (56,255 µs reported).** The timer wrapped `swapcontext` in the thread that switched *out*, so it measured how long that thread waited until it ran again, which is the other threads' whole time slice. Now the outgoing thread stamps the time and the incoming thread reads it immediately. The real cost is **about 0.4 µs**, more than 100,000x smaller than the old number.
2. **The race was hidden by timer phase-lock.** With 300 µs of work per iteration, 20 iterations took exactly one 10 ms quantum, so the timer always fired at the same point in the loop. It never landed inside the read-modify-write, and even the unsafe version looked correct. With a period that does not divide the quantum, the unsafe version fails every run, which proves the critical section matters.
3. **Calling `swapcontext` inside the signal handler** (an earlier version) occasionally corrupted state. The handler now only sets a flag.
4. **`main()` assumed threads finish in order.** Preemption can switch directly between threads, so `main` now tracks unfinished threads instead.
5. **A memory leak:** thread objects are now freed at exit.

## Why a user-level switch is cheaper

A kernel thread hand-off goes through the scheduler: a futex wait and wake, two system calls and a trip into the kernel. `swapcontext` only saves and restores registers in user space. It still makes one `sigprocmask` system call to save the signal mask, which is most of its 205 ns. Faster user-space libraries skip that call.

## Known limitations

- Preemption happens at checkpoints, not at arbitrary instructions. This is a deliberate safety trade-off (see bug 3).
- There is one OS thread, so no real parallelism. The scheduling policy is fixed round-robin, and threads cannot be created dynamically.
