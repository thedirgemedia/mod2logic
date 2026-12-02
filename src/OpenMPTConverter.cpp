//
//  OpenMPTConverter.cpp - every format OpenMPT reads.
//
//  OpenMPT's engine is run one tick at a time without mixing, recording each channel:
//    - note starts: the sample position is set to a marker after each tick; the engine
//      only changes it when it starts a note (note, delay, retrigger, offset).
//    - pitch: the channel frequency each tick, as pitch bend against the sent key.
//    - volume: velocity, then CC11; panning CC10; key-off, note-off, cut.
//  One tempo event per row keeps every row's length (speed, tempo, swing, delays).
//  A first pass measures each sample's middle-C rate from the notes the engine plays.
//
#include "common/stdafx.h"
#include "mpt/io_read/filecursor_memory.hpp"
#include "common/FileReader.h"
#include "soundlib/Sndfile.h"

#include "Writer.h"
#include "LogicX.h"
#include "Exs.h"
#include "Converter.h"

#include <vector>
#include <map>
#include <memory>
#include <string>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

using namespace OpenMPT;

// Normally provided by libopenmpt, which is not linked.
namespace OpenMPT {
MPT_NOINLINE void AssertHandler(const mpt::source_location &, const char *, const char *) { }
}

namespace {

constexpr uint32 kMixRate = 48000;
constexpr int64 kMarker = (static_cast<int64>(0) << 32) | 0xA5A5A5A5u;   // int part 0, odd fraction
constexpr uint64 kMaxTicks = 4000000;

static void seterr(char *err, int len, const std::string &msg) { if (err && len > 0) snprintf(err, len, "%s", msg.c_str()); }

struct Voice {
	bool on = false;
	int track = -1;          // MIDI track (instrument + voice slot) of the held note
	int inst = -1;           // instrument / sample track number of the held note
	int slot = -1;
	int key = 0;
	int sample = 0;
	double refFreq = 0;      // frequency the sent key plays at (pitch-bend reference)
	double vol0 = 0;         // note volume at trigger (0..1)
	bool released = false;
	int lastPat = 0;         // last pattern note seen on this channel
};

struct Song {
	std::vector<std::byte> data;
	std::unique_ptr<CSoundFile> sf;
};

static bool loadSong(Song &s, const std::vector<std::byte> &bytes)
{
	s.data = bytes;
	s.sf = std::make_unique<CSoundFile>();
	FileReader file = ::mpt::IO::make_FileCursor<OpenMPT::mpt::PathString>(::mpt::as_span(s.data));
	if (!s.sf->Create(file, CSoundFile::loadCompleteModule))
		return false;
	MixerSettings ms = s.sf->m_MixerSettings;
	ms.gdwMixingFreq = kMixRate;
	ms.gnChannels = 2;
	s.sf->SetMixerSettings(ms);
	s.sf->InitPlayer(true);
	s.sf->Order.SetSequence(0);
	s.sf->SetRepeatCount(0);
	s.sf->m_bIsRendering = true;
	return true;
}

static double noteVolume(const ModChannel &chn)
{
	return (chn.nVolume / 256.0) * (chn.nGlobalVol / 64.0) * (chn.nInsVol / 64.0);
}

/// CC11: the channel's final volume this tick relative to the note's velocity.
static int expressionValue(const ModChannel &chn, double vol0)
{
	const double real = chn.nRealVolume / 16384.0;
	const double base = vol0 > 0 ? vol0 : 1.0;
	return m2l_clampi(static_cast<int>(std::lround(127.0 * std::min(1.0, real / base))), 0, 127);
}

static SAMPLEINDEX sampleIndexOf(const CSoundFile &sf, const ModSample *p)
{
	if (!p) return 0;
	const ModSample *base = &sf.GetSample(0);
	ptrdiff_t d = p - base;
	return (d > 0 && d <= sf.GetNumSamples()) ? static_cast<SAMPLEINDEX>(d) : 0;
}

static INSTRUMENTINDEX instrumentIndexOf(const CSoundFile &sf, const ModInstrument *p)
{
	if (!p) return 0;
	for (INSTRUMENTINDEX i = 1; i <= sf.GetNumInstruments(); i++)
		if (sf.Instruments[i] == p) return i;
	return 0;
}

/// One track per instrument, plus "NN Name (2)"... when its notes overlap, so each held
/// note has its own pitch bend and CC11.
struct TrackSet {
	struct Entry { int inst, slot; M2LTrack t; };
	std::vector<Entry> list;
	std::map<std::pair<int, int>, int> index;
	std::map<int, std::vector<bool>> busy;
	int get(int inst, int slot)
	{
		auto k = std::make_pair(inst, slot);
		auto it = index.find(k);
		if (it != index.end()) return it->second;
		list.push_back(Entry{ inst, slot, M2LTrack{} });
		M2LTrack &t = list.back().t;
		m2l_track_init(&t, inst + slot * 37, inst);   // spread slots over MIDI channels; program = instrument
		index[k] = static_cast<int>(list.size()) - 1;
		return index[k];
	}
	int claim(int inst, int preferSlot)
	{
		auto &b = busy[inst];
		int slot = -1;
		if (preferSlot >= 0 && preferSlot < static_cast<int>(b.size()) && !b[preferSlot]) slot = preferSlot;
		for (int i = 0; slot < 0 && i < static_cast<int>(b.size()); i++) if (!b[i]) slot = i;
		if (slot < 0) { slot = static_cast<int>(b.size()); b.push_back(false); }
		b[slot] = true;
		return slot;
	}
	void release(int inst, int slot) { auto &b = busy[inst]; if (slot >= 0 && slot < static_cast<int>(b.size())) b[slot] = false; }
};

struct Result {
	TrackSet tracks;
	M2LTrack cond{};
	int notes = 0;
	double seconds = 0;
	double firstTickSec = 0.02;
};

/// One pass over the song. calib (pass 1) collects implied middle-C rates per sample;
/// when out != nullptr (pass 2) MIDI events are written.
static void trace(CSoundFile &sf, bool instrumentMode, std::map<int, std::vector<double>> *calib,
				  const std::vector<double> *c5, Result *out)
{
	const CHANNELINDEX nch = sf.GetNumChannels();
	std::vector<Voice> v(nch);
	PlayState &ps = sf.m_PlayState;
	for (CHANNELINDEX c = 0; c < nch; c++) ps.Chn[c].position = SamplePosition(kMarker);

	ROWINDEX rpb = sf.m_nDefaultRowsPerBeat ? sf.m_nDefaultRowsPerBeat : 4;
	if (rpb > 32) rpb = 4;
	const uint32 rowTicks = std::max<uint32>(1, static_cast<uint32>(std::lround(double(M2L_PPQ) / rpb)));

	uint64 ticks = 0, totalSamples = 0, rowSamples = 0;
	uint32 rowStartTick = 0, ticksThisRow = 1;
	int rowCount = -1;
	double lastUs = -1;

	auto flushRow = [&]() {
		if (out && rowCount >= 0 && rowSamples > 0) {
			double rowSec = double(rowSamples) / kMixRate;
			double us = rowSec * (double(M2L_PPQ) / rowTicks) * 1e6;
			if (std::fabs(us - lastUs) > 0.5) { m2l_tempo(&out->cond, rowStartTick, us); lastUs = us; }
		}
	};

	while (ticks++ < kMaxTicks) {
		if (!sf.ReadNote()) break;
		const uint64 tickSamples = ps.m_nSamplesPerTick;
		if (ps.m_nTickCount == 0) {           // new row
			flushRow();
			rowCount++;
			rowStartTick = static_cast<uint32>(rowCount) * rowTicks;
			rowSamples = 0;
			ticksThisRow = std::max<uint32>(1, ps.TicksOnRow());
		}
		const uint32 midiTick = rowStartTick + static_cast<uint32>(uint64(ps.m_nTickCount) * rowTicks / ticksThisRow);
		if (ticks == 1 && out) out->firstTickSec = double(tickSamples) / kMixRate;

		for (CHANNELINDEX c = 0; c < nch; c++) {
			ModChannel &chn = ps.Chn[c];
			Voice &vc = v[c];
			bool trig = chn.position.GetRaw() != kMarker;
			const double freq = chn.increment.ToDouble() * kMixRate;
			SAMPLEINDEX smp = sampleIndexOf(sf, chn.pModSample);
			// ProTracker sample swap (instrument without a note) happens during mixing,
			// so apply it here: the new sample takes over at the same pitch.
			if (!trig && vc.on && !instrumentMode && chn.swapSampleIndex && chn.swapSampleIndex != vc.sample
				&& chn.swapSampleIndex <= sf.GetNumSamples() && sf.GetSample(chn.swapSampleIndex).HasSampleData()) {
				smp = chn.swapSampleIndex;
				trig = true;
			}
			auto endNote = [&](uint32_t tick) {
				if (out && vc.on) {
					m2l_note(&out->tracks.list[vc.track].t, tick, 0, vc.key, 0);
					out->tracks.release(vc.inst, vc.slot);
				}
				vc.on = false;
			};

			if (trig && smp) {
				// ---- new note
				const int prevSlot = vc.on ? vc.slot : -1, prevInst = vc.on ? vc.inst : -1;
				endNote(midiTick);
				int track = -1;
				if (instrumentMode) {
					INSTRUMENTINDEX ins = instrumentIndexOf(sf, chn.pModInstrument);
					if (ins) track = ins - 1;
				} else track = smp - 1;
				int patNote = chn.rowCommand.IsNote() ? chn.rowCommand.note : 0;
				if (!patNote) patNote = vc.lastPat ? vc.lastPat : chn.nNote;
				vc.lastPat = patNote;
				// Note after the note map, before per-sample transpose (that is in the measured rate).
				int mapped = patNote;
				if (instrumentMode && chn.pModInstrument && patNote >= NOTE_MIN && patNote < NOTE_MIN + 128) {
					int m = chn.pModInstrument->NoteMap[patNote - NOTE_MIN];
					if (m >= NOTE_MIN && m <= NOTE_MAX) mapped = m;
				}
				if (calib && freq > 0 && mapped >= NOTE_MIN && mapped <= NOTE_MAX)
					(*calib)[smp].push_back(freq / std::pow(2.0, (mapped - NOTE_MIDDLEC) / 12.0));
				if (out && track >= 0 && patNote >= NOTE_MIN && patNote < NOTE_MIN + 128) {
					const int slot = out->tracks.claim(track, prevInst == track ? prevSlot : 0);
					const int ti = out->tracks.get(track, slot);
					M2LTrack *t = &out->tracks.list[ti].t;
					vc.on = true; vc.track = ti; vc.inst = track; vc.slot = slot; vc.sample = smp; vc.released = false;
					vc.key = patNote - NOTE_MIN;
					const double f5 = (*c5)[smp];
					vc.refFreq = (mapped >= NOTE_MIN && mapped <= NOTE_MAX) ? f5 * std::pow(2.0, (mapped - NOTE_MIDDLEC) / 12.0) : freq;
					vc.vol0 = noteVolume(chn);
					int vel = m2l_clampi(static_cast<int>(std::lround(vc.vol0 * 127)), 1, 127);
					m2l_bend(t, midiTick, 8192);
					if (freq > 0 && vc.refFreq > 0) {
						double semis = 12.0 * std::log2(freq / vc.refFreq);
						if (std::fabs(semis) > 0.02) m2l_bend(t, midiTick, static_cast<int>(std::lround(8192 + semis / M2L_BEND_RANGE * 8192)));
					}
					m2l_cc(t, midiTick, 11, expressionValue(chn, vc.vol0));
					m2l_cc(t, midiTick, 10, static_cast<int>(std::lround(chn.nPan * 127.0 / 256.0)));
					m2l_note(t, midiTick, 1, vc.key, vel);
					out->notes++;
				}
			} else if (vc.on && out) {
				M2LTrack *t = &out->tracks.list[vc.track].t;
				const bool gone = !chn.pModSample || chn.nLength == 0 || (smp != vc.sample && chn.swapSampleIndex != vc.sample);
				const bool keyOff = chn.dwFlags[CHN_KEYOFF] || chn.dwFlags[CHN_NOTEFADE];
				// After key-off the note sounds through the release (CC11) and ends at silence.
				if (keyOff) vc.released = true;
				if (gone || (vc.released && chn.nRealVolume == 0)) {
					endNote(midiTick);
				} else {
					if (freq > 0 && vc.refFreq > 0) {
						double semis = 12.0 * std::log2(freq / vc.refFreq);
						m2l_bend(t, midiTick, static_cast<int>(std::lround(8192 + semis / M2L_BEND_RANGE * 8192)));
					}
					m2l_cc(t, midiTick, 11, expressionValue(chn, vc.vol0));
					m2l_cc(t, midiTick, 10, static_cast<int>(std::lround(chn.nPan * 127.0 / 256.0)));
				}
			}
			chn.position = SamplePosition(kMarker);
		}
		rowSamples += tickSamples;
		totalSamples += tickSamples;
	}
	flushRow();
	if (out) {
		uint32 endTick = static_cast<uint32>(rowCount + 1) * rowTicks;
		for (auto &vc : v) if (vc.on) { m2l_note(&out->tracks.list[vc.track].t, endTick, 0, vc.key, 0); vc.on = false; }
		out->seconds = double(totalSamples) / kMixRate;
	}
}

static std::string cleaned(const std::string &s, bool forFile)
{
	char buf[128];
	m2l_cleanname(s.c_str(), s.size(), buf, sizeof buf, forFile ? 1 : 0);
	return buf;
}

static void toPCM(const ModSample &s, M2LSample &o)
{
	const uint32 frames = static_cast<uint32>(s.nLength);
	const int chans = s.GetNumChannels();
	o.pcm = static_cast<int16_t *>(malloc(std::max<uint32>(frames, 1) * sizeof(int16_t)));
	o.frames = frames;
	for (uint32 i = 0; i < frames; i++) {
		int acc = 0;
		for (int c = 0; c < chans; c++) {
			size_t idx = size_t(i) * chans + c;
			acc += (s.GetElementarySampleSize() == 2) ? s.sample16()[idx] : int(s.sample8()[idx]) * 256;
		}
		o.pcm[i] = static_cast<int16_t>(acc / chans);
	}
	auto setLoop = [&](SmpLength a, SmpLength b, bool ping, bool sustain) {
		if (b > frames) b = frames;
		if (a < b && b - a >= 2) {
			o.looped = 1; o.loopStart = a; o.loopEnd = b; o.pingpong = ping ? 1 : 0; o.sustainLoop = sustain ? 1 : 0;
		}
	};
	if (s.uFlags[CHN_LOOP]) setLoop(s.nLoopStart, s.nLoopEnd, s.uFlags[CHN_PINGPONGLOOP], false);
	else if (s.uFlags[CHN_SUSTAINLOOP]) setLoop(s.nSustainStart, s.nSustainEnd, s.uFlags[CHN_PINGPONGSUSTAIN], true);
}

} // namespace

