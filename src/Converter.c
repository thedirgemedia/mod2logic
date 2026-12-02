//
//  Converter.c - PlayerPRO formats (MADK, MADH, MADI, MADF...) to MIDI, SoundFont and
//  a Logic project. The song is walked row by row following PlayerPRO's playback rules
//  (Effects.c, Interrupt.c). One track per instrument; volume after note-on is CC11,
//  pan CC10, slides and portamento pitch bend, vibrato CC1.
//

#include "RDriver.h"
#include "Converter.h"
#include "Writer.h"
#include "LogicX.h"
#include "Exs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include <sys/stat.h>
#include <errno.h>

#define ROW_TICKS    (M2L_PPQ / 4)
#define BEND_RANGE   M2L_BEND_RANGE
#define MAX_TRACKS   MAXINSTRU

static void seterr(char *err, int len, const char *msg, const char *detail)
{
	if (err && len > 0)
		snprintf(err, len, "%s%s%s", msg, detail ? ": " : "", detail ? detail : "");
}

// ---------------------------------------------------------------- pitch model (Interrupt.c)

static const int kMyTab[12] = {
	1712*16, 1616*16, 1524*16, 1440*16, 1356*16, 1280*16,
	1208*16, 1140*16, 1076*16, 1016*16, 960*16, 907*16
};
static int oldPeriod(int note, int c2spd, int linear)
{
	if (linear) return (10 * 12 - note) * 64;
	if (!c2spd) return 4242;
	if (note < 0) note = 0;
	uint32_t p = ((8363U * (uint32_t)kMyTab[note % 12]) >> (note / 12)) / (uint32_t)c2spd;
	return p ? (int)p : 7242;
}
/// semitones of `period` relative to `ref` (positive = higher pitch)
static double semis(int ref, int period, int linear)
{
	if (linear) return (ref - period) / 64.0;
	if (period <= 0 || ref <= 0) return 0;
	return 12.0 * log2((double)ref / (double)period);
}

// ---------------------------------------------------------------- song walk

typedef struct Chan {
	int ins;            // 1-based, 0 none
	int playing;        // note held
	int track;          // instrument track index of held note
	int key;            // MIDI key of held note
	int vol, vol0;      // current volume 0..64, volume at note start
	int pan;            // 0..64
	int refPeriod;      // period of the held key (pitch-bend reference)
	int period, pitchgoal, pitchrate, slide;
	int volumerate;
	int noteOld;        // last MAD note (for portamento target)
	int fineTune;       // c2spd of held sample
	int vibOn;
	uint8_t oldArg[32];
	int loopRow, loopCount;
} Chan;

typedef struct Ctx {
	MADMusic *m;
	M2LTrack tracks[MAX_TRACKS];
	M2LTrack cond;
	int owner[MAX_TRACKS];   // tracker channel that last started a note on each track
	int linear;
	int notes;
} Ctx;

#define clampi m2l_clampi
static void cc(Ctx *x, int trk, uint32_t tick, int ctl, int val) { m2l_cc(&x->tracks[trk], tick, ctl, val); }
static void sendBend(Ctx *x, Chan *c, int chanIdx, uint32_t tick)
{
	if (!c->playing || x->owner[c->track] != chanIdx) return;
	double s = semis(c->refPeriod, c->period, x->linear);
	int v = (int)lround(8192 + s / BEND_RANGE * 8192);
	m2l_bend(&x->tracks[c->track], tick, v);
}
static void sendExpr(Ctx *x, Chan *c, int chanIdx, uint32_t tick)
{
	if (!c->playing || x->owner[c->track] != chanIdx) return;
	int base = c->vol0 > 0 ? c->vol0 : 64;
	int v = clampi((c->vol * 127 + base / 2) / base, 0, 127);
	cc(x, c->track, tick, 11, v);
}
static void sendMod(Ctx *x, Chan *c, int chanIdx, uint32_t tick, int val)
{
	if (!c->playing || x->owner[c->track] != chanIdx) return;
	cc(x, c->track, tick, 1, val);
}

