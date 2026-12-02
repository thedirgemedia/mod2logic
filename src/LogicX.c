//
//  LogicX.c - write a Logic Pro project (.logicx) by filling in a template.
//
//  The template is a project saved by Logic: Sampler tracks, each with one empty MIDI
//  region at bar 1. Each song track gets a template track (name, Sampler instrument,
//  region events); unused template tracks are removed and the tempo map is rebuilt.
//
//  ProjectData layout: 24-byte header, then records of a 36-byte header (payload size
//  at +0x1c) plus payload. Format notes: LogicProFormatWriter (PROJECTDATA_FORMAT.md),
//  plus comparisons of projects saved by Logic 13.
//
#include "LogicX.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <dirent.h>
#include <unistd.h>
#include <errno.h>
#ifdef __APPLE__
#include <copyfile.h>
#include <CoreFoundation/CoreFoundation.h>
#endif

#define HDR 0x24
#define ORIGIN 38400u          // bar 1 at 960 PPQ
#define IVNE_NAME_LEN 0xc2
#define IVNE_NAME 0xc4
#define IVNE_UUID_REL 0x11f    // channel UUID, relative to the end of its name
#define OCUA_UUID 0xe9
#define EXS_FIELD 60

typedef struct { uint8_t *p; size_t n; int dead; } Rec;
typedef struct { uint8_t root[24]; Rec *r; size_t n; } PD;

static uint32_t rd32(const uint8_t *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }
static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static void wr32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static int tagis(const Rec *r, const char *t) { return r->n >= HDR && !r->dead && memcmp(r->p, t, 4) == 0; }
static uint32_t ridx(const Rec *r) { return rd32(r->p + 8); }
static void fixsize(Rec *r) { wr32(r->p + 0x1c, (uint32_t)(r->n - HDR)); }

static int seterr(char *err, int errLen, const char *msg)
{
	if (err && errLen > 0) snprintf(err, (size_t)errLen, "%s", msg);
	return 1;
}

static int pd_load(PD *pd, const char *path)
{
	FILE *f = fopen(path, "rb");
	if (!f) return 1;
	fseek(f, 0, SEEK_END); long len = ftell(f); fseek(f, 0, SEEK_SET);
	if (len < 24) { fclose(f); return 1; }
	uint8_t *buf = malloc((size_t)len);
	if (fread(buf, 1, (size_t)len, f) != (size_t)len) { fclose(f); free(buf); return 1; }
	fclose(f);
	if (memcmp(buf, "\x23\x47\xc0\xab", 4) != 0) { free(buf); return 2; }
	memcpy(pd->root, buf, 24);
	size_t cap = 1024; pd->r = calloc(cap, sizeof(Rec)); pd->n = 0;
	size_t o = 24;
	while (o + HDR <= (size_t)len) {
		size_t sz = HDR + rd32(buf + o + 0x1c);
		if (o + sz > (size_t)len) { free(buf); return 3; }
		if (pd->n == cap) { cap *= 2; pd->r = realloc(pd->r, cap * sizeof(Rec)); }
		Rec *r = &pd->r[pd->n++];
		r->p = malloc(sz); memcpy(r->p, buf + o, sz); r->n = sz; r->dead = 0;
		o += sz;
	}
	free(buf);
	return o == (size_t)len ? 0 : 3;
}

static int pd_save(PD *pd, const char *path)
{
	size_t total = 24;
	for (size_t i = 0; i < pd->n; i++) if (!pd->r[i].dead) total += pd->r[i].n;
	wr32(pd->root + 0x10, (uint32_t)(total - 24));
	FILE *f = fopen(path, "wb");
	if (!f) return 1;
	fwrite(pd->root, 1, 24, f);
	for (size_t i = 0; i < pd->n; i++) if (!pd->r[i].dead) fwrite(pd->r[i].p, 1, pd->r[i].n, f);
	return fclose(f) ? 1 : 0;
}

static void pd_free(PD *pd)
{
	for (size_t i = 0; i < pd->n; i++) free(pd->r[i].p);
	free(pd->r); pd->r = NULL; pd->n = 0;
}

