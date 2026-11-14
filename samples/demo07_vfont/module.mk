EXECUTABLES += demo07_vfont
demo07_vfont_DIR  := $(dir $(lastword $(MAKEFILE_LIST)))
demo07_vfont_SRCS  = demo07_vfont.c
demo07_vfont_LIBS = ludica
# Fonts are fetched over HTTP into the VFS at load time (emscripten_wget),
# which needs ASYNCIFY. See lud_asset_fetch().
demo07_vfont_LDLIBS.Emscripten = -sASYNCIFY
