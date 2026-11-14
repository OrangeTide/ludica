/*
 * asset.c — Asset file fetching for web (Emscripten) builds.
 *
 * On desktop this is a no-op; files are read straight from disk. On
 * Emscripten the virtual filesystem starts empty, so a file must be
 * fetched over HTTP before a synchronous fopen/stbi_load can read it.
 * Kept free of stb_image so referencing it does not drag the image
 * decoder into programs that supply their own.
 */

#include "ludica_internal.h"
#include "ludica_gfx.h"

#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>
#include <sys/stat.h>
#include <stdio.h>

/** Create parent directories for path in the Emscripten virtual FS. */
static void
mkdirs(const char *path)
{
	char tmp[512];
	char *p;

	snprintf(tmp, sizeof(tmp), "%s", path);
	for (p = tmp + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			mkdir(tmp, 0755);
			*p = '/';
		}
	}
}
#endif

void
lud_asset_fetch(const char *path)
{
#ifdef __EMSCRIPTEN__
	FILE *f = fopen(path, "rb");
	if (f) {
		fclose(f);
		return;
	}
	mkdirs(path);
	lud_log("fetch: %s", path);
	emscripten_wget(path, path);
#else
	(void)path;
#endif
}