// Replace bytes [off, off+oldLen) of a record and fix its size.
static void splice(Rec *r, size_t off, size_t oldLen, const uint8_t *nw, size_t nwLen)
{
	size_t n = r->n - oldLen + nwLen;
	uint8_t *p = malloc(n);
	memcpy(p, r->p, off);
	memcpy(p + off, nw, nwLen);
	memcpy(p + off + nwLen, r->p + off + oldLen, r->n - off - oldLen);
	free(r->p); r->p = p; r->n = n;
	fixsize(r);
}

// Name fields: u16 length, latin-1 bytes, padded to even.
static void setname(Rec *r, size_t lenOff, const char *name)
{
	uint8_t f[256]; size_t n = strlen(name); if (n > 200) n = 200;
	wr16(f, (uint16_t)n); memcpy(f + 2, name, n);
	size_t fl = 2 + n; if (n & 1) f[fl++] = 0;
	uint16_t old = rd16(r->p + lenOff);
	splice(r, lenOff, 2 + old + (old & 1), f, fl);
}
static size_t nameend(const Rec *r, size_t lenOff)
{
	uint16_t n = rd16(r->p + lenOff);
	return lenOff + 2 + n + (n & 1);
}

// ---------------------------------------------------------------- template tracks

typedef struct {
	uint32_t chan;        // channel index (ivnE)
	Rec *ivne;            // channel: track name
	Rec *strip;           // mixer strip (OCuA)
	Rec *sampler;         // Sampler insert (UCuA)
	Rec *region;          // region (qeSM): name, length
	Rec *notes;           // region events (qSvE)
	uint32_t cluster;     // region cluster index
} Slot;

static Rec *find_ivne(PD *pd, uint32_t chan)
{
	for (size_t i = 0; i < pd->n; i++) if (tagis(&pd->r[i], "ivnE") && ridx(&pd->r[i]) == chan) return &pd->r[i];
	return NULL;
}

// The mixer strip carries the channel's UUID.
static Rec *find_strip(PD *pd, Rec *ivne)
{
	size_t ne = nameend(ivne, IVNE_NAME_LEN);
	if (ne + IVNE_UUID_REL + 16 > ivne->n) return NULL;
	const uint8_t *uuid = ivne->p + ne + IVNE_UUID_REL;
	for (size_t i = 0; i < pd->n; i++) {
		Rec *r = &pd->r[i];
		if (tagis(r, "OCuA") && r->n >= OCUA_UUID + 16 && memcmp(r->p + OCUA_UUID, uuid, 16) == 0) return r;
	}
	return NULL;
}

// Inserts (UCuA) belong to a strip through the strip id at +0x0c.
static Rec *find_sampler(PD *pd, Rec *strip)
{
	uint32_t id = rd32(strip->p + 0x0c) >> 16;
	for (size_t i = 0; i < pd->n; i++) {
		Rec *r = &pd->r[i];
		if (!tagis(r, "UCuA") || (rd32(r->p + 0x0c) >> 16) != id || r->n < HDR + 0x84) continue;
		if (rd16(r->p + HDR + 4) == 1 && memcmp(r->p + HDR + 0x78, "Sampler", 8) == 0) return r;
	}
	return NULL;
}

// Region placements (0x50-byte events, marker 0x20) live in the arrange qSvE.
static Rec *find_arrange(PD *pd)
{
	for (size_t i = 0; i < pd->n; i++) {
		Rec *r = &pd->r[i];
		if (tagis(r, "qSvE") && ridx(r) == 0x40000 && r->n >= HDR + 0x50 && r->p[HDR] == 0x20) return r;
	}
	return NULL;
}