static void noteOff(Ctx *x, Chan *c, uint32_t tick)
{
	if (!c->playing) return;
	m2l_note(&x->tracks[c->track], tick, 0, c->key, 0);
	c->playing = 0;
}

static sData *sampleFor(MADMusic *m, int ins, int note, int *sampIdx)
{
	if (ins < 1 || ins > MAXINSTRU || note < 0 || note >= NUMBER_NOTES) return NULL;
	InstrData *in = &m->fid[ins - 1];
	int s = in->what[note];
	if (s >= in->numSamples) return NULL;
	if (sampIdx) *sampIdx = s;
	return m->sample[in->firstSample + s];
}

static void noteOn(Ctx *x, Chan *c, int chanIdx, int note, int volOverride, uint32_t tick)
{
	MADMusic *m = x->m;
	sData *s = sampleFor(m, c->ins, note, NULL);
	if (!s || s->size <= 0) return;
	int trk = c->ins - 1;
	M2LTrack *t = &x->tracks[trk];
	m2l_track_init(t, trk, trk);
	noteOff(x, c, tick);
	int key = note + 12;                       // MAD note 48 (C4 in PlayerPRO) -> MIDI 60
	if (key < 0 || key > 127) return;
	c->track = trk; c->key = key; c->playing = 1;
	c->fineTune = s->c2spd;
	c->vol = volOverride >= 0 ? volOverride : c->vol;
	c->vol = clampi(c->vol, 0, 64);
	c->vol0 = c->vol;
	c->refPeriod = c->period = oldPeriod(note + s->realNote, s->c2spd, x->linear);
	c->pitchgoal = c->period;
	c->noteOld = note;
	x->owner[trk] = chanIdx;

	int chanVol = m->header->chanVol[chanIdx % MAXTRACK];
	int vel = (c->vol * chanVol * 127 + 32 * 64) / (64 * 64);
	vel = clampi(vel, 1, 127);
	// bring the track's controllers to this note's state (only changes are written)
	sendBend(x, c, chanIdx, tick);
	sendExpr(x, c, chanIdx, tick);
	sendMod(x, c, chanIdx, tick, 0);
	cc(x, trk, tick, 10, (c->pan * 127 + 32) / 64);
	m2l_note(t, tick, 1, key, vel);
	x->notes++;
}

static void tempoEv(Ctx *x, uint32_t tick, double usPerQuarter) { m2l_tempo(&x->cond, tick, usPerQuarter); }

#define HI(x)  (((x) >> 4) & 0x0F)
#define LO(x)  ((x) & 0x0F)

