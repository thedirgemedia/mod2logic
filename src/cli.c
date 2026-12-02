// mod2logic song [more songs...] [-o folder] [-t template.logicx]
#include "Converter.h"
#include "LogicX.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>

int main(int argc, char **argv)
{
	const char *out = NULL;
	const char *tpl = getenv("MOD2LOGIC_TEMPLATE");
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-o") && i + 1 < argc) out = argv[++i];
		else if (!strcmp(argv[i], "-t") && i + 1 < argc) tpl = argv[++i];
	}
	// default: the template inside Mod2Logic.app next to this executable
	char guess[PATH_MAX + 64];
	if (!tpl) {
		char exe[PATH_MAX]; if (!realpath(argv[0], exe)) snprintf(exe, sizeof exe, "%s", argv[0]);
		char *sl = strrchr(exe, '/'); if (sl) *sl = 0; else strcpy(exe, ".");
		snprintf(guess, sizeof guess, "%s/Mod2Logic.app/Contents/Resources/Mod2Logic Template.logicx", exe);
		tpl = guess;
	}
	m2l_set_logic_template(tpl);

	int fails = 0, n = 0;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-o") || !strcmp(argv[i], "-t")) { i++; continue; }
		M2LReport r; memset(&r, 0, sizeof r); char err[512] = {0}; n++;
		if (M2LConvertFile(argv[i], out, &r, err, sizeof err)) { fprintf(stderr, "%s: %s\n", argv[i], err); fails++; continue; }
		printf("%s -> %s\n  %d tracks, %d instruments, %d samples, %d notes, %.0f s\n",
			   argv[i], r.outDir, r.tracks, r.presets, r.samples, r.notes, r.seconds);
		if (r.logicProject[0]) printf("  Logic project: %s\n", r.logicProject);
		if (r.logicNote[0]) printf("  Logic project: %s\n", r.logicNote);
	}
	if (!n) { fprintf(stderr, "usage: mod2logic song [...] [-o folder] [-t template.logicx]\n"); return 2; }
	return fails ? 1 : 0;
}