static int build_slots(PD *pd, Slot *slots, int max, char *err, int errLen)
{
	Rec *arr = find_arrange(pd);
	if (!arr) return -seterr(err, errLen, "template has no MIDI regions");
	// track order: arrange rows (karT @0x40000) by row number
	uint32_t order[512]; int nrows = 0;
	for (int row = 0; row < 512 && nrows < 512; row++) {
		for (size_t i = 0; i < pd->n; i++) {
			Rec *r = &pd->r[i];
			if (tagis(r, "karT") && ridx(r) == 0x40000 && rd16(r->p + 0x12) == row && r->n >= HDR + 0x0c) {
				order[nrows++] = rd32(r->p + HDR + 8) << 16;
				break;
			}
		}
	}
	int ns = 0;
	for (int k = 0; k < nrows && ns < max; k++) {
		uint32_t chan = order[k];
		size_t o = HDR;
		while (o + 0x50 <= arr->n && arr->p[o] == 0x20) {
			if ((rd32(arr->p + o + 0x10) << 16) == chan) break;
			o += 0x50;
		}
		if (o + 0x50 > arr->n || arr->p[o] != 0x20) continue;
		Slot *s = &slots[ns];
		memset(s, 0, sizeof *s);
		s->chan = chan;
		s->cluster = rd32(arr->p + o + 0x20) << 16;
		s->ivne = find_ivne(pd, chan);
		s->strip = s->ivne ? find_strip(pd, s->ivne) : NULL;
		s->sampler = s->strip ? find_sampler(pd, s->strip) : NULL;
		for (size_t i = 0; i < pd->n; i++) {
			Rec *r = &pd->r[i];
			if (ridx(r) != s->cluster) continue;
			if (tagis(r, "qeSM") && r->n > 0x120) s->region = r;
			if (tagis(r, "qSvE")) s->notes = r;
		}
		if (s->ivne && s->strip && s->sampler && s->region && s->notes) ns++;
	}
	if (!ns) return -seterr(err, errLen, "template has no usable Sampler tracks");
	return ns;
}

// ---------------------------------------------------------------- region events
//
// Notes: 32 bytes, 0x90, position at +4 (ORIGIN + tick at 960 PPQ), velocity +0x0b,
// key +0x0c, length +0x1c. Controllers and pitch bend: 16 bytes, 0xB0 / 0xE0,
// data2 +0x0b, data1 +0x0c; Logic sets +1 to 0x20 when data2 >= 0x60.

typedef struct { uint32_t pos; int kind; uint8_t b[32]; uint32_t seq; } LEv;   // kind 1 = note
typedef struct { LEv *e; size_t n, cap; } LEvs;
static LEv *lev_add(LEvs *v)
{
	if (v->n == v->cap) { v->cap = v->cap ? v->cap * 2 : 512; v->e = realloc(v->e, v->cap * sizeof(LEv)); }
	LEv *e = &v->e[v->n]; memset(e, 0, sizeof *e); e->seq = (uint32_t)v->n; v->n++;
	return e;
}
static int levcmp(const void *a, const void *b)
{
	const LEv *x = a, *y = b;
	if (x->pos != y->pos) return x->pos < y->pos ? -1 : 1;
	return x->seq < y->seq ? -1 : (x->seq > y->seq);
}
static int m2lcmp(const void *a, const void *b)
{
	const M2LEv *x = a, *y = b;
	if (x->tick != y->tick) return x->tick < y->tick ? -1 : 1;
	if (x->prio != y->prio) return x->prio < y->prio ? -1 : 1;
	return x->seq < y->seq ? -1 : (x->seq > y->seq);
}
static uint32_t to960(uint32_t t) { return (uint32_t)(((uint64_t)t * 960 + M2L_PPQ / 2) / M2L_PPQ); }

static void ctl_event(LEvs *v, uint32_t tick, uint8_t status, uint8_t d1, uint8_t d2)
{
	LEv *e = lev_add(v);
	e->pos = ORIGIN + tick; e->kind = 0;
	e->b[0] = status; e->b[1] = d2 >= 0x60 ? 0x20 : 0;
	wr32(e->b + 4, e->pos);
	e->b[0x0b] = d2; e->b[0x0c] = d1; e->b[0x0f] = 0x01;
}

