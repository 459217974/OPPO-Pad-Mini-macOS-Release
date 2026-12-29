// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// Copyright (c) 2026, UniXNU-iceland contributors. All rights reserved.
//
// iceland audio (AUD2, 30 Nov 2026): the pure parts of IcelandAudio's stream ownership (A-1a) and of its volume control
// (A-1b, icesnd_volctl=1), kept apart from the IOKit code so the host test (build/runs/aud2/hosttest/t-audvol.cpp)
// builds this very file. The including file provides uint8_t .. uint64_t / int16_t .. int64_t.
//
// Provenance: UniXNU/UniXNU-sheng PR #162 (DinnerABC, head 39e883d294facf473695b498564985f9404bc62c, BSD-2-Clause-Patent,
// hardware-verified on 26C5035r there):
//   package/ShengAudioClient.h        each connection owns at most one reference per direction; the first reference's
//                                     start reaches the engine, only the last one's stop (or close) stops it; a stop from
//                                     a connection that owns none changes nothing
//   hal/ShengAudioVolume.h            the 16 macOS coarse steps -51.0 .. 0 dB (+2.5 / +3.0 / +3.5 / +4.0 dB groups), the
//                                     fine range -72 .. -51 dB below step 1, exact mute at zero; sheng_audio_hash and the
//                                     TPDF 16-bit quantizer
//   hal/ShengAudioPlugIn.c            DoIOOperation: the gain ramps linearly to a new value over 480 frames; the dither
//                                     seed is a per-frame hash (no shared PRNG state), left = hash(t), right = that ^ 0x9e3779b9;
//                                     silence stays exact zero
// Written here in integer form (sheng's runs in a user-space HAL plug-in in float; this runs in the kernel engine): the
// steps in eighths of a dB (every quarter step is a whole number of eighths), the gain in Q24 (sheng's volume_gain_q24),
// the dither as +-1 LSB TPDF in Q24 units, rounding half away from zero as sheng_audio_quantize. Our ring is already 16
// bit (the HAL converts), so at unity gain with no ramp the samples pass untouched (sheng dithers there: its source is
// float). The same engine-counting rule as Apple's IOAudioFamily (IOAudioEngine.cpp :1331-1361, APSL: the fact only: the
// engine stops when its last active user client stops).
#ifndef ICELAND_AUDIO_VOLUME_H
#define ICELAND_AUDIO_VOLUME_H

