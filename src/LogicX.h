//
//  LogicX.h - write a Logic Pro project from a template saved by Logic.
//
#ifndef M2L_LOGICX_H
#define M2L_LOGICX_H

#include "Writer.h"

#ifdef __cplusplus
extern "C" {
#endif

/// Template project to fill in. NULL or a missing folder: no project is written.
void m2l_set_logic_template(const char *bundlePath);
const char *m2l_logic_template(void);

typedef struct M2LTrackInst {
	const char *name;              ///< instrument name without ".exs"; NULL keeps the template's
	const char *path;              ///< .exs path recorded in the project's metadata (optional)
	const unsigned char *exs;      ///< .exs data stored in the project (optional)
	size_t exsLen;
} M2LTrackInst;

/// One Logic track per track with notes: name, Sampler instrument inst[i], and the
/// notes, controllers and pitch bend in one region from bar 1. Unused template tracks
/// are removed; the tempo map comes from `cond`. Returns 0 on success, when `err`
/// may still hold a warning.
int m2l_write_logicx(const char *templateBundle, const char *outBundle, M2LTrack *cond,
					 M2LTrack *tracks, const M2LTrackInst *inst, int ntracks,
					 int *tracksWritten, char *err, int errLen);

/// Writes "<outDir>/<base>.logicx" ("<base> 2.logicx" ... if it exists) from the current
/// template. `projectPath` stays empty when no template is set.
int m2l_logicx_for_song(const char *outDir, const char *base, M2LTrack *cond, M2LTrack *tracks,
						const M2LTrackInst *inst, int ntracks,
						char *projectPath, size_t projectPathLen, char *note, int noteLen);

#ifdef __cplusplus
}
#endif
#endif
