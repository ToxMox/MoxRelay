// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ToxMox / MoxRelay contributors
//
// LatenessCushion -- how a ring's cushion follows late pushes, behind the same pure seam as
// ServoTrimLogic.hpp (no threads, no devices, no wall clock; the self-test drives these very
// functions):
//   - PushLateness (producer side) measures how much later than its usual pace a push came, and
//     reports it once the producer has caught up;
//   - LateReserve (consumer side) turns those reports into the extra sound to hold: up at once,
//     kept while late pushes go on, then slowly back to nothing;
//   - StandingOffset (consumer side) finds a ring that stands a few milliseconds off its target;
//   - the splices change how much is held without a gap: a short stretch is played twice, or left
//     out, where the waveform matches itself best, with a crossfade. A source's first late
//     push comes before any reserve is there: the last stretch played again bridges it.
//
// The base cushion (kTroughTargetMs) already rides out a push a few milliseconds late, so on a quiet
// PC the reserve is zero and nothing here adds latency.

#pragma once

#include "ServoTrimLogic.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>

#include <xmmintrin.h>

namespace moxrelay {

// Lateness below this is ordinary jitter, inside what the base cushion covers.
inline constexpr double kLateFloorMs = 5.0;
// The most the reserve can add. Sound this much behind its picture is about where people start to
// notice, so a push later than this is allowed to be heard.
inline constexpr double kLateReserveMaxMs = 100.0;
// Held on top of the worst lateness seen: the next late push may be a little later still.
inline constexpr double kLateHeadroom = 1.25;
inline constexpr double kLateHoldSec = 120.0;     // kept this long after the last push that needed it
inline constexpr double kLateReleaseMsPerSec = 2.0;

// Producer side. One per source, touched only by its push thread.
struct PushLateness {
	static constexpr int kSpans = 16;
	static constexpr double kSpanMs = 250.0;
	static constexpr double kCatchUpMs = 500.0;

	double posMs = 0.0;            // sound pushed so far
	double spanStartMs = -1.0;     // <0 = no push seen yet
	double spanMax = 0.0;          // the latest push of the span in progress
	double past[kSpans] = {};      // the same for the last spans
	int pastCount = 0;
	double pending = 0.0;          // a late spell in progress: its worst push
	double pendingSince = 0.0;

	void reset() { *this = PushLateness(); }

	// One push of `chunkMs` of sound arriving at `nowMs`. Returns how late the worst push of a late
	// spell was, once the producer is back on its pace; 0 otherwise. A producer that never comes
	// back (a loop, a pause, a seek) has moved its schedule: no cushion would have helped, and the
	// new pace becomes the usual one.
	double push(double nowMs, double chunkMs)
	{
		const double offset = nowMs - posMs;
		posMs += chunkMs;
		if (spanStartMs < 0.0) {
			spanStartMs = nowMs;
			spanMax = offset;
			return 0.0;
		}
		// The usual pace is the latest push of the calmest recent span, so jitter that is there
		// in every span (sound re-cut into other block sizes) is not lateness: the trough the
		// servo holds already contains it.
		double late = 0.0;
		if (pastCount) {
			double usual = past[0];
			for (int i = 1; i < std::min(pastCount, kSpans); ++i)
				usual = std::min(usual, past[i]);
			late = offset - usual;
		}
		if (nowMs - spanStartMs >= kSpanMs) {
			past[pastCount++ % kSpans] = spanMax;
			if (pastCount >= 2 * kSpans)
				pastCount -= kSpans;
			spanStartMs = nowMs;
			spanMax = offset;
		} else {
			spanMax = std::max(spanMax, offset);
		}
		if (pending > 0.0 && late <= std::max(2.0, pending * 0.25)) {
			const double worst = pending;
			pending = 0.0;
			return worst;
		}
		if (late > kLateFloorMs) {
			if (pending <= 0.0)
				pendingSince = nowMs;
			pending = std::max(pending, late);
		}
		if (pending > 0.0 && nowMs - pendingSince > kCatchUpMs) {
			const double pos = posMs;
			reset();
			posMs = pos;
		}
		return 0.0;
	}
};

// Consumer side. `targetMs` is the extra sound to hold on top of the base cushion.
struct LateReserve {
	double targetMs = 0.0;
	double holdUntilSec = 0.0;

