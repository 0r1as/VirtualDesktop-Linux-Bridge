BUILD_DIR  := build
PE_OUT     := $(BUILD_DIR)/x86_64-windows/libvirtualdesktopamf.dll
UNIX_OUT   := $(BUILD_DIR)/x86_64-unix/libvirtualdesktopamf.so
DAEMON_OUT := $(BUILD_DIR)/vdlinux-encoder

ENC_CFLAGS := -O2 -Wall -Wextra $(shell pkg-config --cflags libavcodec libswscale libavutil libva libva-drm libpipewire-0.3 libsystemd)
ENC_LIBS   := $(shell pkg-config --libs libavcodec libswscale libavutil libva libva-drm libpipewire-0.3 libsystemd) -lpthread

.PHONY: all clean

all: $(PE_OUT) $(UNIX_OUT) $(DAEMON_OUT)

$(PE_OUT): amf_pe.c libVirtualDesktopAMF.spec unix_abi.h
	@mkdir -p $(dir $@)
	winegcc -b x86_64-w64-mingw32 -O2 -Wall -Wextra -shared -mno-cygwin \
		-I/usr/include/wine/windows -I/usr/include/wine \
		libVirtualDesktopAMF.spec amf_pe.c -o $@ -ld3d11 -lntdll
	winebuild --builtin $@

$(UNIX_OUT): amf_unix.c unix_abi.h enc_ipc.h
	@mkdir -p $(dir $@)
	gcc -O2 -Wall -Wextra -fPIC -shared amf_unix.c -o $@ -lpthread

$(DAEMON_OUT): vdlinux_encoder.c pw_capture.c pw_capture.h input_audio_bridge.c input_audio_bridge.h enc_ipc.h vr_shm.h
	@mkdir -p $(dir $@)
	gcc $(ENC_CFLAGS) vdlinux_encoder.c pw_capture.c input_audio_bridge.c -o $@ $(ENC_LIBS)

clean:
	rm -rf $(BUILD_DIR)
