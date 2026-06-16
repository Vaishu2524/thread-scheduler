#include <iostream>
#include <ucontext.h>
#include <vector>
#include <mutex>

const int STACK_SIZE = 64 * 1024;

struct Thread {
    ucontext_t context;
    char stack[STACK_SIZE];
    bool finished;
    void (*func)();
};

std::vector<Thread*> threads;
int currentThread = 0;
ucontext_t mainContext;

int sharedCounter = 0;       // shared resource between threads
std::mutex counterMutex;     // protects sharedCounter

void schedule() {
    int prev = currentThread;
    do {
        currentThread = (currentThread + 1) % threads.size();
    } while (threads[currentThread]->finished && currentThread != prev);
    swapcontext(&threads[prev]->context, &threads[currentThread]->context);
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

// safely increment shared counter using mutex
void incrementCounter(int threadId) {
    counterMutex.lock();          // acquire lock before touching shared data
    int temp = sharedCounter;     // read
    temp = temp + 1;              // modify
    sharedCounter = temp;         // write
    std::cout << "Thread " << threadId << " incremented counter to " << sharedCounter << std::endl;
    counterMutex.unlock();        // release lock so other threads can proceed
}

void thread1() {
    for (int i = 0; i < 3; i++) {
        incrementCounter(1);
        schedule();
    }
}

void thread2() {
    for (int i = 0; i < 3; i++) {
        incrementCounter(2);
        schedule();
    }
}

void thread3() {
    for (int i = 0; i < 3; i++) {
        incrementCounter(3);
        schedule();
    }
}

int main() {
    createThread(thread1);
    createThread(thread2);
    createThread(thread3);

    for (int i = 0; i < (int)threads.size(); i++) {
        currentThread = i;
        swapcontext(&mainContext, &threads[i]->context);
    }

    std::cout << "All threads done! Final counter value: " << sharedCounter << std::endl;
    return 0;
}
