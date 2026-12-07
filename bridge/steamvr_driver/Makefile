OUT := bin/linux64/driver_vdlinux.so

CXX := g++
CXXFLAGS := -O2 -Wall -Wextra -fPIC -std=c++17 -fvisibility=hidden -isystem /usr/include/openvr -I../libVirtualDesktopAMF
LDFLAGS := -shared -lvulkan -lpthread

.PHONY: all clean

all: $(OUT)

$(OUT): driver_vdlinux.cpp ../libVirtualDesktopAMF/vr_shm.h
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) driver_vdlinux.cpp -o $@ $(LDFLAGS)

clean:
	rm -rf bin
