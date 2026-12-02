//
//  Loader.c - convert any song: OpenMPT formats first, then PlayerPRO formats.
//
#include "RDriver.h"
#include "Converter.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

int M2LConvertFile(const char *path, const char *outParent, M2LReport *report, char *err, int errLen)
{
	// base name and parent folder
	const char *slash = strrchr(path, '/');
	const char *file = slash ? slash + 1 : path;
	char base[256]; snprintf(base, sizeof base, "%s", file);
	char *dot = strrchr(base, '.'); if (dot && dot != base) *dot = 0;
	char parent[1024];
	if (outParent) snprintf(parent, sizeof parent, "%s", outParent);
	else if (slash) { size_t n = (size_t)(slash - path); if (n >= sizeof parent) n = sizeof parent - 1; memcpy(parent, path, n); parent[n] = 0; if (!n) strcpy(parent, "/"); }
	else strcpy(parent, ".");

	// 1. OpenMPT: every mainstream tracker format, played by OpenMPT's own engine.
	int rc = M2LConvertOpenMPT(path, parent, base, report, err, errLen);
	if (rc != M2L_NOT_RECOGNISED)
		return rc;

	// 2. PlayerPRO's own formats (MADH, MADK, MADI, MADF...), which only PlayerPRO reads.
	MADLibrary *lib = NULL;
	MADMusic *music = NULL;
	char type[5] = {0};
	MADErr e;
	if ((e = MADInitLibrary(NULL, &lib)) != MADNoErr) {
		snprintf(err, errLen, "PlayerPRO library failed to start (error %d)", e);
		return 10;
	}
	if ((e = MADMusicIdentifyCString(lib, type, (char *)path)) != MADNoErr) {
		snprintf(err, errLen, "Not a tracker song that OpenMPT or PlayerPRO can read");
		MADDisposeLibrary(lib);
		return 11;
	}
	if ((e = MADLoadMusicFileCString(lib, &music, type, (char *)path)) != MADNoErr || !music) {
		snprintf(err, errLen, "Couldn't load the %s file (error %d)", type, e);
		MADDisposeLibrary(lib);
		return 12;
	}
	rc = M2LConvertMusic(music, parent, base, report, err, errLen);
	MADDisposeMusic(&music, NULL);
	MADDisposeLibrary(lib);
	return rc;
}