static double walkSong(Ctx *x)
{
	MADMusic *m = x->m;
	MADSpec *h = m->header;
	int numChn = h->numChn, numPtr = h->numPointers;
	if (numChn <= 0 || numPtr <= 0) return 0;

	double vext = 8000;    // generalSpeed scaling, as MADAttachDriverToMusic
	if (h->generalSpeed == 252) vext = h->ESpeed;
	else { vext = h->generalSpeed; if (vext <= 160) vext *= 100; if (vext <= 160) vext = 8000; }
	if (vext <= 0) vext = 8000;

	int speed = h->speed > 0 ? h->speed : 6;
	int tempo = h->tempo > 0 ? h->tempo : 125;

	Chan *ch = calloc(numChn, sizeof(Chan));
	for (int i = 0; i < numChn; i++) {
		ch[i].pan = h->chanPan[i % MAXTRACK];
		if (ch[i].pan > MAX_PANNING) ch[i].pan = MAX_PANNING;
		ch[i].vol = 64; ch[i].noteOld = 0xFF; ch[i].loopRow = 0;
	}
	unsigned char *visited = calloc((size_t)numPtr * 1024, 1);

	uint32_t tick = 0;
	double seconds = 0, lastTempoUs = -1;
	int PL = 0, row = 0, loopJump = 0;
	long guard = 0;

	while (PL < numPtr && guard++ < 200000) {
		int pat = h->oPointers[PL];
		PatData *pd = (pat >= 0 && pat < MAXPATTERN) ? m->partition[pat] : NULL;
		if (!pd) { PL++; row = 0; continue; }
		int rows = pd->header.size;
		if (row >= rows) { PL++; row = 0; continue; }

		int vrow = row < 1024 ? row : 1023;
		unsigned char *v = &visited[(size_t)PL * 1024 + vrow];
		if (*v && !loopJump) break;            // song is looping back on itself: stop
		if (!*v) loopJump = 0;
		if (*v < 255) (*v)++;

		// ---- tick 0: global effects first (speed/tempo/flow)
		int nextPL = -1, nextRow = -1, patDelay = 0, loopTo = -1;
		for (int c = 0; c < numChn; c++) {
			Cmd *cmd = GetMADCommand(row, c, pd);
			if (!cmd) continue;
			int arg = cmd->arg;
			switch (cmd->cmd) {
				case MADEffectSpeed:
					if (arg < 32) { if (arg) speed = arg; }
					else tempo = arg;
					break;
				case MADEffectSkip:
					nextPL = PL + 1; nextRow = HI(arg) * 10 + LO(arg);
					break;
				case MADEffectFastSkip:
					if (arg <= PL) { nextPL = numPtr; } // backwards jump = song loops: end here
					else { nextPL = arg; nextRow = 0; }
					break;
				case MADEffectExtended:
					if (HI(arg) == 14) patDelay = LO(arg);
					if (HI(arg) == 6) {
						Chan *k = &ch[c];
						if (LO(arg) == 0) k->loopRow = row;
						else {
							if (k->loopCount == 0) k->loopCount = LO(arg);
							else k->loopCount--;
							if (k->loopCount > 0) loopTo = k->loopRow;
						}
					}
					break;
				default: break;
			}
		}

		double tickSec = 2.5 / tempo * 8000.0 / vext;
		double rowSec = tickSec * speed;
		double us = rowSec * 4 * 1e6;           // one row = one 16th note
		if (fabs(us - lastTempoUs) > 0.5) { tempoEv(x, tick, us); lastTempoUs = us; }

		int rowLen = ROW_TICKS * (1 + patDelay);
		// ---- per channel
		for (int c = 0; c < numChn; c++) {
			Chan *k = &ch[c];
			Cmd *cmd = GetMADCommand(row, c, pd);
			if (!cmd) continue;
			int note = cmd->note, eff = cmd->cmd, arg = cmd->arg, vc = cmd->vol;

			if (arg == 0) {
				switch (eff) {
					case MADEffectArpeggio: case MADEffectNothing: case MADEffectFastSkip:
					case MADEffectVolume: case MADEffectPanning: case MADEffectSkip:
					case MADEffectExtended: case MADEffectSpeed: break;
					default: if (eff < 32) arg = k->oldArg[eff]; break;
				}
			} else if (eff < 32) k->oldArg[eff] = arg;

			int delay = 0;
			if (eff == MADEffectExtended && HI(arg) == 13) delay = LO(arg);
			if (delay >= speed) delay = -1;          // delayed beyond the row: never plays
			uint32_t t0 = tick + (delay > 0 ? (uint32_t)(delay * ROW_TICKS / speed) : 0);

			int isPorta = (eff == MADEffectPortamento || eff == MADEffectPortaSlide);
			int volSet = -1;
			if (cmd->ins) {
				k->ins = cmd->ins;
				sData *s = sampleFor(m, k->ins, (note < NUMBER_NOTES) ? note : (k->noteOld < NUMBER_NOTES ? k->noteOld : 48), NULL);
				if (s) volSet = s->vol > 64 ? 64 : s->vol;
			}
			if (vc >= 0x10 && vc <= 0x50) volSet = vc - 0x10;
			if (eff == MADEffectVolume) volSet = clampi(arg, 0, 64);
			if (eff == MADEffectPanning) k->pan = clampi(arg * MAX_PANNING / 0xFF, 0, MAX_PANNING);
			if (eff == MADEffectExtended && HI(arg) == 8) {
				int p = LO(arg); p = (p <= 8) ? p << 4 : p * 17;
				k->pan = clampi(p * MAX_PANNING / 0xFF, 0, MAX_PANNING);
			}

			if (delay >= 0) {
				if (note == 0xFE) {
					noteOff(x, k, t0);
				} else if (note < NUMBER_NOTES && isPorta && k->playing) {
					sData *s = sampleFor(m, k->ins, note, NULL);
					k->pitchgoal = oldPeriod(note + (s ? s->realNote : 0), k->fineTune, x->linear);
					k->noteOld = note;
				} else if (note < NUMBER_NOTES) {
					if (volSet < 0) volSet = k->vol;
					noteOn(x, k, c, note, volSet, t0);
					volSet = -1;
				}
			}
			if (volSet >= 0) { k->vol = volSet; sendExpr(x, k, c, t0); }

			// effect setup (SetUpEffect)
			switch (eff) {
				case MADEffectUpslide: case MADEffectDownslide: if (arg) k->slide = arg; break;
				case MADEffectPortamento: k->pitchrate = arg; break;
				case MADEffectSlideVolume: case MADEffectPortaSlide: case MADEffectVibratoSlide:
					k->volumerate = HI(arg) ? HI(arg) : -LO(arg); break;
				case MADEffectExtended:
					switch (HI(arg)) {
						case 1: k->period -= LO(arg) * 4; sendBend(x, k, c, t0); break;
						case 2: k->period += LO(arg) * 4; sendBend(x, k, c, t0); break;
						case 10: k->vol = clampi(k->vol + LO(arg), 0, 64); sendExpr(x, k, c, t0); break;
						case 11: k->vol = clampi(k->vol - LO(arg), 0, 64); sendExpr(x, k, c, t0); break;
					}
					break;
				default: break;
			}
			int vib = (eff == MADEffectVibrato || eff == MADEffectVibratoSlide);
			if (vib && k->playing) {
				int depth = LO(arg) ? LO(arg) : 4;
				sendMod(x, k, c, t0, clampi(depth * 8 + 7, 0, 127));
				k->vibOn = 1;
			} else if (k->vibOn && !vib) {
				sendMod(x, k, c, tick, 0);
				k->vibOn = 0;
			}

			// ticks 1..speed-1 (DoEffect / DoVolCmd)
			int ticksInRow = speed * (1 + patDelay);
			for (int tk = 1; tk < ticksInRow; tk++) {
				uint32_t tt = tick + (uint32_t)((long)tk * rowLen / ticksInRow);
				int changedP = 0, changedV = 0;
				switch (eff) {
					case MADEffectDownslide: k->period -= k->slide * 4; changedP = 1; break;
					case MADEffectUpslide:   k->period += k->slide * 4; changedP = 1; break;
					case MADEffectPortamento: case MADEffectPortaSlide:
						if (k->period < k->pitchgoal) { k->period += k->pitchrate * 4; if (k->period > k->pitchgoal) k->period = k->pitchgoal; changedP = 1; }
						else if (k->period > k->pitchgoal) { k->period -= k->pitchrate * 4; if (k->period < k->pitchgoal) k->period = k->pitchgoal; changedP = 1; }
						break;
					case MADEffectExtended:
						if (HI(arg) == 12 && tk == LO(arg)) noteOff(x, k, tt);   // note cut
						break;
					default: break;
				}
				if (eff == MADEffectSlideVolume || eff == MADEffectPortaSlide || eff == MADEffectVibratoSlide) {
					k->vol = clampi(k->vol + k->volumerate, 0, 64); changedV = 1;
				}
				switch (vc >> 4) {
					case 0x6: k->vol = clampi(k->vol - (vc & 15), 0, 64); changedV = 1; break;
					case 0x7: k->vol = clampi(k->vol + (vc & 15), 0, 64); changedV = 1; break;
					case 0xD: k->pan = clampi(k->pan - (vc & 15) / 4, 0, MAX_PANNING); break;
					case 0xE: k->pan = clampi(k->pan + (vc & 15) / 4, 0, MAX_PANNING); break;
				}
				if (changedP) sendBend(x, k, c, tt);
				if (changedV) sendExpr(x, k, c, tt);
			}
			if (eff == MADEffectExtended && HI(arg) == 12 && LO(arg) == 0) noteOff(x, k, tick);
		}

		tick += rowLen;
		seconds += rowSec * (1 + patDelay);

		if (loopTo >= 0) { row = loopTo; loopJump = 1; continue; }
		if (nextPL >= 0) { PL = nextPL; row = nextRow >= 0 ? nextRow : 0; continue; }
		row++;
	}

	for (int c = 0; c < numChn; c++) noteOff(x, &ch[c], tick);
	free(ch); free(visited);
	return seconds;
}