	void late(double lateMs, double nowSec)
	{
		if (lateMs <= kLateFloorMs)
			return;
		const double want = std::min(lateMs * kLateHeadroom, kLateReserveMaxMs);
		if (want >= targetMs * 0.5)
			holdUntilSec = nowSec + kLateHoldSec;
		targetMs = std::max(targetMs, want);
	}

	// A bridge just played `ms` again. Whatever left the ring short (late sound, lost sound, or a late
	// turn of the mixer itself) tends to come back, so what the bridge added stays as reserve.
	void bridged(double ms, double nowSec)
	{
		holdUntilSec = nowSec + kLateHoldSec;
		targetMs = std::max(targetMs, std::min(ms, kLateReserveMaxMs));
	}

	void release(double nowSec, double elapsedSec)
	{
		if (nowSec > holdUntilSec)
			targetMs = std::max(0.0, targetMs - kLateReleaseMsPerSec * elapsedSec);
	}
};

// Consumer side: a ring whose trough stands off the target window after window. One window alone says
// little (a late push digs a hole, a block-paced source rides a block high now and then).
struct StandingOffset {
	static constexpr double kSlackMs = kTrimTroughMs - kTroughTargetMs;
	static constexpr double kLargestMs = 40.0; // more is a step (a seek): the trim sheds it at once
	static constexpr int kHighWindows = 2;     // before the trim's three
	static constexpr int kLowWindows = 4;

	int high = 0, low = 0;
	double least = 0.0, most = 0.0;

	// One window's trough and how much of a surplus the reserve could still use. Returns the
	// standing offset in ms, 0 while there is none.
	double window(double troughMs, double wantedMs)
	{
		const double off = troughMs - kTroughTargetMs;
		if (off > kSlackMs) {
			least = high ? std::min(least, off) : off;
			low = 0;
			if (++high >= kHighWindows && least <= kLargestMs + std::max(0.0, wantedMs)) {
				high = 0;
				return least;
			}
		} else if (off < -kSlackMs) {
			most = low ? std::max(most, off) : off;
			high = 0;
			if (++low >= kLowWindows) {
				low = 0;
				return most;
			}
		} else {
			high = low = 0;
		}
		return 0.0;
	}
};

// ---- splices (interleaved stereo frames) ----
inline constexpr size_t kSpliceFadeFrames = 240;           // ~5 ms crossfade
inline constexpr size_t kSpliceMinFrames = 120;            // 2.5 ms, the shortest splice
inline constexpr size_t kSpliceMaxFrames = kChunkFrames;   // one chunk, the longest
// A splice runs once this much is owed. It may overshoot a little, never by as much as would call for
// one back: with this room there is a length that fits any pitch down to about 140 Hz.
inline constexpr std::ptrdiff_t kSpliceOwedFrames = 240;
inline constexpr size_t kSpliceGrowOverFrames = 200;
inline constexpr size_t kSpliceShrinkOverFrames = 96; // 2 ms: below its cushion a ring runs dry
// A bridge covers a ring about to run dry, up to this much in one late spell; a source silent for
// longer than that has stopped, and is faded out.
inline constexpr size_t kBridgeMaxFrames = 2 * kChunkFrames; // 20 ms, the longest stretch
inline constexpr size_t kBridgeSpellFrames = 8 * kChunkFrames;
// Consumer side: how much of the late spell in progress has been bridged.
struct BridgeSpell {
	size_t frames = 0;

