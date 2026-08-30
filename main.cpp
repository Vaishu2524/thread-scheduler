#include <iostream>
#include <ucontext.h>
#include <vector>
#include <csignal>
#include <sys/time.h>
#include <chrono>
#include <numeric>
#include <unistd.h>

const int STACK_SIZE = 64 * 1024;
const int TIME_QUANTUM_MS = 50; // preemption interval

struct Thread {
    ucontext_t context;
    char stack[STACK_SIZE];
    bool finished;
    void (*func)();
};

std::vector<Thread*> threads;
int currentThread = 0;
ucontext_t mainContext;

int sharedCounter = 0;

// ---- metrics ----
std::vector<double> switchTimesUs;
std::chrono::steady_clock::time_point lastSwitchStart;

// ---- signal-safe critical section helpers ----
// SIGALRM is what drives preemption, so blocking/unblocking it
// around a critical section is what actually protects sharedCounter here.
// std::mutex is NOT used because it isn't async-signal-safe, and there's
// no second OS thread to block against anyway.
sigset_t alarmSet;

void enterCritical() {
    sigprocmask(SIG_BLOCK, &alarmSet, nullptr);
}

void exitCritical() {
    sigprocmask(SIG_UNBLOCK, &alarmSet, nullptr);
}

void doSwitch() {
    int prev = currentThread;
    do {
        currentThread = (currentThread + 1) % threads.size();
    } while (threads[currentThread]->finished && currentThread != prev);

    auto start = std::chrono::steady_clock::now();
    swapcontext(&threads[prev]->context, &threads[currentThread]->context);
    auto end = std::chrono::steady_clock::now();
    switchTimesUs.push_back(
        std::chrono::duration<double, std::micro>(end - start).count());

    // A context resumed here may have been saved while SIGALRM was blocked
    // (e.g. if it was last suspended inside the signal handler itself).
    // Explicitly unblock it so this thread can still be preempted again.
    sigprocmask(SIG_UNBLOCK, &alarmSet, nullptr);
}

// cooperative yield -- still available if a thread wants to voluntarily give up control
void schedule() {
    doSwitch();
}

// fired on SIGALRM: only sets a flag. sig_atomic_t is the only thing
// safe to touch inside a signal handler -- swapcontext() is NOT
// signal-safe, so we never call it here directly.
volatile sig_atomic_t timerFired = 0;

void alarmHandler(int) {
    timerFired = 1;
}

// Called from normal thread code at safe checkpoints. If the timer
// flag is set, performs the actual (now safe) context switch.
void checkPreempt() {
    if (timerFired) {
        timerFired = 0;
        doSwitch();
    }
}

void startPreemptionTimer() {
    sigemptyset(&alarmSet);
    sigaddset(&alarmSet, SIGALRM);

    struct sigaction sa;
    sa.sa_handler = alarmHandler;
    sa.sa_flags = SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGALRM, &sa, nullptr);

    struct itimerval timer;
    timer.it_value.tv_sec = 0;
    timer.it_value.tv_usec = TIME_QUANTUM_MS * 1000;
    timer.it_interval.tv_sec = 0;
    timer.it_interval.tv_usec = TIME_QUANTUM_MS * 1000;
    setitimer(ITIMER_REAL, &timer, nullptr);
}

void threadWrapper() {
    threads[currentThread]->func();
    threads[currentThread]->finished = true;
    swapcontext(&threads[currentThread]->context, &mainContext);
}

void createThread(void (*func)()) {
    Thread* t = new Thread();
    t->finished = false;
    t->func = func;
    getcontext(&t->context);
    t->context.uc_stack.ss_sp = t->stack;
    t->context.uc_stack.ss_size = STACK_SIZE;
    t->context.uc_link = nullptr;
    makecontext(&t->context, threadWrapper, 0);
    threads.push_back(t);
}

void incrementCounter(int threadId) {
    enterCritical();          // block SIGALRM: no preemption mid-update
    int temp = sharedCounter;
    temp = temp + 1;
    sharedCounter = temp;
    std::cout << "Thread " << threadId << " incremented counter to "
              << sharedCounter << std::endl;
    exitCritical();           // unblock SIGALRM: preemption can resume
}

void thread1() { for (int i = 0; i < 5; i++) { incrementCounter(1); usleep(20000); checkPreempt(); } }
void thread2() { for (int i = 0; i < 5; i++) { incrementCounter(2); usleep(20000); checkPreempt(); } }
void thread3() { for (int i = 0; i < 5; i++) { incrementCounter(3); usleep(20000); checkPreempt(); } }

bool allThreadsFinished() {
    for (auto t : threads) {
        if (!t->finished) return false;
    }
    return true;
}

int main() {
    createThread(thread1);
    createThread(thread2);
    createThread(thread3);

    startPreemptionTimer();

    // Start the first thread. From here on, control may bounce between
    // threads directly via doSwitch() (preemption), and only returns here
    // to main when whichever thread is currently running actually finishes.
    currentThread = 0;
    swapcontext(&mainContext, &threads[0]->context);

    // Every time control returns here, one thread just finished.
    // Find any thread that still isn't done and resume it, until all are.
    while (!allThreadsFinished()) {
        int next = -1;
        for (int i = 0; i < (int)threads.size(); i++) {
            if (!threads[i]->finished) { next = i; break; }
        }
        if (next == -1) break;
        currentThread = next;
        swapcontext(&mainContext, &threads[next]->context);
    }

    setitimer(ITIMER_REAL, nullptr, nullptr); // disarm timer

    std::cout << "\nAll threads done! Final counter value: " << sharedCounter << std::endl;
    std::cout << "Total context switches: " << switchTimesUs.size() << std::endl;

    if (!switchTimesUs.empty()) {
        double avg = std::accumulate(switchTimesUs.begin(), switchTimesUs.end(), 0.0)
                     / switchTimesUs.size();
        std::cout << "Average context-switch latency: " << avg << " microseconds" << std::endl;
    } else {
        std::cout << "No preemptive switches occurred (program finished too fast)." << std::endl;
    }

    return 0;
}