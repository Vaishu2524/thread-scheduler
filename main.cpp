// Preemptive user-level thread scheduler (ucontext + SIGALRM).
//
// Build:  g++ -std=c++17 -O2 main.cpp -o scheduler -lpthread
// Run:    ./scheduler          # 3 preemptively scheduled threads, verifies the shared counter
//         ./scheduler unsafe   # same, WITHOUT the critical section: shows the race (wrong counter)
//         ./scheduler bench    # cost of one switch: ucontext vs kernel threads (pthread ping-pong)
//
// Fixes over v1:
//   * Context-switch latency was measured around swapcontext() in the thread that
//     switched OUT, so it included the whole time other threads ran (~56 ms, i.e.
//     the 50 ms quantum). Now the switching-out thread stamps the time and the thread
//     switched IN reads it immediately: that is the real cost of a switch.
//   * Threads were never freed (memory leak): cleaned up at exit.
//   * The workload now runs long enough to be preempted many times, and the final
//     counter is checked against the expected value.

#include <ucontext.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstring>
#include <iostream>
#include <mutex>
#include <numeric>
#include <thread>
#include <vector>

using Clock = std::chrono::steady_clock;

const int STACK_SIZE = 64 * 1024;
const int TIME_QUANTUM_MS = 10;          // preemption interval
const int ITERATIONS = 200;              // increments per thread
const int WORK_PER_ITERATION_US = 337;   // CPU work per iteration. 337+200 does NOT divide the 10 ms quantum:
                                         // with 300 the timer phase-locked to the loop and always fired at the same spot,
                                         // which hid the race in "unsafe" mode.

struct Thread {
    ucontext_t context;
    char stack[STACK_SIZE];
    bool finished = false;
    void (*func)() = nullptr;
};

std::vector<Thread*> threads;
int currentThread = 0;
ucontext_t mainContext;
int sharedCounter = 0;
bool useCriticalSection = true;

// ---- metrics ----
std::vector<double> switchNs;           // one entry per preemptive switch
Clock::time_point switchStart;          // stamped by the thread switching OUT
bool switchPending = false;
int preemptions = 0;

void recordSwitchIn() {
    // Called first thing in the thread that was switched IN.
    if (switchPending) {
        switchNs.push_back(std::chrono::duration<double, std::nano>(Clock::now() - switchStart).count());
        switchPending = false;
    }
}

// ---- signal-safe critical sections ----
// Preemption is driven by SIGALRM, so blocking it is what protects shared data.
// std::mutex is not used: there is only one OS thread, and it is not async-signal-safe.
sigset_t alarmSet;
void enterCritical() { if (useCriticalSection) sigprocmask(SIG_BLOCK, &alarmSet, nullptr); }
void exitCritical() { if (useCriticalSection) sigprocmask(SIG_UNBLOCK, &alarmSet, nullptr); }

void doSwitch() {
    int prev = currentThread;
    do {
        currentThread = (currentThread + 1) % threads.size();
    } while (threads[currentThread]->finished && currentThread != prev);
    if (currentThread == prev) return;   // nobody else to run

    switchPending = true;
    switchStart = Clock::now();
    swapcontext(&threads[prev]->context, &threads[currentThread]->context);
    // ...execution continues here when THIS thread is scheduled again
    recordSwitchIn();
    // a context may have been saved with SIGALRM blocked; make sure we stay preemptible
    sigprocmask(SIG_UNBLOCK, &alarmSet, nullptr);
}

void schedule() { doSwitch(); }          // cooperative yield, still available

// SIGALRM handler: only sets a flag (sig_atomic_t is the only safe thing to touch here).
// swapcontext() is not async-signal-safe, so the real switch happens at a checkpoint.
volatile sig_atomic_t timerFired = 0;
void alarmHandler(int) { timerFired = 1; }

bool alarmBlocked() {
    sigset_t cur;
    sigprocmask(SIG_BLOCK, nullptr, &cur);
    return sigismember(&cur, SIGALRM);
}

void checkPreempt() {
    if (timerFired && !alarmBlocked()) {   // never switch inside a critical section
        timerFired = 0;
        preemptions++;
        doSwitch();
    }
}

void startPreemptionTimer() {
    struct sigaction sa;
    std::memset(&sa, 0, sizeof(sa));
    sa.sa_handler = alarmHandler;
    sa.sa_flags = SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGALRM, &sa, nullptr);

    itimerval timer{};
    timer.it_value.tv_usec = TIME_QUANTUM_MS * 1000;
    timer.it_interval.tv_usec = TIME_QUANTUM_MS * 1000;
    setitimer(ITIMER_REAL, &timer, nullptr);
}

void threadWrapper() {
    recordSwitchIn();                    // first time this thread runs
    threads[currentThread]->func();
    threads[currentThread]->finished = true;
    swapcontext(&threads[currentThread]->context, &mainContext);
}

void createThread(void (*func)()) {
    Thread* t = new Thread();
    t->func = func;
    getcontext(&t->context);
    t->context.uc_stack.ss_sp = t->stack;
    t->context.uc_stack.ss_size = STACK_SIZE;
    t->context.uc_link = nullptr;
    makecontext(&t->context, threadWrapper, 0);
    threads.push_back(t);
}

