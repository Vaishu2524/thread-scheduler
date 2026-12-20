CXX ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra

scheduler: main.cpp
	$(CXX) $(CXXFLAGS) $< -o $@ -lpthread

# safe mode must be correct every time; unsafe mode must show the race
test: scheduler
	for i in 1 2 3 4 5 6 7 8 9 10; do ./scheduler > /dev/null || exit 1; done; echo "safe: 10/10 correct"
	n=0; for i in 1 2 3 4 5 6 7 8 9 10; do ./scheduler unsafe > /dev/null || n=$$((n+1)); done; echo "unsafe: $$n/10 lost updates"; [ $$n -ge 8 ]

bench: scheduler
	./scheduler bench

clean:
	rm -f scheduler
