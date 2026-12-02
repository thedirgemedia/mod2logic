//
//  Writer.c - MIDI, SoundFont 2, WAV and readme writers.
//
#include "Writer.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <errno.h>
#include <sys/stat.h>

// ---------------------------------------------------------------- buffers
typedef struct Buf { uint8_t *p; size_t n, cap; } Buf;
static void bput(Buf *b, const void *d, size_t n)
{
	if (b->n + n > b->cap) {
		size_t c = b->cap ? b->cap : 4096;
		while (c < b->n + n) c *= 2;
		b->p = realloc(b->p, c); b->cap = c;
	}
	memcpy(b->p + b->n, d, n); b->n += n;
}
static void b8(Buf *b, uint8_t v) { bput(b, &v, 1); }
static void b16le(Buf *b, uint16_t v) { uint8_t t[2] = { v, v >> 8 }; bput(b, t, 2); }
static void b32le(Buf *b, uint32_t v) { uint8_t t[4] = { v, v >> 8, v >> 16, v >> 24 }; bput(b, t, 4); }
static void b16be(Buf *b, uint16_t v) { uint8_t t[2] = { v >> 8, v }; bput(b, t, 2); }
static void b32be(Buf *b, uint32_t v) { uint8_t t[4] = { v >> 24, v >> 16, v >> 8, v }; bput(b, t, 4); }
static void bfourcc(Buf *b, const char *c) { bput(b, c, 4); }
static void bpadname(Buf *b, const char *s, size_t n) { char t[64] = {0}; strncpy(t, s, n); bput(b, t, n); }
static void set32le(Buf *b, size_t at, uint32_t v) { uint8_t t[4] = { v, v >> 8, v >> 16, v >> 24 }; memcpy(b->p + at, t, 4); }
static int writefile(const char *path, const Buf *b)
{
	FILE *f = fopen(path, "wb");
	if (!f) return -1;
	size_t w = fwrite(b->p, 1, b->n, f);
	int bad = (w != b->n);
	if (fclose(f) != 0) bad = 1;
	return bad ? -1 : 0;
}

int m2l_clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }
int m2l_mkdirp(const char *p) { return (mkdir(p, 0755) == 0 || errno == EEXIST) ? 0 : -1; }

void m2l_cleanname(const char *in, size_t inLen, char *out, size_t outLen, int forFile)
{
	size_t o = 0;
	for (size_t i = 0; i < inLen && in[i] && o + 1 < outLen; i++) {
		unsigned char c = (unsigned char)in[i];
		if (c < 32 || c > 126) c = ' ';
		if (forFile && (c == '/' || c == ':' || c == '\\')) c = '-';
		out[o++] = c;
	}
	out[o] = 0;
	while (o > 0 && out[o - 1] == ' ') out[--o] = 0;
	size_t s = 0; while (out[s] == ' ') s++;
	if (s) memmove(out, out + s, strlen(out + s) + 1);
}