extern "C" int M2LConvertOpenMPT(const char *path, const char *outParent, const char *baseName,
								 M2LReport *rep, char *err, int errLen)
{
	try {
		// ---- read file
		std::vector<std::byte> bytes;
		{
			FILE *f = fopen(path, "rb");
			if (!f) { seterr(err, errLen, "Couldn't open the file"); return 20; }
			fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
			if (n <= 0 || n > 512L * 1024 * 1024) { fclose(f); seterr(err, errLen, "Empty or oversized file"); return 21; }
			bytes.resize(static_cast<size_t>(n));
			size_t got = fread(bytes.data(), 1, bytes.size(), f);
			fclose(f);
			if (got != bytes.size()) { seterr(err, errLen, "Couldn't read the file"); return 22; }
		}
		Song song;
		if (!loadSong(song, bytes)) return M2L_NOT_RECOGNISED;
		CSoundFile &sf = *song.sf;
		const bool instrumentMode = sf.GetNumInstruments() > 0;

		// ---- pass 1: calibrate each sample's middle-C rate from what the engine plays
		std::map<int, std::vector<double>> calib;
		trace(sf, instrumentMode, &calib, nullptr, nullptr);
		std::vector<double> c5(sf.GetNumSamples() + 1, 8363.0);
		for (SAMPLEINDEX s = 1; s <= sf.GetNumSamples(); s++) {
			auto it = calib.find(s);
			if (it != calib.end() && !it->second.empty()) {
				auto vals = it->second;
				std::nth_element(vals.begin(), vals.begin() + vals.size() / 2, vals.end());
				c5[s] = vals[vals.size() / 2];
			} else {
				c5[s] = sf.GetSample(s).GetSampleRate(sf.GetType());
				if (c5[s] <= 0) c5[s] = 8363.0;
			}
		}

		// ---- pass 2: MIDI
		Song song2;
		if (!loadSong(song2, bytes)) return M2L_NOT_RECOGNISED;
		CSoundFile &sf2 = *song2.sf;
		Result res;
		const size_t ntracks = instrumentMode ? sf2.GetNumInstruments() : sf2.GetNumSamples();
		std::vector<std::string> names(ntracks);
		{
			ROWINDEX rpb = sf2.m_nDefaultRowsPerBeat ? sf2.m_nDefaultRowsPerBeat : 4;
			ROWINDEX rpm = sf2.m_nDefaultRowsPerMeasure;
			uint8_t num = (rpb && rpm && rpm % rpb == 0 && rpm / rpb <= 32) ? static_cast<uint8_t>(rpm / rpb) : 4;
			uint8_t ts[4] = { num, 2, 24, 8 };
			m2l_meta(&res.cond, 0, 0x58, ts, 4);
		}
		trace(sf2, instrumentMode, nullptr, &c5, &res);
		for (size_t i = 0; i < ntracks; i++) {
			std::string nm = instrumentMode ? (sf2.Instruments[i + 1] ? sf2.Instruments[i + 1]->GetName() : std::string())
											: std::string(sf2.m_szNames[i + 1]);
			nm = cleaned(nm, false);
			char label[64];
			snprintf(label, sizeof label, "%02d %s", int(i + 1), nm.empty() ? (instrumentMode ? "Instrument" : "Sample") : nm.c_str());
			names[i] = label;
		}
		// order tracks by instrument, then voice; name companions "NN Name (2)"
		std::sort(res.tracks.list.begin(), res.tracks.list.end(), [](const TrackSet::Entry &a, const TrackSet::Entry &b) {
			return a.inst != b.inst ? a.inst < b.inst : a.slot < b.slot; });
		std::vector<M2LTrack> outTracks;
		for (auto &e : res.tracks.list) {
			if (e.slot == 0) snprintf(e.t.name, sizeof e.t.name, "%s", names[e.inst].c_str());
			else snprintf(e.t.name, sizeof e.t.name, "%.56s (%d)", names[e.inst].c_str(), e.slot + 1);
			outTracks.push_back(e.t);
		}

		// ---- output folder
		M2LReport r; memset(&r, 0, sizeof r);
		std::string base = cleaned(baseName, true);
		if (base.empty()) base = "Song";
		snprintf(r.outDir, sizeof r.outDir, "%s/%s (Logic)", outParent, base.c_str());
		std::string samplesDir = std::string(r.outDir) + "/Samples";
		if (m2l_mkdirp(r.outDir) || m2l_mkdirp(samplesDir.c_str())) { seterr(err, errLen, std::string("Couldn't create output folder: ") + r.outDir); return 2; }

		// ---- samples
		std::vector<M2LSample> smps;
		std::vector<int> smpOf(sf2.GetNumSamples() + 1, -1);
		int adlib = 0;
		for (SAMPLEINDEX s = 1; s <= sf2.GetNumSamples(); s++) {
			const ModSample &ms = sf2.GetSample(s);
			if (ms.uFlags[CHN_ADLIB]) { adlib++; continue; }
			if (!ms.HasSampleData() || ms.nLength == 0) continue;
			M2LSample o{};
			toPCM(ms, o);
			o.rate = static_cast<uint32_t>(m2l_clampi(static_cast<int>(std::lround(c5[s])), 400, 384000));
			o.root = 60; o.coarse = 0;
			std::string nm = cleaned(std::string(sf2.m_szNames[s]), true);
			if (nm.empty()) nm = cleaned(ms.filename, true);
			snprintf(o.name, sizeof o.name, "%03d %s", int(s), nm.empty() ? "sample" : nm.c_str());
			std::string wav = samplesDir + "/" + o.name + ".wav";
			m2l_write_wav(wav.c_str(), &o);
			smpOf[s] = static_cast<int>(smps.size());
			smps.push_back(o);
		}

		// ---- instruments (zones from the keyboard / note maps)
		const double tickSec = res.firstTickSec;
		std::vector<M2LInst> insts;
		if (instrumentMode) {
			for (INSTRUMENTINDEX i = 1; i <= sf2.GetNumInstruments(); i++) {
				const ModInstrument *ins = sf2.Instruments[i];
				if (!ins) continue;
				M2LInst o{};
				snprintf(o.name, sizeof o.name, "%s", names[i - 1].c_str());
				o.program = (i - 1) & 0x7F; o.bank = (i - 1) >> 7;
				o.releaseTC = m2l_release_tc(0.03);   // the release is in the MIDI
				(void)tickSec;
				int j = 0;
				while (j < 128) {
					SAMPLEINDEX s = ins->Keyboard[j];
					int m = ins->NoteMap[j];
					int tr = (m >= NOTE_MIN && m <= NOTE_MAX) ? (j + NOTE_MIN) - m : 0;
					int k = j;
					while (k + 1 < 128 && ins->Keyboard[k + 1] == s) {
						int m2 = ins->NoteMap[k + 1];
						int tr2 = (m2 >= NOTE_MIN && m2 <= NOTE_MAX) ? (k + 1 + NOTE_MIN) - m2 : 0;
						if (tr2 != tr) break;
						k++;
					}
					if (s > 0 && s <= sf2.GetNumSamples() && smpOf[s] >= 0) {
						int ideal = 60 + tr, root = m2l_clampi(ideal, 0, 127);
						m2l_inst_addzone(&o, j, k, smpOf[s], root, root - ideal);
					}
					j = k + 1;
				}
				if (o.nzones) insts.push_back(o);
			}
		} else {
			for (SAMPLEINDEX s = 1; s <= sf2.GetNumSamples(); s++) {
				if (smpOf[s] < 0) continue;
				M2LInst o{};
				snprintf(o.name, sizeof o.name, "%s", names[s - 1].c_str());
				o.program = (s - 1) & 0x7F; o.bank = (s - 1) >> 7;
				o.releaseTC = m2l_release_tc(0.02);
				m2l_inst_addzone(&o, 0, 127, smpOf[s], 60, 0);
				insts.push_back(o);
			}
		}

		// ---- write
		std::string title = cleaned(sf2.GetTitle(), false);
		if (title.empty()) title = base;
		std::string mid = std::string(r.outDir) + "/" + base + ".mid";
		std::string sfp = std::string(r.outDir) + "/" + base + ".sf2";
		int rc = m2l_write_midi(mid.c_str(), &res.cond, title.c_str(), outTracks.data(), static_cast<int>(outTracks.size()));
		int rc2 = (!insts.empty() && !smps.empty())
			? m2l_write_sf2(sfp.c_str(), title.c_str(), "Mod2Logic (OpenMPT)", insts.data(), static_cast<int>(insts.size()), smps.data(), static_cast<int>(smps.size()))
			: 0;
		if (!rc && !insts.empty() && !smps.empty()) {
			std::vector<M2LSongInst> si(insts.size());
			r.instruments = m2l_song_instruments(base.c_str(), r.outDir, insts.data(), static_cast<int>(insts.size()),
														  smps.data(), si.data());
			std::map<std::string, size_t> instOf;
			for (size_t k = 0; k < insts.size(); k++) instOf[insts[k].name] = k;
			std::vector<M2LTrackInst> ti(outTracks.size());
			for (size_t j = 0; j < res.tracks.list.size() && j < outTracks.size(); j++) {
				auto it = instOf.find(names[res.tracks.list[j].inst]);
				if (it == instOf.end() || !si[it->second].exsLen) continue;
				const M2LSongInst &x = si[it->second];
				ti[j] = M2LTrackInst{ x.name, x.path, x.exs, x.exsLen };
			}
			m2l_logicx_for_song(r.outDir, base.c_str(), &res.cond, outTracks.data(), ti.data(),
								static_cast<int>(outTracks.size()), r.logicProject, sizeof r.logicProject, r.logicNote, sizeof r.logicNote);
			for (auto &x : si) free(x.exs);
		}
		for (auto &t : outTracks) if (t.used && t.notes) r.tracks++;
		for (auto &t : outTracks) m2l_free_track(&t);
		m2l_free_track(&res.cond);
		r.presets = static_cast<int>(insts.size()); r.samples = static_cast<int>(smps.size());
		r.notes = res.notes; r.seconds = res.seconds;
		for (auto &s : smps) free(s.pcm);
		for (auto &i : insts) free(i.zones);
		if (rc) { seterr(err, errLen, "Couldn't write MIDI file: " + mid); return 4; }
		if (rc2) { seterr(err, errLen, "Couldn't write SoundFont: " + sfp); return 5; }

		std::string fmt;
		{ const char *dot = strrchr(path, '.'); fmt = dot ? dot + 1 : "tracker"; for (auto &ch : fmt) ch = static_cast<char>(toupper(static_cast<unsigned char>(ch))); }
		std::string notes =
			"Pitch effects are pitch bend (range 24); volume changes after a note starts\n"
			"are CC11, panning CC10. Not converted: filters, plug-ins, pitch/pan envelopes,\n"
			"and notes kept alive by New Note Actions. Overlapping notes of one instrument\n"
			"go on extra tracks named \"NN Name (2)\", \"(3)\"...";
		if (adlib) notes += "\n" + std::to_string(adlib) + " AdLib/OPL instrument(s) have no sample; their tracks need a synth.";
		if (smps.empty()) notes += "\nNo sampled instruments: no SoundFont or Logic project was written.";
		m2l_write_readme(r.outDir, title.c_str(), base.c_str(), fmt.c_str(), r.tracks, r.presets, r.samples, r.notes, r.seconds, notes.c_str());
		if (rep) *rep = r;
		return 0;
	} catch (const std::exception &e) {
		seterr(err, errLen, std::string("OpenMPT error: ") + e.what());
		return 30;
	} catch (...) {
		seterr(err, errLen, "OpenMPT error");
		return 30;
	}
}