// One MIDI track to region events. Returns the last note-on/off tick (960 PPQ).
static uint32_t track_events(M2LTrack *t, LEvs *v)
{
	qsort(t->e, t->n, sizeof(M2LEv), m2lcmp);
	size_t *pend[128] = {0}; size_t np[128] = {0}, cp[128] = {0};   // open notes per key, FIFO
	uint32_t end = 0;
	for (size_t i = 0; i < t->n; i++) {
		M2LEv *m = &t->e[i];
		uint32_t tick = to960(m->tick);
		uint8_t st = m->d[0] & 0xF0;
		if (m->d[0] == 0xFF || m->len < 3) continue;
		if (st == 0x90 && m->d[2] > 0) {
			uint8_t key = m->d[1] & 0x7F;
			LEv *e = lev_add(v);
			e->pos = ORIGIN + tick; e->kind = 1;
			e->b[0] = 0x90; wr32(e->b + 4, e->pos);
			e->b[0x0b] = m->d[2]; e->b[0x0c] = key; e->b[0x0f] = 0x01;
			e->b[0x10] = 0x40; e->b[0x17] = 0x89;
			wr32(e->b + 0x1c, 1);
			if (np[key] == cp[key]) { cp[key] = cp[key] ? cp[key] * 2 : 8; pend[key] = realloc(pend[key], cp[key] * sizeof(size_t)); }
			pend[key][np[key]++] = v->n - 1;
			if (tick > end) end = tick;
		} else if (st == 0x80 || st == 0x90) {
			uint8_t key = m->d[1] & 0x7F;
			if (np[key]) {
				LEv *e = &v->e[pend[key][0]];
				memmove(pend[key], pend[key] + 1, (np[key] - 1) * sizeof(size_t)); np[key]--;
				uint32_t start = e->pos - ORIGIN;
				wr32(e->b + 0x1c, tick > start ? tick - start : 1);
			}
			if (tick > end) end = tick;
		} else if (st == 0xB0 || st == 0xE0) {
			ctl_event(v, tick, st, m->d[1] & 0x7F, m->d[2] & 0x7F);
		}
	}
	for (int k = 0; k < 128; k++) {
		for (size_t j = 0; j < np[k]; j++) {
			LEv *e = &v->e[pend[k][j]];
			uint32_t start = e->pos - ORIGIN;
			wr32(e->b + 0x1c, end > start ? end - start : 240);
		}
		free(pend[k]);
	}
	qsort(v->e, v->n, sizeof(LEv), levcmp);
	return end;
}

static const uint8_t TAIL[16] = { 0xf1, 0, 0, 0, 0xff, 0xff, 0xff, 0x3f, 0, 0, 0, 0, 0, 0, 0, 0 };

static void set_events(Rec *q, LEvs *v)
{
	size_t n = 0;
	for (size_t i = 0; i < v->n; i++) n += v->e[i].kind ? 32 : 16;
	uint8_t *p = malloc(n + 16), *w = p;
	for (size_t i = 0; i < v->n; i++) { size_t s = v->e[i].kind ? 32 : 16; memcpy(w, v->e[i].b, s); w += s; }
	memcpy(w, TAIL, 16);
	splice(q, HDR, q->n - HDR, p, n + 16);
	free(p);
}

// ---------------------------------------------------------------- tempo
//
// Tempo events: 32 bytes in the qSvE whose payload starts 60 00 00 00. Tempo is
// BPM x 10000; +0x18 is the time in 1/2000 s from 7,200,000. The first tempo is also
// stored at three places in the song record (gnoS).