// ---------------------------------------------------------------- MIDI
static uint32_t gSeq;
void m2l_addev(M2LTrack *t, uint32_t tick, int prio, int len, const uint8_t *d)
{
	if (t->n == t->cap) { t->cap = t->cap ? t->cap * 2 : 256; t->e = realloc(t->e, t->cap * sizeof(M2LEv)); }
	M2LEv *e = &t->e[t->n++];
	e->tick = tick; e->prio = (uint8_t)prio; e->len = (uint8_t)len; e->seq = gSeq++;
	memcpy(e->d, d, len);
}
static int evcmp(const void *a, const void *b)
{
	const M2LEv *x = a, *y = b;
	if (x->tick != y->tick) return x->tick < y->tick ? -1 : 1;
	if (x->prio != y->prio) return x->prio < y->prio ? -1 : 1;
	return x->seq < y->seq ? -1 : (x->seq > y->seq);
}
static void vlq(Buf *b, uint32_t v)
{
	uint8_t t[5]; int n = 0;
	t[n++] = v & 0x7F;
	while ((v >>= 7)) t[n++] = 0x80 | (v & 0x7F);
	while (n) b8(b, t[--n]);
}
void m2l_meta(M2LTrack *t, uint32_t tick, uint8_t type, const void *data, int len)
{
	uint8_t d[8] = { 0xFF, type, (uint8_t)len };
	memcpy(d + 3, data, len);
	m2l_addev(t, tick, 0, 3 + len, d);
}
void m2l_tempo(M2LTrack *cond, uint32_t tick, double usPerQuarter)
{
	uint32_t us = (uint32_t)m2l_clampi((int)lround(usPerQuarter), 1, 0xFFFFFF);
	uint8_t d[3] = { (uint8_t)(us >> 16), (uint8_t)(us >> 8), (uint8_t)us };
	m2l_meta(cond, tick, 0x51, d, 3);
}
static int channelFor(int trackIdx)
{
	int ch = trackIdx % 15;      // skip MIDI channel 10 (index 9): Logic may treat it as drums
	return ch >= 9 ? ch + 1 : ch;
}
void m2l_track_init(M2LTrack *t, int trackIndex, int program)
{
	if (t->used) return;
	t->used = 1;
	t->channel = channelFor(trackIndex);
	for (int i = 0; i < 128; i++) t->ctl[i] = -1;
	t->bend = -1;
	uint8_t pc[2] = { (uint8_t)(0xC0 | t->channel), (uint8_t)(program & 0x7F) };
	m2l_addev(t, 0, 1, 2, pc);
	if (program > 127) {
		uint8_t bs[3] = { (uint8_t)(0xB0 | t->channel), 0, (uint8_t)(program >> 7) };
		m2l_addev(t, 0, 0, 3, bs);
	}
	uint8_t r[4][3] = { {0xB0, 101, 0}, {0xB0, 100, 0}, {0xB0, 6, M2L_BEND_RANGE}, {0xB0, 38, 0} };
	for (int i = 0; i < 4; i++) { r[i][0] |= t->channel; m2l_addev(t, 0, 1, 3, r[i]); }
}
void m2l_cc(M2LTrack *t, uint32_t tick, int ctl, int val)
{
	val = m2l_clampi(val, 0, 127);
	if (t->ctl[ctl] == val) return;
	t->ctl[ctl] = val;
	uint8_t d[3] = { (uint8_t)(0xB0 | t->channel), (uint8_t)ctl, (uint8_t)val };
	m2l_addev(t, tick, 1, 3, d);
}
void m2l_bend(M2LTrack *t, uint32_t tick, int v)
{
	v = m2l_clampi(v, 0, 16383);
	if (v == t->bend) return;
	t->bend = v;
	uint8_t d[3] = { (uint8_t)(0xE0 | t->channel), (uint8_t)(v & 0x7F), (uint8_t)(v >> 7) };
	m2l_addev(t, tick, 1, 3, d);
}
void m2l_note(M2LTrack *t, uint32_t tick, int on, int key, int vel)
{
	if (on) {
		uint8_t d[3] = { (uint8_t)(0x90 | t->channel), (uint8_t)key, (uint8_t)vel };
		m2l_addev(t, tick, 2, 3, d);
		t->notes++;
	} else {
		uint8_t d[3] = { (uint8_t)(0x80 | t->channel), (uint8_t)key, 0 };
		m2l_addev(t, tick, 0, 3, d);
	}
}
static void writetrack(Buf *mid, M2LTrack *t, const char *name)
{
	Buf tr = {0};
	if (name) {
		size_t l = strlen(name);
		vlq(&tr, 0); b8(&tr, 0xFF); b8(&tr, 0x03); vlq(&tr, (uint32_t)l); bput(&tr, name, l);
	}
	qsort(t->e, t->n, sizeof(M2LEv), evcmp);
	uint32_t last = 0;
	for (size_t i = 0; i < t->n; i++) {
		M2LEv *e = &t->e[i];
		vlq(&tr, e->tick - last); last = e->tick;
		bput(&tr, e->d, e->len);
	}
	vlq(&tr, 0); b8(&tr, 0xFF); b8(&tr, 0x2F); b8(&tr, 0);
	bfourcc(mid, "MTrk"); b32be(mid, (uint32_t)tr.n); bput(mid, tr.p, tr.n);
	free(tr.p);
}
int m2l_write_midi(const char *path, M2LTrack *cond, const char *songName, M2LTrack *tracks, int ntracks)
{
	Buf mid = {0};
	int ntr = 0;
	for (int i = 0; i < ntracks; i++) if (tracks[i].used && tracks[i].notes) ntr++;
	bfourcc(&mid, "MThd"); b32be(&mid, 6); b16be(&mid, 1); b16be(&mid, (uint16_t)(ntr + 1)); b16be(&mid, M2L_PPQ);
	writetrack(&mid, cond, songName);
	for (int i = 0; i < ntracks; i++)
		if (tracks[i].used && tracks[i].notes) writetrack(&mid, &tracks[i], tracks[i].name);
	int rc = writefile(path, &mid);
	free(mid.p);
	return rc;
}
void m2l_free_track(M2LTrack *t) { free(t->e); t->e = NULL; t->n = t->cap = 0; }