namespace iceaud {

// ---- A-1a: stream ownership ------------------------------------------------------------------------------------------------
struct Owners {
	uint32_t users;         // owners holding a reference (each StartIO'd connection once, kernel tests too)
};
// start: take `mine` (a no-op if held); the first owner's start runs doStart() (0 = started). stop: give `mine` back; only the
// last owner's runs doStop(). Returns 0 done, -1 refused (the start failed, or the count is full), 1 a stop that left the
// engine to the other owners, 2 a stop from an owner that held nothing (nothing changes).
template <class Start, class Stop>
inline int
own(Owners &o, bool &mine, bool start, Start doStart, Stop doStop)
{
	if (start) {
		if (mine) {
			return 0;
		}
		if (o.users == 0xffffffffu || (o.users == 0 && doStart() != 0)) {
			return -1;
		}
		o.users++;
		mine = true;
		return 0;
	}
	if (!mine) {
		return 2;
	}
	mine = false;
	if (o.users > 1) {
		o.users--;
		return 1;
	}
	o.users = 0;
	doStop();
	return 0;
}

// ---- A-1b: the volume curve -----------------------------------------------------------------------------------------------
enum : uint32_t {
	kVolRawMax = 64,                // the control's raw range 0..64: four raw steps per macOS key step (1/16 of the slider)
	kUnityQ24 = 1u << 24,
	kSlewFrames = 480,              // 10 ms at 48 kHz
};
// sheng #162's 17 step values, in eighths of a dB: -72 (step 0, the fine range's floor), -51, -48.5, -46, -43.5, -40.5,
// -37.5, -34.5, -31, -27.5, -24, -20, -16, -12, -8, -4, 0.
static const int16_t kStepDb8[17] = {
	-576, -408, -388, -368, -348, -324, -300, -276, -248, -220, -192, -160, -128, -96, -64, -32, 0,
};
// raw 0..64 to dB in eighths, linear between the steps (exact: every step's span is a multiple of four eighths)
inline int32_t
rawDb8(uint32_t raw)
{
	if (raw >= kVolRawMax) {
		return 0;
	}
	const uint32_t s = raw >> 2, q = raw & 3;
	return kStepDb8[s] + (kStepDb8[s + 1] - kStepDb8[s]) * int32_t(q) / 4;
}
// the gain of raw (Q24): 0 when muted or at raw 0 (exact mute), else 2^24 x 10^(dB / 20), by eighth-dB steps of
// 10^(-1/160) in Q31 on a Q32 accumulator (576 steps at most; the sound service's 21v way, hakios_iceland_adsp.c)
inline uint32_t
gainQ24(uint32_t raw, bool mute)
{
	if (mute || raw == 0) {
		return 0;
	}
	uint64_t g = 1ull << 32;
	for (int32_t k = rawDb8(raw); k < 0; k++) {
		g = (g * 2116800189ull + (1ull << 30)) >> 31;   // round(2^31 x 10^(-1/160))
	}
	return uint32_t((g + 128) >> 8);
}
inline uint32_t
hash(uint32_t x)        // sheng_audio_hash
{
	x ^= x >> 16;
	x *= 0x7feb352du;
	x ^= x >> 15;
	x *= 0x846ca68bu;
	return x ^ (x >> 16);
}
// one sample at gain g (Q24) with TPDF dither from seed (sheng_audio_quantize's form; silence and mute stay exact zero)
inline int16_t
scale(int32_t in, uint32_t g, uint32_t seed)
{
	if (in == 0 || g == 0) {
		return 0;
	}
	int64_t v = int64_t(in) * int64_t(g) + (int64_t(hash(seed) & 0xffff) - int64_t(hash(seed ^ 0xa3c59ac3u) & 0xffff)) * 256;
	v = v >= 0 ? (v + (1 << 23)) >> 24 : -((-v + (1 << 23)) >> 24);
	return int16_t(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
}
struct Slew {
	uint32_t cur, target;   // Q24: the gain now, the one it moves to
	int32_t step;           // per frame while moving
	uint32_t left;          // frames still to move (0: steady)
};
inline void
slewReset(Slew &s, uint32_t g)
{
	s.cur = s.target = g;
	s.step = 0;
	s.left = 0;
}
// one stereo period in place at the gain `want`, reached over kSlewFrames frames from wherever the gain was; t = the
// engine's frame count at frame 0 (the dither seed). Unity and steady: nothing is touched.
inline void
apply(int16_t *f, uint32_t frames, Slew &s, uint32_t want, uint64_t t)
{
	if (want != s.target) {
		s.target = want;
		s.left = kSlewFrames;
		s.step = int32_t((int64_t(want) - int64_t(s.cur)) / int64_t(kSlewFrames));
	}
	if (s.left == 0 && s.cur == kUnityQ24) {
		return;
	}
	for (uint32_t i = 0; i < frames; i++, t++) {
		if (s.left != 0) {
			s.cur = --s.left == 0 ? s.target : uint32_t(int64_t(s.cur) + s.step);
		}
		const uint32_t seed = hash(uint32_t(t) ^ uint32_t(t >> 32));
		f[2 * i] = scale(f[2 * i], s.cur, seed);
		f[2 * i + 1] = scale(f[2 * i + 1], s.cur, seed ^ 0x9e3779b9u);
	}
}

// ---- A-1c: lock-free SPSC microphone PCM ring with per-session freshness & overflow accounting ---------------------------
// Zero-initializable (stays in BSS in kernel builds). The single producer (the capture read callback) calls pushSince();
// the single consumer calls beginSession() before starting the IO thread, then dropPreSession() and pop() on each IO
// period.
//
// The capture keeps running while no HAL client reads, and push() never overwrites: once the ring is full it drops the
// newest samples, so a ring left alone holds the Cap samples captured right after the previous session stopped. A new
// session therefore keeps nothing that is in the ring when it starts: beginSession() discards it all, and pushSince()
// drops what the reads up to the first one that reaches the start captured before it, judged by each read's host
// timestamp.
template <uint32_t Cap>
struct MicRing {
	static_assert((Cap & (Cap - 1u)) == 0u && Cap > 0u, "MicRing capacity must be power-of-2");
	int16_t buf[Cap];
	uint32_t wr;
	uint32_t rd;
	uint64_t pushed;
	uint64_t popped;
	uint64_t dropped;
	uint64_t flushed;
	uint64_t nonZero;
	uint32_t peak;
	uint64_t sessionStart;   // host time the current session started (beginSession)
	uint32_t freshFrom;      // write position where a push racing beginSession() reached the session's own samples
	uint32_t freshPending;   // freshFrom is set and dropPreSession() has not applied it yet
	uint64_t openedStart;    // producer only: the session start whose samples it has begun to push

	uint32_t push(const int16_t *samples, uint32_t count) {
		uint32_t w = 0u;
		return pushAt(samples, count, w);
	}

	// Pushes the samples of one read whose last sample was captured at host time endTime; toFrames(d) converts a host
	// time span to whole samples. Until a read reaches the current session's start, the samples captured before that
	// start are dropped (counted as flushed); the reads after it follow on from it and go in whole, so the session's
	// samples stay contiguous even when a late callback stamps the first one late.
	// Stereo input is interleaved. All counts and positions refer to mono output frames.
	template <bool Stereo = false, class ToFrames>
	uint32_t pushSince(const int16_t *samples, uint32_t count, uint64_t endTime, ToFrames toFrames) {
		if (!samples || !count) return 0u;
		const uint64_t start = __atomic_load_n(&sessionStart, __ATOMIC_SEQ_CST);
		const uint32_t skip = openedStart == start ? 0u : before(count, endTime, start, toFrames);
		if (skip) __atomic_fetch_add(&flushed, static_cast<uint64_t>(skip), __ATOMIC_RELAXED);
		if (skip < count) openedStart = start;
		uint32_t w = 0u;
		const uint32_t n = pushAt<Stereo>(samples + skip * (Stereo ? 2ull : 1ull), count - skip, w);
		// A session that started during this push: beginSession() may have read wr before this push stored it, so the
		// samples this push wrote from before that start are marked for the consumer to skip.
		const uint64_t now = __atomic_load_n(&sessionStart, __ATOMIC_SEQ_CST);
		if (now != start) {
			const uint32_t skipNow = before(count, endTime, now, toFrames);
			if (skipNow < count) openedStart = now;
			if (skipNow > skip) {
				const uint32_t extra = skipNow - skip < n ? skipNow - skip : n;
				__atomic_store_n(&freshFrom, w + extra, __ATOMIC_RELAXED);
				__atomic_store_n(&freshPending, 1u, __ATOMIC_RELEASE);
			}
		}
		return n;
	}

	// Starts a session at host time start: everything in the ring was captured before it and is discarded. Must run
	// before the consumer IO thread starts.
	uint32_t beginSession(uint64_t start) {
		__atomic_store_n(&freshPending, 0u, __ATOMIC_RELAXED);
		__atomic_store_n(&sessionStart, start, __ATOMIC_SEQ_CST);
		const uint32_t w = __atomic_load_n(&wr, __ATOMIC_SEQ_CST);
		const uint32_t r = __atomic_load_n(&rd, __ATOMIC_RELAXED);
		__atomic_store_n(&peak, 0u, __ATOMIC_RELAXED);
		__atomic_store_n(&rd, w, __ATOMIC_RELEASE);
		if (w != r) __atomic_fetch_add(&flushed, static_cast<uint64_t>(w - r), __ATOMIC_RELAXED);
		return w - r;
	}

	// Consumer side of the race in pushSince(): skips what a push that overlapped beginSession() wrote from before the
	// session's start. Returns the samples skipped.
	uint32_t dropPreSession() {
		if (!__atomic_load_n(&freshPending, __ATOMIC_RELAXED)) return 0u;
		if (!__atomic_exchange_n(&freshPending, 0u, __ATOMIC_ACQUIRE)) return 0u;
		const uint32_t f = __atomic_load_n(&freshFrom, __ATOMIC_RELAXED);
		const uint32_t w = __atomic_load_n(&wr, __ATOMIC_ACQUIRE);
		const uint32_t r = __atomic_load_n(&rd, __ATOMIC_RELAXED);
		const uint32_t skip = f - r;
		if (skip == 0u || skip > w - r) return 0u;
		__atomic_store_n(&rd, f, __ATOMIC_RELEASE);
		__atomic_fetch_add(&flushed, static_cast<uint64_t>(skip), __ATOMIC_RELAXED);
		return skip;
	}

	uint32_t pop(int16_t *dst, uint32_t count) {
		if (!dst || !count) return 0u;
		const uint32_t w = __atomic_load_n(&wr, __ATOMIC_ACQUIRE);
		const uint32_t r = __atomic_load_n(&rd, __ATOMIC_RELAXED);
		const uint32_t avail = w - r;
		const uint32_t take = avail < count ? avail : count;
		for (uint32_t i = 0u; i < take; ++i) {
			dst[i] = buf[(r + i) & (Cap - 1u)];
		}
		for (uint32_t i = take; i < count; ++i) {
			dst[i] = 0;
		}
		__atomic_store_n(&rd, r + take, __ATOMIC_RELEASE);
		__atomic_fetch_add(&popped, static_cast<uint64_t>(take), __ATOMIC_RELAXED);
		return take;
	}

	uint32_t available() const {
		const uint32_t w = __atomic_load_n(&wr, __ATOMIC_ACQUIRE);
		const uint32_t r = __atomic_load_n(&rd, __ATOMIC_ACQUIRE);
		return w - r;
	}

private:
	// How many of count samples ending at host time endTime were captured before host time start.
	template <class ToFrames>
	static uint32_t before(uint32_t count, uint64_t endTime, uint64_t start, ToFrames toFrames) {
		if (endTime <= start) return count;
		const uint64_t since = toFrames(endTime - start);
		return since >= count ? 0u : count - static_cast<uint32_t>(since);
	}

	template <bool Stereo = false>
	uint32_t pushAt(const int16_t *samples, uint32_t count, uint32_t &wOut) {
		if (!samples || !count) return 0u;
		const uint32_t w = __atomic_load_n(&wr, __ATOMIC_RELAXED);
		const uint32_t r = __atomic_load_n(&rd, __ATOMIC_ACQUIRE);
		const uint32_t space = Cap - (w - r);
		const uint32_t n = count < space ? count : space;
		uint64_t localNz = 0u;
		uint32_t localPeak = 0u;
		for (uint32_t i = 0u; i < n; ++i) {
			const int16_t s = Stereo
			    ? static_cast<int16_t>((static_cast<int32_t>(samples[2u * i]) + samples[2u * i + 1u]) >> 1)
			    : samples[i];
			buf[(w + i) & (Cap - 1u)] = s;
			if (s != 0) {
				++localNz;
				const int32_t sv = static_cast<int32_t>(s);
				const uint32_t a = static_cast<uint32_t>(sv < 0 ? -sv : sv);
				if (a > localPeak) localPeak = a;
			}
		}
		wOut = w;
		__atomic_store_n(&wr, w + n, __ATOMIC_SEQ_CST);
		__atomic_fetch_add(&pushed, static_cast<uint64_t>(n), __ATOMIC_RELAXED);
		if (count > n) {
			__atomic_fetch_add(&dropped, static_cast<uint64_t>(count - n), __ATOMIC_RELAXED);
		}
		if (localNz) {
			__atomic_fetch_add(&nonZero, localNz, __ATOMIC_RELAXED);
		}
		uint32_t curPeak = __atomic_load_n(&peak, __ATOMIC_RELAXED);
		while (localPeak > curPeak &&
		       !__atomic_compare_exchange_n(&peak, &curPeak, localPeak, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
		}
		return n;
	}
};

// How long the IO thread outputs silence at the start of a session before it pops: the capture arrives a whole read at a
// time (blockSamples mono samples, every blockSamples / 48 ms), possibly a period late, while IO takes periodFrames every
// period. The session's own samples (from its start on) then come out this much later, with none missing and the ring
// never running dry. Rounded up to whole periods.
constexpr uint32_t micStartLead(uint32_t blockSamples, uint32_t periodFrames) {
	return (blockSamples + 2u * periodFrames - 1u) / periodFrames * periodFrames;
}
}  // namespace iceaud

#endif /* ICELAND_AUDIO_VOLUME_H */
