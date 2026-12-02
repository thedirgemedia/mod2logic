//
//  Converter.h - convert a tracker song to a Logic project, MIDI file and SoundFont.
//
#ifndef M2L_CONVERTER_H
#define M2L_CONVERTER_H

#ifdef __cplusplus
extern "C" {
#endif

struct MADMusic;

typedef struct M2LReport {
	int tracks;                ///< tracks with notes
	int presets;               ///< instruments
	int samples;
	int notes;
	int instruments;           ///< Sampler instruments built
	double seconds;            ///< song length
	char outDir[1024];         ///< "<parent>/<song> (Logic)"
	char logicProject[1024];   ///< .logicx written; empty without a template
	char logicNote[256];       ///< warning from writing the .logicx
} M2LReport;

/// A song loaded by PlayerPRO. Writes into "<outParent>/<baseName> (Logic)/".
int M2LConvertMusic(struct MADMusic *music, const char *outParent, const char *baseName,
					M2LReport *report, char *err, int errLen);

#define M2L_NOT_RECOGNISED 100   ///< M2LConvertOpenMPT: not a format OpenMPT reads

/// Any format OpenMPT reads (MOD, XM, S3M, IT, MPTM, MO3, MED, ...).
int M2LConvertOpenMPT(const char *path, const char *outParent, const char *baseName,
					  M2LReport *report, char *err, int errLen);

/// Tries OpenMPT, then PlayerPRO. outParent NULL = the song's own folder.
int M2LConvertFile(const char *path, const char *outParent, M2LReport *report, char *err, int errLen);

#ifdef __cplusplus
}
#endif
#endif
