//
//  Exs.c - Logic Pro Sampler instruments (.exs).
//
//  An .exs file is a list of chunks: an 84-byte header (u32 0x0101 | type << 24,
//  u32 body size, u32 index, u32 flags, "TBOS", 64-byte name) and a body.
//  Types: 0 instrument, 1 zone, 2 group, 3 sample, 4 parameters. The chunks are
//  copied from an instrument Logic made (ExsTemplate.h) and these fields filled in
//  (offsets from the chunk start):
//    instrument: 88 zones, 92 groups, 96 samples, 100 parameter sets
//    zone:       85 root key, 89 coarse tune, 90/91 key range, 93/94 velocity range,
//                96/100 sample start/end, 104/108 loop start/end, 117 loop on,
//                172 group, 176 sample index
//    sample:     88 frames, 92 rate, 96 bits, 116 file size, 164 folder, 420 file name
//    parameters: u32 count, 100 one-byte ids, 100 s16 values (3/4 = pitch bend up/down)
//  References: gist.github.com/jpcima/09328280f6832b61892e416d261073e5 and
//  ConvertWithMoss (EXS24Parameters.java).
//
#include "Exs.h"
#include "ExsTemplate.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <limits.h>

static void w32(unsigned char *p, uint32_t v) { p[0] = (unsigned char)v; p[1] = (unsigned char)(v >> 8); p[2] = (unsigned char)(v >> 16); p[3] = (unsigned char)(v >> 24); }
static void setfield(unsigned char *p, size_t len, const char *s)
{
	memset(p, 0, len);
	size_t n = strlen(s); if (n > len - 1) n = len - 1;
	memcpy(p, s, n);
}
static void setname(unsigned char *chunk, const char *name) { setfield(chunk + 20, 64, name); }

typedef struct { unsigned char *p; size_t n, cap; } XB;
static void xput(XB *b, const void *d, size_t n)
{
	if (b->n + n > b->cap) { b->cap = (b->n + n) * 2 + 4096; b->p = realloc(b->p, b->cap); }
	memcpy(b->p + b->n, d, n); b->n += n;
}

size_t m2l_build_exs(unsigned char **out, const char *name, const M2LInst *in, const M2LSample *smp,
					 const char *sampleFolder)
{
	*out = NULL;
	if (!in || in->nzones <= 0) return 0;
	XB xb = {0};
	// samples in first-use order
	int *used = calloc((size_t)in->nzones, sizeof(int)), nused = 0;
	int *slotOf = calloc((size_t)in->nzones, sizeof(int));
	for (int z = 0; z < in->nzones; z++) {
		int s = in->zones[z].sample, k;
		for (k = 0; k < nused; k++) if (used[k] == s) break;
		if (k == nused) used[nused++] = s;
		slotOf[z] = k;
	}

	unsigned char hdr[EXS_T_ZONE - EXS_T_HEADER];
	memcpy(hdr, kExsTemplate + EXS_T_HEADER, sizeof hdr);
	setname(hdr, name);
	w32(hdr + 88, (uint32_t)in->nzones);
	w32(hdr + 92, 1);
	w32(hdr + 96, (uint32_t)nused);
	w32(hdr + 100, 1);
	xput(&xb, hdr, sizeof hdr);

	for (int z = 0; z < in->nzones; z++) {
		const M2LZone *zn = &in->zones[z];
		const M2LSample *s = &smp[zn->sample];
		unsigned char c[EXS_T_GROUP - EXS_T_ZONE];
		memcpy(c, kExsTemplate + EXS_T_ZONE, sizeof c);
		w32(c + 8, (uint32_t)z);
		char zname[32]; snprintf(zname, sizeof zname, "Zone #%d", z + 1);
		setname(c, zname);
		c[85] = (unsigned char)zn->root;
		c[86] = 0;
		c[89] = (unsigned char)(signed char)zn->coarse;
		c[90] = (unsigned char)zn->lo; c[91] = (unsigned char)zn->hi;
		c[93] = 0; c[94] = 127;
		w32(c + 96, 0);
		w32(c + 100, s->frames);
		if (s->looped && s->loopEnd > s->loopStart) {
			w32(c + 104, s->loopStart);
			w32(c + 108, s->loopEnd);
			c[117] = 1;
		} else {
			w32(c + 104, 0);
			w32(c + 108, s->frames ? s->frames - 1 : 0);
			c[117] = 0;
		}
		w32(c + 172, 0);
		w32(c + 176, (uint32_t)slotOf[z]);
		xput(&xb, c, sizeof c);
	}

	xput(&xb, kExsTemplate + EXS_T_GROUP, EXS_T_SAMPLE - EXS_T_GROUP);

	for (int k = 0; k < nused; k++) {
		const M2LSample *s = &smp[used[k]];
		unsigned char c[EXS_T_PARAM - EXS_T_SAMPLE];
		memcpy(c, kExsTemplate + EXS_T_SAMPLE, sizeof c);
		char file[160]; snprintf(file, sizeof file, "%s.wav", s->name);
		w32(c + 8, (uint32_t)k);
		setname(c, file);
		w32(c + 88, s->frames);
		w32(c + 92, s->rate);
		c[96] = 16;
		char wp[PATH_MAX + 200]; snprintf(wp, sizeof wp, "%s/%s", sampleFolder, file);
		struct stat st;
		w32(c + 116, stat(wp, &st) ? (uint32_t)(44 + s->frames * 2) : (uint32_t)st.st_size);
		setfield(c + 164, 256, sampleFolder);
		setfield(c + 420, sizeof c - 420, file);
		xput(&xb, c, sizeof c);
	}

	// pitch bend range up/down = M2L_BEND_RANGE
	unsigned char pc[EXS_T_END - EXS_T_PARAM];
	memcpy(pc, kExsTemplate + EXS_T_PARAM, sizeof pc);
	unsigned char *ids = pc + 84 + 4, *vals = pc + 84 + 4 + 100;
	const int want[2] = { 3, 4 };
	for (int w = 0; w < 2; w++) {
		int slot = -1;
		for (int i = 0; i < 100; i++) if (ids[i] == want[w]) { slot = i; break; }
		for (int i = 0; slot < 0 && i < 100; i++) if (ids[i] == 0) slot = i;
		if (slot < 0) continue;
		ids[slot] = (unsigned char)want[w];
		vals[2 * slot] = (unsigned char)M2L_BEND_RANGE; vals[2 * slot + 1] = 0;
	}
	xput(&xb, pc, sizeof pc);
	free(used); free(slotOf);
	*out = xb.p;
	return xb.n;
}

