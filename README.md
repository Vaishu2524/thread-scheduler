\# User-Level Thread Scheduler



A preemptive user-level thread scheduler implemented in C++ using `ucontext.h` for context switching and `SIGALRM`/`setitimer` for timer-driven preemption — simulating how an OS kernel schedules threads, entirely in user space.



\## What This Is



This project implements multiple lightweight "threads" that run on a single OS thread, switching between each other via manually saved/restored execution contexts (registers, stack pointer, program counter). Unlike simple cooperative schedulers that only switch when a thread explicitly yields, this scheduler can \*\*interrupt a running thread at any point\*\* using a periodic timer signal, closely mirroring how real preemptive OS schedulers work.



\## Key Features



\- \*\*Preemptive scheduling\*\* via `SIGALRM` fired every 50ms through `setitimer`, forcing context switches without relying on threads to cooperate.

\- \*\*Signal-safe design\*\*: the signal handler only sets a flag (`sig\_atomic\_t`); the actual context switch happens at a safe checkpoint in normal thread execution, avoiding undefined behavior from calling non-async-signal-safe functions (like `swapcontext`) inside a signal handler.

\- \*\*Correct critical-section protection\*\* using `sigprocmask` to block/unblock the timer signal around shared-state updates, instead of `std::mutex` — which is not appropriate here since there's no second OS thread to block against, and it isn't signal-safe.

\- \*\*Context-switch instrumentation\*\*: every switch is timed with `std::chrono`, and the program reports total switches and average switch latency on exit.

\- \*\*Dynamic thread completion tracking\*\*: the scheduler doesn't assume a fixed order of thread completion — it tracks which threads are still running and keeps resuming them until all finish, regardless of how preemption interleaves them.



\## How It Works



1\. Each thread is a `ucontext\_t` with its own stack, created via `getcontext`/`makecontext`.

2\. A timer (`setitimer`) fires `SIGALRM` every `TIME\_QUANTUM\_MS` (default 50ms).

3\. The signal handler sets a flag — it does \*\*not\*\* switch contexts directly, since `swapcontext()` is not safe to call from within a signal handler.

4\. Threads check this flag at safe points in their own execution and, if set, perform the actual `swapcontext()` call — this is what actually gives control to the next thread.

5\. A round-robin policy picks the next unfinished thread on every switch.

6\. `main()` tracks thread completion and keeps resuming any unfinished thread until all have completed.



\## Build \& Run



Requires a POSIX-compliant environment (Linux/WSL — `ucontext.h` is not available on native Windows).



```bash

g++ -std=c++17 -O2 main.cpp -o scheduler

./scheduler

```



\### Sample Output

```

Thread 1 incremented counter to 1

Thread 1 incremented counter to 2

Thread 2 incremented counter to 3

...

All threads done! Final counter value: 15

Total context switches: 5

Average context-switch latency: 56255.8 microseconds

```



\## Design Decisions \& Debugging Notes



This project went through a few real debugging iterations worth noting:



\- \*\*Started cooperative, moved to preemptive\*\*: the first version only switched threads when they explicitly called `schedule()`. This was upgraded to timer-driven preemption to better reflect real OS scheduling behavior.

\- \*\*Mutex vs. signal masking\*\*: an early version used `std::mutex` to protect a shared counter — but with only one OS thread involved, this offered no real protection and wasn't the correct tool. Since preemption is signal-driven, the correct fix was to block/unblock `SIGALRM` around critical sections using `sigprocmask`.

\- \*\*Signal-handler safety bug\*\*: an initial preemptive version called `swapcontext()` directly inside the `SIGALRM` handler. This occasionally corrupted state (a thread's iteration count would come up short) because `swapcontext()` isn't async-signal-safe. Fixed by having the handler only set a flag, with the actual switch deferred to a safe checkpoint in thread code.

\- \*\*Thread-completion ordering bug\*\*: the original `main()` loop assumed threads would be started and completed in a fixed sequential order. Since preemption can jump directly between threads without going through `main()`, this assumption sometimes caused one thread to finish before `main()` "got to" it, silently dropping an iteration. Fixed by having `main()` dynamically track which threads are still unfinished and resume them until none remain.



\## Known Limitations



\- Preemption checks happen at defined checkpoints in thread code rather than at arbitrary instruction boundaries (true kernel preemption can interrupt anywhere). This is a deliberate safety trade-off to avoid the signal-handler corruption issue described above.

\- Fixed round-robin policy only; no priority levels or dynamic thread creation at runtime.

\- Single OS thread — this is a user-level scheduling simulation, not real parallel execution across CPU cores.



\## Possible Future Improvements



\- Add a priority-based or multi-level feedback queue scheduling policy.

\- Support dynamic thread creation/termination at runtime.

\- Compare context-switch overhead against a `pthread`-based implementation.