// ---------------------------------------------------------------- samples

static int toPCM(const sData *s, M2LSample *o)
{
	int bytesPer = (s->amp == 16) ? 2 : 1;
	int chans = s->stereo ? 2 : 1;
	uint32_t frames = (uint32_t)(s->size / (bytesPer * chans));
	if (!frames || !s->data) return -1;
	o->pcm = malloc(frames * sizeof(int16_t));
	for (uint32_t i = 0; i < frames; i++) {
		int acc = 0;
		for (int c = 0; c < chans; c++) {
			size_t idx = (size_t)i * chans + c;
			if (bytesPer == 2) { int16_t v; memcpy(&v, s->data + idx * 2, 2); acc += v; }
			else acc += ((int)(signed char)s->data[idx]) * 256;
		}
		o->pcm[i] = (int16_t)(acc / chans);
	}
	o->frames = frames;
	uint32_t div = (uint32_t)(bytesPer * chans);
	if (s->loopSize > 2) {
		o->looped = 1;
		o->pingpong = (s->loopType == MADLoopTypePingPong);
		o->loopStart = (uint32_t)s->loopBeg / div;
		o->loopEnd = ((uint32_t)s->loopBeg + (uint32_t)s->loopSize) / div;
		if (o->loopEnd > frames) o->loopEnd = frames;
		if (o->loopStart >= o->loopEnd) o->looped = 0;
	}
	return 0;
}