static int set_tempo_map(PD *pd, M2LTrack *cond, double *firstBpm)
{
	Rec *q = NULL;
	for (size_t i = 0; i < pd->n; i++) {
		Rec *r = &pd->r[i];
		if (tagis(r, "qSvE") && r->n > HDR + 0x20 && memcmp(r->p + HDR, "\x60\0\0\0", 4) == 0) { q = r; break; }
	}
	if (!q) return 1;
	size_t cap = 64, n = 0;
	uint32_t *tk = malloc(cap * sizeof *tk); double *bpm = malloc(cap * sizeof *bpm);
	if (cond) {
		qsort(cond->e, cond->n, sizeof(M2LEv), m2lcmp);
		for (size_t i = 0; i < cond->n; i++) {
			M2LEv *m = &cond->e[i];
			if (m->d[0] != 0xFF || m->d[1] != 0x51 || m->len < 6) continue;
			uint32_t us = (m->d[3] << 16) | (m->d[4] << 8) | m->d[5];
			if (!us) continue;
			uint32_t t = to960(m->tick);
			double b = 60000000.0 / us;
			if (n && tk[n - 1] == t) { bpm[n - 1] = b; continue; }
			if (n && fabs(bpm[n - 1] - b) < 0.00005) continue;
			if (n == cap) { cap *= 2; tk = realloc(tk, cap * sizeof *tk); bpm = realloc(bpm, cap * sizeof *bpm); }
			tk[n] = t; bpm[n] = b; n++;
		}
	}
	if (!n || tk[0] != 0) {
		if (n == cap) { cap++; tk = realloc(tk, cap * sizeof *tk); bpm = realloc(bpm, cap * sizeof *bpm); }
		memmove(tk + 1, tk, n * sizeof *tk); memmove(bpm + 1, bpm, n * sizeof *bpm);
		tk[0] = 0; bpm[0] = n ? bpm[1] : 120.0; n++;
	}
	uint8_t *p = calloc(n * 32 + 16, 1);
	double sec = 0;
	for (size_t i = 0; i < n; i++) {
		if (i) sec += (tk[i] - tk[i - 1]) / 960.0 * (60.0 / bpm[i - 1]);
		uint8_t *e = p + i * 32;
		e[0] = 0x60;
		wr32(e + 4, ORIGIN + tk[i]);
		e[0x0c] = 0x7f; e[0x0f] = i ? 0x01 : 0x00;
		wr32(e + 0x10, (uint32_t)lround(bpm[i] * 10000));
		e[0x16] = 0x40; e[0x17] = 0x88;
		wr32(e + 0x18, 7200000u + (uint32_t)lround(sec * 2000));
	}
	memcpy(p + n * 32, TAIL, 16);
	Rec *g = &pd->r[0];
	if (tagis(g, "gnoS") && g->n > 0x3a6 + 4) {
		uint32_t old = rd32(g->p + 0x3a6), nv = (uint32_t)lround(bpm[0] * 10000);
		static const size_t offs[3] = { 0x92, 0xea, 0x3a6 };
		for (int i = 0; i < 3; i++) if (rd32(g->p + offs[i]) == old) wr32(g->p + offs[i], nv);
	}
	splice(q, HDR, q->n - HDR, p, n * 32 + 16);
	if (firstBpm) *firstBpm = bpm[0];
	free(p); free(tk); free(bpm);
	return 0;
}

// ---------------------------------------------------------------- removing tracks
//
// Matches what Logic changes when it deletes a track: the channel (ivnE), its arrange
// row (karT, later rows renumbered), its MneG record, its region and every insert on
// its strip go; the strip returns to its unused form; the arrange container's height
// becomes 0x3c x rows.

static void free_strip(Rec *r)
{
	if (r->n < 0xf9 || r->p[0xe8] != 0xff) return;
	uint8_t *a = r->p;
	a[0x3c] = a[0x3d] = a[0x3e] = 0;
	a[0x72] &= (uint8_t)~0x04; a[0x74] = 0; a[0x75] = 0x08; a[0x7a] = 0;
	a[0x94] = 0x00; a[0x95] = 0x10; a[0x9f] = 0x01;
	uint8_t mid[12 + 1 + 16] = {0};     // plug-in block -> 12 zero bytes, UUID cleared
	mid[12] = 0xff;
	splice(r, 0xb0, 0xf9 - 0xb0, mid, sizeof mid);
}