	// Asked once a chunk, with what the ring holds and what this chunk still needs of it: may a
	// stretch be played again? Only sound that has arrived ends a spell, never the bridge's own.
	bool wanted(size_t fill, size_t need)
	{
		if (fill >= kChunkFrames)
			frames = 0;
		return fill < need && frames < kBridgeSpellFrames;
	}
};
inline constexpr size_t kSpliceSearchMaxFrames = kBridgeMaxFrames; // the longest any splice looks
// What must be kept of the sound already read for a stretch to be played again.
inline constexpr size_t kSplicePastFrames = kBridgeMaxFrames + kSpliceFadeFrames;
inline constexpr int kSpliceGrowEveryChunks = 4;    // ~40 ms apart while the reserve fills
inline constexpr int kSpliceShrinkEveryChunks = 50; // ~0.5 s apart while it empties
// Where the sound does not match itself well, the splice waits this many chunks for a better place.
inline constexpr double kSpliceGoodMatch = 0.9;
inline constexpr int kSpliceGrowPatience = 4;
inline constexpr int kSpliceShrinkPatience = 200;

struct SpliceFit {
	size_t frames = 0;
	double match = 0.0; // 1 = the two ends are the same waveform; silence counts as that
};

// The length in [least, most] at which the kSpliceFadeFrames at `ref` look most like those `length`
// frames from `base` (`way` +1: after it, -1: before it); the longest wins a tie. Every length is
// tried: a busy moment can hold every source back together, and then the mixing thread asks this once
// for each of them inside one chunk, so the inner loop is kept to one multiply and add a frame.
inline SpliceFit bestSplice(const float *ref, const float *base, std::ptrdiff_t way, size_t most,
			    size_t least = kSpliceMinFrames)
{
	most = std::min(most, kSpliceSearchMaxFrames);
	least = std::min(least, most);
	// Both channels as one, the candidates' whole stretch once instead of once a length.
	float want[kSpliceFadeFrames], have[kSpliceSearchMaxFrames + kSpliceFadeFrames];
	double refEnergy = 0.0;
	for (size_t i = 0; i < kSpliceFadeFrames; ++i) {
		want[i] = ref[i * 2] + ref[i * 2 + 1];
		refEnergy += double(want[i]) * double(want[i]);
	}
	const float *from = base + (way > 0 ? std::ptrdiff_t(least) : -std::ptrdiff_t(most)) * 2;
	const size_t span = most - least + kSpliceFadeFrames;
	for (size_t i = 0; i < span; ++i)
		have[i] = from[i * 2] + from[i * 2 + 1];

	SpliceFit best{most, -2.0};
	size_t at = way > 0 ? most - least : 0;
	double energy = 0.0;
	for (size_t i = 0; i < kSpliceFadeFrames; ++i)
		energy += double(have[at + i]) * double(have[at + i]);
	for (size_t len = most;; --len) {
		static_assert(kSpliceFadeFrames % 8 == 0);
		__m128 sum[2] = {_mm_setzero_ps(), _mm_setzero_ps()};
		for (size_t i = 0; i < kSpliceFadeFrames; i += 8) {
			const float *a = want + i, *b = have + at + i;
			sum[0] = _mm_add_ps(sum[0], _mm_mul_ps(_mm_loadu_ps(a), _mm_loadu_ps(b)));
			sum[1] = _mm_add_ps(sum[1], _mm_mul_ps(_mm_loadu_ps(a + 4), _mm_loadu_ps(b + 4)));
		}
		float four[4];
		_mm_storeu_ps(four, _mm_add_ps(sum[0], sum[1]));
		const double dot = double(four[0]) + double(four[1]) + double(four[2]) + double(four[3]);
		const double both = std::sqrt(refEnergy * std::max(energy, 0.0));
		const double match = both > 1e-9 ? dot / both : (refEnergy + energy < 1e-6 ? 1.0 : 0.0);
		if (match > best.match + 1e-5)
			best = {len, match};
		if (len == least)
			return best;
		// The next length starts one frame further on or back: one frame joins, one leaves.
		const size_t next = way > 0 ? at - 1 : at + 1;
		const size_t joins = way > 0 ? next : at + kSpliceFadeFrames;
		const size_t leaves = way > 0 ? at + kSpliceFadeFrames - 1 : at;
		energy += double(have[joins]) * double(have[joins]) - double(have[leaves]) * double(have[leaves]);
		at = next;
	}
}

// Fades the last kSpliceFadeFrames, `tail`, into the same length of `next`.
inline void spliceInto(float *tail, const float *next)
{
	for (size_t i = 0; i < kSpliceFadeFrames; ++i) {
		const float w = float(i + 1) / float(kSpliceFadeFrames + 1);
		tail[i * 2] += (next[i * 2] - tail[i * 2]) * w;
		tail[i * 2 + 1] += (next[i * 2 + 1] - tail[i * 2 + 1]) * w;
	}
}

} // namespace moxrelay