static void mkdirs(const char *p)
{
	char t[PATH_MAX + 64]; snprintf(t, sizeof t, "%s", p);
	for (char *s = t + 1; *s; s++) if (*s == '/') { *s = 0; mkdir(t, 0755); *s = '/'; }
	mkdir(t, 0755);
}

void m2l_exs_song_name(const char *song, const char *inst, char *out, size_t outLen)
{
	// short enough for the Sampler's 60-byte file name field with ".exs"
	char s[32] = {0}; strncpy(s, song, 26);
	size_t n = strlen(s); while (n && s[n - 1] == ' ') s[--n] = 0;
	char p[32] = {0}; strncpy(p, inst, 24);
	n = strlen(p); while (n && p[n - 1] == ' ') p[--n] = 0;
	snprintf(out, outLen, "%s - %s", s, p);
	for (char *c = out; *c; c++) if (*c == '/' || *c == ':' || (unsigned char)*c < 32) *c = '-';
}

int m2l_song_instruments(const char *song, const char *outDir, const M2LInst *inst, int ninst,
						 const M2LSample *smp, M2LSongInst *out)
{
	char abs[PATH_MAX + 1];
	if (!realpath(outDir, abs)) snprintf(abs, sizeof abs, "%s", outDir);
	char wavDir[PATH_MAX + 64], exsDir[PATH_MAX + 64], marker[PATH_MAX + 64];
	snprintf(wavDir, sizeof wavDir, "%s/Samples", abs);
	snprintf(exsDir, sizeof exsDir, "%s/Sampler Instruments", abs);
	snprintf(marker, sizeof marker, "%s/.musicapps-project-folder", abs);   // Logic project folder
	FILE *mk = fopen(marker, "ab"); if (mk) fclose(mk);
	mkdirs(exsDir);
	int n = 0;
	for (int i = 0; i < ninst; i++) {
		M2LSongInst *o = &out[i];
		memset(o, 0, sizeof *o);
		m2l_exs_song_name(song, inst[i].name, o->name, sizeof o->name);
		o->exsLen = m2l_build_exs(&o->exs, o->name, &inst[i], smp, wavDir);
		if (!o->exsLen) continue;
		snprintf(o->path, sizeof o->path, "%s/%s.exs", exsDir, o->name);
		FILE *f = fopen(o->path, "wb");
		if (f) { fwrite(o->exs, 1, o->exsLen, f); fclose(f); }
		n++;
	}
	return n;
}