static void remove_tracks(PD *pd, Slot *gone, int ngone)
{
	Rec *arr = find_arrange(pd);
	for (int k = 0; k < ngone; k++) {
		Slot *s = &gone[k];
		uint32_t ch16 = s->chan >> 16, strip = rd32(s->strip->p + 0x0c) >> 16;
		for (size_t i = 0; i < pd->n; i++) {
			Rec *r = &pd->r[i];
			if (r->dead) continue;
			if (r->p == s->ivne->p) r->dead = 1;
			else if (tagis(r, "karT") && ridx(r) == 0x40000 && r->n >= HDR + 0x0c && rd32(r->p + HDR + 8) == ch16) r->dead = 1;
			else if (tagis(r, "MneG") && r->n >= HDR + 0x14 && rd32(r->p + HDR + 0x08) == 0x14 && rd32(r->p + HDR + 0x0c) == ch16) r->dead = 1;
			else if (tagis(r, "UCuA") && (rd32(r->p + 0x0c) >> 16) == strip) r->dead = 1;
			else if (ridx(r) == s->cluster && (tagis(r, "qeSM") || tagis(r, "qSvE") || tagis(r, "karT"))) r->dead = 1;
		}
		free_strip(s->strip);
	}
	if (arr) {
		size_t n = 0; uint8_t *p = malloc(arr->n);
		size_t o = HDR;
		while (o + 0x50 <= arr->n && arr->p[o] == 0x20) {
			uint32_t chan = rd32(arr->p + o + 0x10) << 16; int keep = 1;
			for (int k = 0; k < ngone; k++) if (gone[k].chan == chan) { keep = 0; break; }
			if (keep) { memcpy(p + n, arr->p + o, 0x50); n += 0x50; }
			o += 0x50;
		}
		memcpy(p + n, arr->p + o, arr->n - o); n += arr->n - o;
		splice(arr, HDR, arr->n - HDR, p, n);
		free(p);
	}
	int rows = 0;
	for (int row = 0; row < 1024; row++)
		for (size_t i = 0; i < pd->n; i++) {
			Rec *r = &pd->r[i];
			if (tagis(r, "karT") && ridx(r) == 0x40000 && rd16(r->p + 0x12) == row) {
				r->p[0x12] = (uint8_t)rows; r->p[0x13] = (uint8_t)(rows >> 8); rows++;
				break;
			}
		}
	// the arrange container is the qeSM @0x40000 whose height (10 bytes after its
	// name) is a nonzero multiple of 0x3c
	for (size_t i = 0; i < pd->n; i++) {
		Rec *r = &pd->r[i];
		if (!tagis(r, "qeSM") || ridx(r) != 0x40000 || r->n < 0x60) continue;
		size_t h = nameend(r, 0x34) + 0x0a;
		if (h + 4 > r->n) continue;
		uint32_t v = rd32(r->p + h);
		if (v && v % 0x3c == 0) wr32(r->p + h, (uint32_t)rows * 0x3c);
	}
}

// ---------------------------------------------------------------- Sampler instrument
//
// Sampler's state in its UCuA record:
//   +0x32   instrument file name ("Name.exs"), 60 bytes, zero-padded
//   +0xbb   flags (0x08; 0x18 when a second state copy follows)
//   +0xbc   u32 length of the state block, padded to 4
//   +0xd0   state block: u32 length, 02 00 01 00, u32 kind, "MELCPMAS1MAS",
//           62-byte file name, then
//             kind 0x61: parameters (instrument read from the .exs file)
//             kind 0:    2 zero bytes and the whole .exs (instrument stored in the project)
//   then padding and the rest of the record.

static void set_sampler(Rec *r, const char *name, const unsigned char *exs, size_t exsLen)
{
	char file[EXS_FIELD + 8]; snprintf(file, sizeof file, "%s.exs", name);
	uint8_t *p = r->p; size_t n = r->n;
	char cur[EXS_FIELD + 1] = {0};
	memcpy(cur, p + HDR + 0x0e, EXS_FIELD);
	size_t cl = strlen(cur);
	if (cl > 4 && !strcmp(cur + cl - 4, ".exs")) {
		char nw[EXS_FIELD] = {0};
		memcpy(nw, file, strlen(file) < EXS_FIELD - 1 ? strlen(file) : EXS_FIELD - 1);
		for (size_t o = HDR; o + EXS_FIELD <= n; o++) {
			if (memcmp(p + o, cur, cl + 1) != 0) continue;
			int clean = 1;
			for (size_t j = cl; j < EXS_FIELD; j++) if (p[o + j]) { clean = 0; break; }
			if (!clean) continue;
			memcpy(p + o, nw, EXS_FIELD);
			o += EXS_FIELD - 1;
		}
	}
	if (!exs || !exsLen || n < 0x128 || memcmp(p + 0xdc, "MELCPMAS1MAS", 12) != 0) return;
	uint32_t oldA = rd32(p + 0xbc);
	if (0xd0 + (size_t)oldA > n) return;
	size_t L = 0x58 + exsLen, A = (L + 3) & ~(size_t)3;
	uint8_t *blk = calloc(A, 1);
	wr32(blk, (uint32_t)L);
	blk[4] = 2; blk[6] = 1;
	memcpy(blk + 0x0c, "MELCPMAS1MAS", 12);
	memcpy(blk + 0x18, file, strlen(file) < 61 ? strlen(file) : 61);
	memcpy(blk + 0x58, exs, exsLen);
	p[0xbb] = (uint8_t)((p[0xbb] & ~0x10) | 0x08);
	wr32(p + 0xbc, (uint32_t)A);
	splice(r, 0xd0, oldA, blk, A);
	free(blk);
}