// ---------------------------------------------------------------- WAV
void m2l_write_wav(const char *path, const M2LSample *s)
{
	Buf b = {0};
	bfourcc(&b, "RIFF"); b32le(&b, 0); bfourcc(&b, "WAVE");
	bfourcc(&b, "fmt "); b32le(&b, 16); b16le(&b, 1); b16le(&b, 1); b32le(&b, s->rate);
	b32le(&b, s->rate * 2); b16le(&b, 2); b16le(&b, 16);
	bfourcc(&b, "data"); b32le(&b, s->frames * 2);
	for (uint32_t i = 0; i < s->frames; i++) b16le(&b, (uint16_t)s->pcm[i]);
	bfourcc(&b, "smpl"); b32le(&b, 36 + (s->looped ? 24 : 0));
	b32le(&b, 0); b32le(&b, 0); b32le(&b, s->rate ? 1000000000u / s->rate : 0);
	b32le(&b, (uint32_t)m2l_clampi(s->root, 0, 127)); b32le(&b, 0); b32le(&b, 0); b32le(&b, 0);
	b32le(&b, s->looped ? 1 : 0); b32le(&b, 0);
	if (s->looped) {
		b32le(&b, 0); b32le(&b, s->pingpong ? 1 : 0);
		b32le(&b, s->loopStart); b32le(&b, s->loopEnd - 1); b32le(&b, 0); b32le(&b, 0);
	}
	set32le(&b, 4, (uint32_t)(b.n - 8));
	writefile(path, &b);
	free(b.p);
}

// ---------------------------------------------------------------- SoundFont 2
enum { GEN_releaseVolEnv = 38, GEN_instrument = 41, GEN_keyRange = 43, GEN_coarseTune = 51,
	   GEN_sampleID = 53, GEN_sampleModes = 54, GEN_overridingRootKey = 58 };

static void gen(Buf *g, int op, int amount) { b16le(g, (uint16_t)op); b16le(g, (uint16_t)(int16_t)amount); }
static void genRange(Buf *g, int lo, int hi) { b16le(g, GEN_keyRange); b8(g, (uint8_t)lo); b8(g, (uint8_t)hi); }
static void list(Buf *out, const char *type, const Buf *body)
{
	bfourcc(out, "LIST"); b32le(out, (uint32_t)(4 + body->n)); bfourcc(out, type); bput(out, body->p, body->n);
}
static void chunk(Buf *out, const char *id, const Buf *body)
{
	bfourcc(out, id); b32le(out, (uint32_t)body->n); bput(out, body->p, body->n);
	if (body->n & 1) b8(out, 0);
}
static void zstr(Buf *b, const char *s) { size_t l = strlen(s) + 1; bput(b, s, l); if (l & 1) b8(b, 0); }

