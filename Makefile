# Else exist specifically for clang
ifeq ($(CXX),g++)
    EXTRA_FLAGS = --no-gnu-unique
else
    EXTRA_FLAGS =
endif

CXXFLAGS ?= -O2
CXXFLAGS += -shared -fPIC -std=c++2b -Wno-c++11-narrowing
INCLUDES = `pkg-config --cflags pixman-1 libdrm hyprland libinput libudev wayland-server xkbcommon cairo librsvg-2.0`
LIBS =

SRC = main.cpp
TARGET = hyprSwitch.so

all: $(TARGET)

$(TARGET): $(SRC) matching.hpp icons.hpp drop.hpp
	$(CXX) $(CXXFLAGS) $(LDFLAGS) $(EXTRA_FLAGS) $(INCLUDES) $(SRC) -o $@ $(LIBS)

test:
	g++ -std=c++20 -Wall -Wextra test_matching.cpp -o test_matching && ./test_matching && rm -f test_matching
	g++ -std=c++20 -Wall -Wextra test_icons.cpp -o test_icons && ./test_icons && rm -f test_icons
	g++ -std=c++20 -Wall -Wextra test_drop.cpp -o test_drop && ./test_drop && rm -f test_drop

clean:
	rm -f ./$(TARGET) test_matching test_icons test_drop

.PHONY: all test clean