// ---------------------------------------------------------------- bundle

static int copy_tree(const char *src, const char *dst)
{
#ifdef __APPLE__
	return copyfile(src, dst, NULL, COPYFILE_ALL | COPYFILE_RECURSIVE) == 0 ? 0 : 1;
#else
	struct stat st;
	if (stat(src, &st)) return 1;
	if (S_ISDIR(st.st_mode)) {
		if (mkdir(dst, 0755) && errno != EEXIST) return 1;
		DIR *d = opendir(src); if (!d) return 1;
		struct dirent *de; int rc = 0;
		while ((de = readdir(d))) {
			if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
			char a[2048], b[2048];
			snprintf(a, sizeof a, "%s/%s", src, de->d_name); snprintf(b, sizeof b, "%s/%s", dst, de->d_name);
			rc |= copy_tree(a, b);
		}
		closedir(d); return rc;
	}
	FILE *in = fopen(src, "rb"), *out = in ? fopen(dst, "wb") : NULL;
	if (!in || !out) { if (in) fclose(in); return 1; }
	char buf[65536]; size_t k;
	while ((k = fread(buf, 1, sizeof buf, in))) fwrite(buf, 1, k, out);
	fclose(in); return fclose(out) ? 1 : 0;
#endif
}

#ifdef __APPLE__
static void update_metadata(const char *bundle, double bpm, int ntracks, const char *const *exsPaths, int nexs)
{
	char path[2048]; snprintf(path, sizeof path, "%s/Alternatives/000/MetaData.plist", bundle);
	CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, (CFIndex)strlen(path), false);
	CFReadStreamRef rs = CFReadStreamCreateWithFile(NULL, url);
	CFPropertyListRef pl = NULL;
	if (rs && CFReadStreamOpen(rs)) {
		pl = CFPropertyListCreateWithStream(NULL, rs, 0, kCFPropertyListMutableContainersAndLeaves, NULL, NULL);
		CFReadStreamClose(rs);
	}
	if (rs) CFRelease(rs);
	if (pl && CFGetTypeID(pl) == CFDictionaryGetTypeID()) {
		CFMutableDictionaryRef d = (CFMutableDictionaryRef)pl;
		CFNumberRef b = CFNumberCreate(NULL, kCFNumberDoubleType, &bpm);
		CFDictionarySetValue(d, CFSTR("BeatsPerMinute"), b); CFRelease(b);
		CFNumberRef t = CFNumberCreate(NULL, kCFNumberIntType, &ntracks);
		CFDictionarySetValue(d, CFSTR("NumberOfTracks"), t); CFRelease(t);
		CFMutableArrayRef a = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
		for (int i = 0; i < nexs; i++) {
			CFStringRef s = CFStringCreateWithCString(NULL, exsPaths[i], kCFStringEncodingUTF8);
			if (s) { CFArrayAppendValue(a, s); CFRelease(s); }
		}
		CFDictionarySetValue(d, CFSTR("SamplerInstrumentsFiles"), a); CFRelease(a);
		CFDataRef data = CFPropertyListCreateData(NULL, pl, kCFPropertyListBinaryFormat_v1_0, 0, NULL);
		if (data) {
			FILE *f = fopen(path, "wb");
			if (f) { fwrite(CFDataGetBytePtr(data), 1, (size_t)CFDataGetLength(data), f); fclose(f); }
			CFRelease(data);
		}
	}
	if (pl) CFRelease(pl);
	CFRelease(url);
}
#endif

// ---------------------------------------------------------------- public

static char gTemplate[2048];
void m2l_set_logic_template(const char *bundlePath)
{
	snprintf(gTemplate, sizeof gTemplate, "%s", bundlePath ? bundlePath : "");
}
const char *m2l_logic_template(void)
{
	struct stat st;
	char p[2100]; snprintf(p, sizeof p, "%s/Alternatives/000/ProjectData", gTemplate);
	return gTemplate[0] && !stat(p, &st) ? gTemplate : NULL;
}

