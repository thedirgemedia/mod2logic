//
//  Exs.h - Logic Pro Sampler instruments (.exs).
//
#ifndef M2L_EXS_H
#define M2L_EXS_H

#include "Writer.h"
#include <limits.h>

#ifdef __cplusplus
extern "C" {
#endif

/// Builds an instrument (one zone per key range of `in`) playing "<sample name>.wav"
/// files in `sampleFolder`. *out is malloc'd. Returns its size, 0 on error.
size_t m2l_build_exs(unsigned char **out, const char *name, const M2LInst *in, const M2LSample *smp,
					 const char *sampleFolder);

/// "<song> - <instrument>", trimmed to fit Logic's file name field.
void m2l_exs_song_name(const char *song, const char *inst, char *out, size_t outLen);

typedef struct M2LSongInst {
	char name[128];
	char path[PATH_MAX + 200];   ///< <outDir>/Sampler Instruments/<name>.exs
	unsigned char *exs;          ///< malloc'd
	size_t exsLen;
} M2LSongInst;

/// Builds the song's instruments for <outDir>/Samples (already written), saves copies in
/// <outDir>/Sampler Instruments and marks <outDir> as a Logic project folder.
/// out[] has ninst entries. Returns the number built.
int m2l_song_instruments(const char *song, const char *outDir, const M2LInst *inst, int ninst,
						 const M2LSample *smp, M2LSongInst *out);

#ifdef __cplusplus
}
#endif
#endif
