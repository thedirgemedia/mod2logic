//
//  Writer.h - MIDI, SoundFont 2, WAV and readme writers shared by both converters.
//
#ifndef M2L_WRITER_H
#define M2L_WRITER_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define M2L_PPQ         480
#define M2L_BEND_RANGE  24

// ---- MIDI
typedef struct M2LEv { uint32_t tick; uint32_t seq; uint8_t prio; uint8_t len; uint8_t d[8]; } M2LEv;
typedef struct M2LTrack {
	M2LEv *e; size_t n, cap;
	int used, channel, notes;
	int ctl[128];     ///< last value sent per controller, -1 unknown
	int bend;         ///< last pitch bend sent, -1 unknown
	char name[64];
} M2LTrack;

/// prio orders events on the same tick: 0 = note-off/meta, 1 = controllers, 2 = note-on
void m2l_addev(M2LTrack *t, uint32_t tick, int prio, int len, const uint8_t *d);
void m2l_meta(M2LTrack *t, uint32_t tick, uint8_t type, const void *data, int len);
void m2l_tempo(M2LTrack *cond, uint32_t tick, double usPerQuarter);
/// First use of a track: assigns MIDI channel, program (+bank), RPN pitch-bend range.
void m2l_track_init(M2LTrack *t, int trackIndex, int program);
void m2l_cc(M2LTrack *t, uint32_t tick, int ctl, int val);           ///< dedupes per track
void m2l_bend(M2LTrack *t, uint32_t tick, int value14);              ///< dedupes per track
void m2l_note(M2LTrack *t, uint32_t tick, int on, int key, int vel);
/// Writes a Type-1 SMF: conductor track + every track with notes, in the order given.
int  m2l_write_midi(const char *path, M2LTrack *cond, const char *songName, M2LTrack *tracks, int ntracks);
void m2l_free_track(M2LTrack *t);

// ---- samples / SoundFont
typedef struct M2LSample {
	int16_t *pcm; uint32_t frames;
	uint32_t loopStart, loopEnd; int looped, pingpong;
	int sustainLoop;    ///< loop only while the key is held (SF2 mode 3)
	uint32_t rate;      ///< playback rate at root key
	int root;           ///< MIDI key that plays the sample at `rate` (0..127)
	int coarse;         ///< extra semitones when the ideal root was outside 0..127
	char name[64];
	uint32_t sf2Start;  ///< filled by the SF2 writer
} M2LSample;

typedef struct M2LZone { int lo, hi, sample, root, coarse; } M2LZone;

typedef struct M2LInst {
	char name[64];      ///< shown in Logic, e.g. "03 Bass"
	int program, bank;
	int releaseTC;      ///< release time in timecents
	M2LZone *zones; int nzones, capzones;
} M2LInst;

void m2l_inst_addzone(M2LInst *in, int lo, int hi, int sample, int root, int coarse);
int  m2l_write_sf2(const char *path, const char *bankName, const char *software, M2LInst *inst, int ninst, M2LSample *smp, int nsmp);
void m2l_write_wav(const char *path, const M2LSample *s);
int  m2l_release_tc(double seconds);

// ---- misc
void m2l_cleanname(const char *in, size_t inLen, char *out, size_t outLen, int forFile);
int  m2l_mkdirp(const char *p);
int  m2l_clampi(int v, int lo, int hi);
void m2l_write_readme(const char *dir, const char *songName, const char *base, const char *sourceFormat,
					  int tracks, int presets, int samples, int notes, double seconds, const char *extraNotes);

#ifdef __cplusplus
}
#endif
#endif
