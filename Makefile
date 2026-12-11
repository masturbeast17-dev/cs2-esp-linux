CXX      ?= g++
CXXFLAGS ?= -O2 -std=c++20 -Wall -Wextra
LDLIBS    = -lX11 -lXext

cs2esp: main.cpp offsets.hpp
	$(CXX) $(CXXFLAGS) -o $@ main.cpp $(LDLIBS)

.PHONY: clean
clean:
	rm -f cs2esp