int m2l_write_logicx(const char *templateBundle, const char *outBundle, M2LTrack *cond,
					 M2LTrack *tracks, const M2LTrackInst *inst, int ntracks,
					 int *tracksWritten, char *err, int errLen)
{
	struct stat st;
	if (!stat(outBundle, &st)) return seterr(err, errLen, "output project already exists");
	char tp[2048]; snprintf(tp, sizeof tp, "%s/Alternatives/000/ProjectData", templateBundle);
	PD pd = {0};
	if (pd_load(&pd, tp)) { pd_free(&pd); return seterr(err, errLen, "could not read the Logic template"); }

	Slot slots[512];
	int ns = build_slots(&pd, slots, 512, err, errLen);
	if (ns <= 0) { pd_free(&pd); return 1; }

	int use[512], nu = 0;
	for (int i = 0; i < ntracks && nu < 512; i++) if (tracks[i].used && tracks[i].notes > 0) use[nu++] = i;
	int dropped = nu > ns ? nu - ns : 0;
	if (nu > ns) nu = ns;

	for (int k = 0; k < nu; k++) {
		M2LTrack *t = &tracks[use[k]];
		Slot *s = &slots[k];
		LEvs v = {0};
		uint32_t end = track_events(t, &v);
		for (size_t i = 0; i < v.n; i++) if (v.e[i].kind) {
			uint32_t e2 = v.e[i].pos - ORIGIN + rd32(v.e[i].b + 0x1c);
			if (e2 > end) end = e2;
		}
		set_events(s->notes, &v);
		free(v.e);

		// region length in whole 4/4 bars; it sits 0x3c after the region name
		uint32_t len = (end + 3839) / 3840 * 3840; if (len < 3840) len = 3840;
		size_t lo = nameend(s->region, 0x34) + 0x3c;
		if (lo + 4 <= s->region->n) wr32(s->region->p + lo, len);
		setname(s->region, 0x34, t->name[0] ? t->name : "Track");
		setname(s->ivne, IVNE_NAME_LEN, t->name[0] ? t->name : "Track");

		const M2LTrackInst *ti = inst ? &inst[use[k]] : NULL;
		if (ti && ti->name) set_sampler(s->sampler, ti->name, ti->exs, ti->exsLen);
	}
	if (nu < ns) remove_tracks(&pd, slots + nu, ns - nu);

	double bpm0 = 120;
	set_tempo_map(&pd, cond, &bpm0);

	if (copy_tree(templateBundle, outBundle)) { pd_free(&pd); return seterr(err, errLen, "could not copy the Logic template"); }
	char op[2048]; snprintf(op, sizeof op, "%s/Alternatives/000/ProjectData", outBundle);
	int rc = pd_save(&pd, op);
	pd_free(&pd);
	if (rc) return seterr(err, errLen, "could not write the Logic project");
#ifdef __APPLE__
	const char **paths = calloc((size_t)ntracks + 1, sizeof(char *));
	int np = 0;
	for (int i = 0; i < ntracks && inst; i++) {
		if (!inst[i].path) continue;
		int dup = 0;
		for (int j = 0; j < np; j++) if (!strcmp(paths[j], inst[i].path)) dup = 1;
		if (!dup) paths[np++] = inst[i].path;
	}
	update_metadata(outBundle, bpm0, nu, paths, np);
	free(paths);
#endif
	if (tracksWritten) *tracksWritten = nu;
	if (dropped && err && errLen > 0) snprintf(err, (size_t)errLen, "%d tracks did not fit in the template", dropped);
	return 0;
}

int m2l_logicx_for_song(const char *outDir, const char *base, M2LTrack *cond, M2LTrack *tracks,
						const M2LTrackInst *inst, int ntracks,
						char *projectPath, size_t projectPathLen, char *note, int noteLen)
{
	if (projectPath && projectPathLen) projectPath[0] = 0;
	if (note && noteLen) note[0] = 0;
	const char *tpl = m2l_logic_template();
	if (!tpl) return 0;
	// never overwrite an existing project: "Song.logicx", "Song 2.logicx", ...
	char out[2048]; snprintf(out, sizeof out, "%s/%s.logicx", outDir, base);
	struct stat st;
	for (int k = 2; !stat(out, &st) && k < 1000; k++) snprintf(out, sizeof out, "%s/%s %d.logicx", outDir, base, k);
	int rc = m2l_write_logicx(tpl, out, cond, tracks, inst, ntracks, NULL, note, noteLen);
	if (!rc && projectPath) snprintf(projectPath, projectPathLen, "%s", out);
	return rc;
}
