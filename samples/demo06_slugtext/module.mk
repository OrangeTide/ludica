EXECUTABLES += demo06_slugtext
demo06_slugtext_DIR  := $(dir $(lastword $(MAKEFILE_LIST)))
demo06_slugtext_SRCS  = demo06_slugtext.c
demo06_slugtext_LIBS = ludica
# Fonts are fetched over HTTP into the VFS at load time (emscripten_wget),
# which needs ASYNCIFY. See lud_asset_fetch().
demo06_slugtext_LDLIBS.Emscripten = -sASYNCIFY