void busyWork(int us) {                  // CPU work (not sleep), so the timer really interrupts it
    auto until = Clock::now() + std::chrono::microseconds(us);
    while (Clock::now() < until) {}
}

void incrementCounter() {
    enterCritical();                     // no preemption in the middle of read-modify-write
    int temp = sharedCounter;
    busyWork(200);                       // widen the race window: would break without the critical section
    checkPreempt();                      // a preemption point INSIDE the read-modify-write (blocked when safe)
    sharedCounter = temp + 1;
    exitCritical();
}

template <int ID>
void worker() {
    for (int i = 0; i < ITERATIONS; i++) {
        incrementCounter();
        busyWork(WORK_PER_ITERATION_US);
        checkPreempt();
    }
}

bool allThreadsFinished() {
    return std::all_of(threads.begin(), threads.end(), [](Thread* t) { return t->finished; });
}

int runScheduler() {
    sigemptyset(&alarmSet);
    sigaddset(&alarmSet, SIGALRM);
    createThread(worker<1>);
    createThread(worker<2>);
    createThread(worker<3>);
    startPreemptionTimer();

    auto start = Clock::now();
    currentThread = 0;
    swapcontext(&mainContext, &threads[0]->context);
    // Control returns to main only when the running thread finishes; resume any unfinished one.
    while (!allThreadsFinished()) {
        int next = -1;
        for (int i = 0; i < (int)threads.size(); i++)
            if (!threads[i]->finished) { next = i; break; }
        currentThread = next;
        swapcontext(&mainContext, &threads[next]->context);
    }
    setitimer(ITIMER_REAL, nullptr, nullptr);
    double secs = std::chrono::duration<double>(Clock::now() - start).count();

    const int expected = 3 * ITERATIONS;
    std::cout << "Final counter: " << sharedCounter << " (expected " << expected << ") "
              << (sharedCounter == expected ? "OK" : "WRONG") << "\n"
              << "Run time: " << secs << " s, quantum " << TIME_QUANTUM_MS << " ms\n"
              << "Timer preemptions: " << preemptions << ", context switches measured: " << switchNs.size() << "\n";
    if (!switchNs.empty()) {
        std::sort(switchNs.begin(), switchNs.end());
        double avg = std::accumulate(switchNs.begin(), switchNs.end(), 0.0) / switchNs.size();
        std::cout << "Context-switch cost: avg " << avg / 1000 << " us, median "
                  << switchNs[switchNs.size() / 2] / 1000 << " us\n";
    }
    for (Thread* t : threads) delete t;
    threads.clear();
    return sharedCounter == expected ? 0 : 1;
}

// ---------------------------------------------------------------- bench
// Ping-pong N switches between two contexts, compared with two kernel threads
// handing a token back and forth with a mutex + condition variable.
ucontext_t pingCtx, pongCtx, benchMain;
long long pingPongLeft = 0;
char pongStack[STACK_SIZE];

void pongFunc() {
    while (pingPongLeft > 0) {
        pingPongLeft--;
        swapcontext(&pongCtx, &pingCtx);
    }
    swapcontext(&pongCtx, &benchMain);
}

double ucontextSwitchNs(long long n) {
    pingPongLeft = n;
    getcontext(&pongCtx);
    pongCtx.uc_stack.ss_sp = pongStack;
    pongCtx.uc_stack.ss_size = STACK_SIZE;
    pongCtx.uc_link = nullptr;
    makecontext(&pongCtx, pongFunc, 0);
    auto t0 = Clock::now();
    while (pingPongLeft > 0) swapcontext(&pingCtx, &pongCtx);
    double ns = std::chrono::duration<double, std::nano>(Clock::now() - t0).count();
    return ns / (2.0 * n);               // two switches per round trip
}

double pthreadSwitchNs(long long n) {
    std::mutex m;
    std::condition_variable cv;
    bool pingTurn = true;
    auto t0 = Clock::now();
    std::thread pong([&] {
        for (long long i = 0; i < n; i++) {
            std::unique_lock<std::mutex> lk(m);
            cv.wait(lk, [&] { return !pingTurn; });
            pingTurn = true;
            cv.notify_one();
        }
    });
    for (long long i = 0; i < n; i++) {
        std::unique_lock<std::mutex> lk(m);
        pingTurn = false;
        cv.notify_one();
        cv.wait(lk, [&] { return pingTurn; });
    }
    pong.join();
    double ns = std::chrono::duration<double, std::nano>(Clock::now() - t0).count();
    return ns / (2.0 * n);
}

int runBench() {
    const long long n = 200000;
    double u = ucontextSwitchNs(n);
    double p = pthreadSwitchNs(n);
    std::cout << "ucontext switch:            " << u << " ns\n"
              << "kernel thread hand-off:     " << p << " ns\n"
              << "user-level switch is " << p / u << "x cheaper\n"
              << "(swapcontext still makes one sigprocmask syscall per switch to save the signal mask)\n";
    return 0;
}

int main(int argc, char** argv) {
    if (argc > 1 && std::string(argv[1]) == "bench") return runBench();
    if (argc > 1 && std::string(argv[1]) == "unsafe") useCriticalSection = false;
    return runScheduler();
}
