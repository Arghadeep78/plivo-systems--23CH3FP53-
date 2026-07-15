CXX ?= c++
CXXFLAGS ?= -O2 -std=c++17 -Wall

all: sender receiver

sender: sender.cpp
	$(CXX) $(CXXFLAGS) -o sender sender.cpp

receiver: receiver.cpp
	$(CXX) $(CXXFLAGS) -o receiver receiver.cpp

clean:
	rm -f sender receiver

.PHONY: all clean