int m2l_release_tc(double seconds)
{
	if (seconds < 0.001) seconds = 0.001;
	return m2l_clampi((int)lround(1200.0 * log2(seconds)), -12000, 8000);
}

void m2l_inst_addzone(M2LInst *in, int lo, int hi, int sample, int root, int coarse)
{
	if (in->nzones == in->capzones) {
		in->capzones = in->capzones ? in->capzones * 2 : 8;
		in->zones = realloc(in->zones, in->capzones * sizeof(M2LZone));
	}
	M2LZone z = { lo, hi, sample, root, coarse };
	in->zones[in->nzones++] = z;
}

int m2l_write_sf2(const char *path, const char *bankName, const char *software, M2LInst *inst, int ninst, M2LSample *smps, int nsmp)
{
	if (ninst <= 0 || nsmp <= 0) return -2;
	Buf smpl = {0}, phdr = {0}, pbag = {0}, pmod = {0}, pgen = {0}, ins = {0}, ibag = {0}, imod = {0}, igen = {0}, shdr = {0};
	for (int i = 0; i < nsmp; i++) {
		smps[i].sf2Start = (uint32_t)(smpl.n / 2);
		for (uint32_t f = 0; f < smps[i].frames; f++) b16le(&smpl, (uint16_t)smps[i].pcm[f]);
		for (int z = 0; z < 46; z++) b16le(&smpl, 0);
	}
	for (int i = 0; i < nsmp; i++) {
		M2LSample *s = &smps[i];
		bpadname(&shdr, s->name, 20);
		b32le(&shdr, s->sf2Start); b32le(&shdr, s->sf2Start + s->frames);
		uint32_t ls = s->looped ? s->loopStart : 0, le = s->looped ? s->loopEnd : (s->frames > 1 ? s->frames - 1 : 1);
		b32le(&shdr, s->sf2Start + ls); b32le(&shdr, s->sf2Start + le);
		b32le(&shdr, s->rate); b8(&shdr, (uint8_t)m2l_clampi(s->root, 0, 127)); b8(&shdr, 0);
		b16le(&shdr, 0); b16le(&shdr, 1);
	}
	bpadname(&shdr, "EOS", 20); for (int z = 0; z < 26; z++) b8(&shdr, 0);

	int igIdx = 0, ibIdx = 0, pgIdx = 0, pbIdx = 0;
	for (int k = 0; k < ninst; k++) {
		M2LInst *in = &inst[k];
		bpadname(&ins, in->name, 20); b16le(&ins, (uint16_t)ibIdx);
		for (int z = 0; z < in->nzones; z++) {
			M2LZone *zn = &in->zones[z];
			if (zn->sample < 0 || zn->sample >= nsmp) continue;
			b16le(&ibag, (uint16_t)igIdx); b16le(&ibag, 0); ibIdx++;
			genRange(&igen, m2l_clampi(zn->lo, 0, 127), m2l_clampi(zn->hi, 0, 127)); igIdx++;
			if (zn->coarse) { gen(&igen, GEN_coarseTune, zn->coarse); igIdx++; }
			gen(&igen, GEN_releaseVolEnv, in->releaseTC); igIdx++;
			gen(&igen, GEN_sampleModes, smps[zn->sample].looped ? (smps[zn->sample].sustainLoop ? 3 : 1) : 0); igIdx++;
			gen(&igen, GEN_overridingRootKey, m2l_clampi(zn->root, 0, 127)); igIdx++;
			gen(&igen, GEN_sampleID, zn->sample); igIdx++;
		}
		bpadname(&phdr, in->name, 20); b16le(&phdr, (uint16_t)in->program); b16le(&phdr, (uint16_t)in->bank);
		b16le(&phdr, (uint16_t)pbIdx); b32le(&phdr, 0); b32le(&phdr, 0); b32le(&phdr, 0);
		b16le(&pbag, (uint16_t)pgIdx); b16le(&pbag, 0); pbIdx++;
		gen(&pgen, GEN_instrument, k); pgIdx++;
	}
	bpadname(&phdr, "EOP", 20); b16le(&phdr, 0); b16le(&phdr, 0); b16le(&phdr, (uint16_t)pbIdx); b32le(&phdr, 0); b32le(&phdr, 0); b32le(&phdr, 0);
	b16le(&pbag, (uint16_t)pgIdx); b16le(&pbag, 0);
	for (int z = 0; z < 10; z++) b8(&pmod, 0);
	gen(&pgen, 0, 0);
	bpadname(&ins, "EOI", 20); b16le(&ins, (uint16_t)ibIdx);
	b16le(&ibag, (uint16_t)igIdx); b16le(&ibag, 0);
	for (int z = 0; z < 10; z++) b8(&imod, 0);
	gen(&igen, 0, 0);

	Buf info = {0}, tmp = {0}, sdta = {0}, pdta = {0}, out = {0}, body = {0};
	tmp.n = 0; b16le(&tmp, 2); b16le(&tmp, 1); chunk(&info, "ifil", &tmp);
	tmp.n = 0; bput(&tmp, "EMU8000", 8); chunk(&info, "isng", &tmp);
	tmp.n = 0; { char nm[256]; snprintf(nm, sizeof nm, "%s", bankName); zstr(&tmp, nm); } chunk(&info, "INAM", &tmp);
	tmp.n = 0; zstr(&tmp, software); chunk(&info, "ISFT", &tmp);
	chunk(&sdta, "smpl", &smpl);
	chunk(&pdta, "phdr", &phdr); chunk(&pdta, "pbag", &pbag); chunk(&pdta, "pmod", &pmod); chunk(&pdta, "pgen", &pgen);
	chunk(&pdta, "inst", &ins); chunk(&pdta, "ibag", &ibag); chunk(&pdta, "imod", &imod); chunk(&pdta, "igen", &igen);
	chunk(&pdta, "shdr", &shdr);
	list(&body, "INFO", &info); list(&body, "sdta", &sdta); list(&body, "pdta", &pdta);
	bfourcc(&out, "RIFF"); b32le(&out, (uint32_t)(4 + body.n)); bfourcc(&out, "sfbk"); bput(&out, body.p, body.n);
	int rc = writefile(path, &out);
	Buf *all[] = { &smpl, &phdr, &pbag, &pmod, &pgen, &ins, &ibag, &imod, &igen, &shdr, &info, &tmp, &sdta, &pdta, &out, &body };
	for (size_t i = 0; i < sizeof all / sizeof all[0]; i++) free(all[i]->p);
	return rc;
}

// ---------------------------------------------------------------- README
void m2l_write_readme(const char *dir, const char *songName, const char *base, const char *sourceFormat,
					  int tracks, int presets, int samples, int notes, double seconds, const char *extraNotes)
{
	char rd[1300]; snprintf(rd, sizeof rd, "%s/How to open in Logic.txt", dir);
	FILE *f = fopen(rd, "w");
	if (!f) return;
	fprintf(f,
		"%s (%s) - converted by Mod2Logic\n\n"
		"%s.logicx\n    Logic Pro project, one Sampler track per instrument. The instruments are\n"
		"    stored in the project and play the files in Samples/: keep this folder together.\n"
		"Sampler Instruments/\n    the same instruments as .exs files\n"
		"%s.mid\n    MIDI file: one track per instrument, tempo map, pitch-bend range 24\n"
		"%s.sf2\n    SoundFont, for use outside Logic\n\n"
		"%s\n\n"
		"%d tracks, %d instruments, %d samples, %d notes, %.0f seconds.\n",
		songName, sourceFormat, base, base, base, extraNotes ? extraNotes : "", tracks, presets, samples, notes, seconds);
	fclose(f);
}