static double extScale(MADSpec *h, int pitch)
{
	double v;
	if (h->generalSpeed == 252) v = pitch ? h->EPitch : h->ESpeed;
	else { v = pitch ? h->generalPitch : h->generalSpeed; if (v <= 160) v *= 100; if (v <= 160) v = 8000; }
	return v > 0 ? v : 8000;
}

// ---------------------------------------------------------------- main entry

int M2LConvertMusic(MADMusic *m, const char *outParent, const char *baseName, M2LReport *rep, char *err, int errLen)
{
	if (!m || !m->header || !m->fid || !m->sample) { seterr(err, errLen, "No song loaded", NULL); return 1; }
	M2LReport r; memset(&r, 0, sizeof r);
	char base[200]; m2l_cleanname(baseName, strlen(baseName), base, sizeof base, 1);
	if (!base[0]) strcpy(base, "Song");
	snprintf(r.outDir, sizeof r.outDir, "%s/%s (Logic)", outParent, base);
	char samplesDir[1200]; snprintf(samplesDir, sizeof samplesDir, "%s/Samples", r.outDir);
	if (m2l_mkdirp(r.outDir) || m2l_mkdirp(samplesDir)) { seterr(err, errLen, "Couldn't create output folder", r.outDir); return 2; }

	MADSpec *h = m->header;
	double fext = extScale(h, 1), vext = extScale(h, 0);

	// ---- samples
	M2LSample *smps = calloc((size_t)MAXINSTRU * MAXSAMPLE, sizeof(M2LSample));
	int *smpIns = calloc((size_t)MAXINSTRU * MAXSAMPLE, sizeof(int));
	int *smpIdx = calloc((size_t)MAXINSTRU * MAXSAMPLE, sizeof(int));
	int nsmp = 0;
	for (int ins = 0; ins < MAXINSTRU; ins++) {
		InstrData *in = &m->fid[ins];
		for (int j = 0; j < in->numSamples && j < MAXSAMPLE; j++) {
			sData *s = m->sample[in->firstSample + j];
			if (!s || s->size <= 0 || !s->data) continue;
			M2LSample *o = &smps[nsmp];
			if (toPCM(s, o)) continue;
			smpIns[nsmp] = ins; smpIdx[nsmp] = j;
			double rate = (s->c2spd ? s->c2spd : 8363) * fext / 8000.0;
			o->rate = (uint32_t)clampi((int)lround(rate), 400, 192000);
			int ideal = 60 - s->realNote;          // key that plays the sample at its own rate
			o->root = clampi(ideal, 0, 127);
			o->coarse = o->root - ideal;
			char in1[40], sn[40];
			m2l_cleanname(in->name, 32, in1, sizeof in1, 1);
			m2l_cleanname(s->name, 32, sn, sizeof sn, 1);
			snprintf(o->name, sizeof o->name, "%02d-%d %s", ins + 1, j + 1, sn[0] ? sn : (in1[0] ? in1 : "sample"));
			char wav[1500];
			snprintf(wav, sizeof wav, "%s/%02d-%d %s.wav", samplesDir, ins + 1, j + 1, sn[0] ? sn : (in1[0] ? in1 : "sample"));
			m2l_write_wav(wav, o);
			nsmp++;
		}
	}
	if (!nsmp) { free(smps); free(smpIns); free(smpIdx); seterr(err, errLen, "The song has no samples (FM/AdLib or synth instruments only)", NULL); return 3; }

	// ---- instruments (zones = contiguous key runs of the note->sample map)
	double tickSec = 2.5 / (h->tempo > 0 ? h->tempo : 125) * 8000.0 / vext;
	M2LInst *insts = calloc(MAXINSTRU, sizeof(M2LInst));
	int ninst = 0;
	for (int ins = 0; ins < MAXINSTRU; ins++) {
		InstrData *in = &m->fid[ins];
		int any = 0;
		for (int i = 0; i < nsmp; i++) if (smpIns[i] == ins) { any = 1; break; }
		if (!any) continue;
		M2LInst *o = &insts[ninst++];
		char nm[40]; m2l_cleanname(in->name, 32, nm, sizeof nm, 0);
		snprintf(o->name, sizeof o->name, "%02d %s", ins + 1, nm[0] ? nm : "Instrument");
		o->program = ins & 0x7F; o->bank = ins >> 7;
		if ((in->volType & EFTypeOn) && in->volFade > 0) {
			double secs = (32767.0 / in->volFade) * tickSec;
			o->releaseTC = secs > 0.001 ? m2l_release_tc(secs) : -12000;
		} else o->releaseTC = m2l_release_tc(0.02);
		int key = 0;
		while (key < NUMBER_NOTES) {
			int sidx = in->what[key], run = key;
			while (run + 1 < NUMBER_NOTES && in->what[run + 1] == sidx) run++;
			int g = -1;
			for (int i = 0; i < nsmp; i++) if (smpIns[i] == ins && smpIdx[i] == sidx) { g = i; break; }
			if (g >= 0) {
				int lo = key == 0 ? 0 : key + 12, hi = run == NUMBER_NOTES - 1 ? 127 : run + 12;
				m2l_inst_addzone(o, lo, hi, g, smps[g].root, smps[g].coarse);
			}
			key = run + 1;
		}
	}

	// ---- MIDI
	Ctx *x = calloc(1, sizeof(Ctx));
	x->m = m; x->linear = h->XMLinear ? 1 : 0;
	for (int i = 0; i < MAX_TRACKS; i++) x->owner[i] = -1;
	{ uint8_t ts[4] = { 4, 2, 24, 8 }; m2l_meta(&x->cond, 0, 0x58, ts, 4); }
	r.seconds = walkSong(x);
	r.notes = x->notes;
	for (int i = 0; i < MAX_TRACKS; i++) {
		char nm[40]; m2l_cleanname(m->fid[i].name, 32, nm, sizeof nm, 0);
		snprintf(x->tracks[i].name, sizeof x->tracks[i].name, "%02d %s", i + 1, nm[0] ? nm : "Instrument");
		if (x->tracks[i].used && x->tracks[i].notes) r.tracks++;
	}
	char songName[64]; m2l_cleanname(h->name, 32, songName, sizeof songName, 0);
	const char *title = songName[0] ? songName : base;
	char midPath[1300], sf2Path[1300];
	snprintf(midPath, sizeof midPath, "%s/%s.mid", r.outDir, base);
	snprintf(sf2Path, sizeof sf2Path, "%s/%s.sf2", r.outDir, base);
	int rc = m2l_write_midi(midPath, &x->cond, title, x->tracks, MAX_TRACKS) ? 4 : 0;
	if (!rc) rc = m2l_write_sf2(sf2Path, title, "Mod2Logic (PlayerPRO)", insts, ninst, smps, nsmp) ? 5 : 0;
	if (!rc && ninst && nsmp) {
		// track i plays instrument i
		M2LSongInst *si = calloc((size_t)ninst, sizeof(M2LSongInst));
		r.instruments = m2l_song_instruments(base, r.outDir, insts, ninst, smps, si);
		M2LTrackInst *ti = calloc(MAX_TRACKS, sizeof(M2LTrackInst));
		for (int k = 0; k < ninst; k++) {
			int ins = insts[k].bank * 128 + insts[k].program;
			if (ins < 0 || ins >= MAX_TRACKS || !si[k].exsLen) continue;
			ti[ins].name = si[k].name; ti[ins].path = si[k].path;
			ti[ins].exs = si[k].exs; ti[ins].exsLen = si[k].exsLen;
		}
		m2l_logicx_for_song(r.outDir, base, &x->cond, x->tracks, ti, MAX_TRACKS,
							r.logicProject, sizeof r.logicProject, r.logicNote, sizeof r.logicNote);
		for (int k = 0; k < ninst; k++) free(si[k].exs);
		free(si); free(ti);
	}
	for (int i = 0; i < MAX_TRACKS; i++) m2l_free_track(&x->tracks[i]);
	m2l_free_track(&x->cond);
	free(x);
	r.presets = ninst; r.samples = nsmp;
	for (int i = 0; i < nsmp; i++) free(smps[i].pcm);
	for (int i = 0; i < ninst; i++) free(insts[i].zones);
	free(smps); free(smpIns); free(smpIdx); free(insts);
	if (rc == 4) { seterr(err, errLen, "Couldn't write MIDI file", midPath); return 4; }
	if (rc == 5) { seterr(err, errLen, "Couldn't write SoundFont", sf2Path); return 5; }

	m2l_write_readme(r.outDir, title, base, "PlayerPRO",
		r.tracks, r.presets, r.samples, r.notes, r.seconds,
		"Not converted: arpeggio, sample offset, retrigger, envelopes other than\n"
		"fade-out. Ping-pong loops play forwards; vibrato is the mod wheel (CC1).\n"
		"When two channels play one instrument at once, pitch bend and volume follow\n"
		"the most recent note.");
	if (rep) *rep = r;
	return 0;
}
