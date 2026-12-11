EXECUTABLES += lilpc
lilpc_DIR  := $(dir $(lastword $(MAKEFILE_LIST)))
lilpc_SRCS  = lilpc.c cpu286.c bus.c chipset.c video.c kbd.c fdc.c serial.c parallel.c speaker.c debugmon.c hostfs.c
lilpc_LIBS = ludica
lilpc_LDLIBS.Emscripten = -sEVAL_CTORS -sEXPORTED_RUNTIME_METHODS=ccall -sEXPORTED_FUNCTIONS=_main,_malloc,_free
lilpc_LDFLAGS.Emscripten = --preload-file $(lilpc_DIR)bios/pcxtbios.bin@bios/pcxtbios.bin --pre-js $(lilpc_DIR)emscripten_args.js

# CPU unit test: segment-limit fault restart behavior. Reuses the lilpc object
# set with its own main(), so it links without wiring up every device.
EXECUTABLES += lilpc_cputest
lilpc_cputest_DIR  := $(lilpc_DIR)
lilpc_cputest_SRCS  = test_cpu286.c cpu286.c bus.c chipset.c speaker.c
lilpc_cputest_LIBS = ludica

# build HOSTFS.COM guest TSR (requires nasm)
$(lilpc_DIR)hostfs_init.com: $(lilpc_DIR)hostfs_init.asm
	nasm -f bin -o $@ $<
