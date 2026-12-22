// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ToxMox / MoxRelay contributors
//
// SpoutSenderEngine implementation. Per video frame, each slot composites its source through the
// source's full filter chain and publishes a Direct3D 11 texture to a Spout2 DX sender, in the
// slot's SenderFormat. Two passes, the same for every source, filter chain and format:
//
//   PASS 1 (composite): the source is drawn over transparent black in LINEAR light into a
//           GS_RGBA16F intermediate, under the engine's own default blend. libobs sources and
//           filters disagree about the alpha they emit (a text or color source writes its colors
//           beside alpha and leaves the multiply to the blend; an image, a window capture and
//           nearly every filter multiply first and set a ONE blend), and that blend is the one
//           place they all meet: afterwards the colors are multiplied by alpha, in linear light,
//           whoever drew them (obs/WindowAlphaFilter sees to it for a window).
//           gs_set_linear_srgb(true) is the MASTER switch the source render path reads
//           (gs_get_linear_srgb()) to bind sRGB SRVs (decode on sample); the target color space
//           alone does not trigger it. Half floats keep the colors of nearly clear pixels,
//           which 8 bits would round away before the divide.
//   PASS 2 (straighten): the colors are divided by alpha and stored beside it in the publish
//           buffer: sRGB-encoded by the shader for Srgb87 (GS_BGRA_UNORM, DXGI 87, has no sRGB view
//           and cannot encode on store), linear for Linear87 and Fp16.
//
// DOUBLE BUFFER, LOW LATENCY: two publish texrenders (curr/prev). Each frame renders into curr,
// publishes curr (the buffer JUST rendered -- zero added latency, no priming frame), then flips
// curr/prev so the next frame renders into the other buffer while the published buffer's
// CopyResource drains. The spoutDX sender ADOPTS the OBS D3D11 device (gs_get_device_obj) -- never
// a device per sender -- so every Spout copy runs in order on the OBS immediate context, after the
// draws that produced the texture. All SpoutDX texture calls stay on the graphics thread.

#include "SpoutSenderEngine.hpp"

#include "app/SpoutNaming.hpp"

#include <graphics/graphics.h>
#include <graphics/vec4.h>
#include <util/base.h>

#include "SpoutDX.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>

namespace moxrelay {

namespace {

// PASS 2's shader. A solid pixel keeps its value. A clear pixel has no color of its own and takes
// its neighbors', so a receiver that smooths the texture does not mix black into a soft edge.
const char *const kStraightenEffect = R"effect(
uniform float4x4 ViewProj;
uniform texture2d image;

struct VertInOut {
	float4 pos : POSITION;
};

struct FragPos {
	float4 pos : POSITION;
};

VertInOut VSDefault(VertInOut vert_in)
{
	VertInOut vert_out;
	vert_out.pos = mul(float4(vert_in.pos.xyz, 1.0), ViewProj);
	return vert_out;
}

float4 Straight(float2 pos)
{
	int2 at = int2(pos);
	float4 rgba = image.Load(int3(at, 0));
	if (rgba.a >= 1.0)
		return rgba;
	float alpha = rgba.a;
	if (alpha <= 0.0) {
		rgba = image.Load(int3(at + int2(-1, -1), 0)) + image.Load(int3(at + int2(0, -1), 0)) +
		       image.Load(int3(at + int2(1, -1), 0)) + image.Load(int3(at + int2(-1, 0), 0)) +
		       image.Load(int3(at + int2(1, 0), 0)) + image.Load(int3(at + int2(-1, 1), 0)) +
		       image.Load(int3(at + int2(0, 1), 0)) + image.Load(int3(at + int2(1, 1), 0));
	}
	return float4((rgba.a > 0.0) ? (rgba.rgb / rgba.a) : float3(0.0, 0.0, 0.0), alpha);
}

float Encode(float u)
{
	u = saturate(u);
	return (u <= 0.0031308) ? (12.92 * u) : ((1.055 * pow(u, 1.0 / 2.4)) - 0.055);
}

float4 PSLinear(FragPos frag_in) : TARGET
{
	return Straight(frag_in.pos.xy);
}

float4 PSSrgb(FragPos frag_in) : TARGET
{
	float4 rgba = Straight(frag_in.pos.xy);
	return float4(Encode(rgba.r), Encode(rgba.g), Encode(rgba.b), rgba.a);
}

technique Linear
{
	pass
	{
		vertex_shader = VSDefault(vert_in);
		pixel_shader  = PSLinear(frag_in);
	}
}

technique Srgb
{
	pass
	{
		vertex_shader = VSDefault(vert_in);
		pixel_shader  = PSSrgb(frag_in);
	}
}
)effect";

// The render-delay filter keeps its target's frame as drawn and draws it later under whatever blend
// is set, so over colors already multiplied by alpha the default blend would multiply them twice.
// Returns whether that is what the source's chain ends in. Every other filter that draws sets its
// own ONE blend.
bool endsInDelayedMultipliedColors(obs_source_t *source)
{
	struct Chain {
		bool multiplied;
		bool delayLast;
	};
	const uint32_t flags = obs_source_get_output_flags(source);
	const char *id = obs_source_get_unversioned_id(source);
	const bool besideAlpha = (flags & OBS_SOURCE_ASYNC) || (id && (std::strcmp(id, "color_source") == 0 ||
								       std::strcmp(id, "text_gdiplus") == 0));
	Chain chain{!besideAlpha, false};
	// Enumerated from the source outward.
	obs_source_enum_filters(
		source,
		[](obs_source_t *, obs_source_t *filter, void *param) {
			auto *c = static_cast<Chain *>(param);
			const uint32_t f = obs_source_get_output_flags(filter);
			if (!obs_source_enabled(filter) || !(f & OBS_SOURCE_VIDEO) || (f & OBS_SOURCE_ASYNC))
				return; // draws nothing: off, audio, or a delay of the frames before drawing
			const char *filterId = obs_source_get_unversioned_id(filter);
			c->delayLast = filterId && std::strcmp(filterId, "gpu_delay") == 0;
			if (!c->delayLast)
				c->multiplied = true;
		},
		&chain);
	return chain.delayLast && chain.multiplied;
}

} // namespace

struct SpoutSenderEngine::Slot {
	int id = 0;

	// Set at attach (caller thread), constant afterwards.
	obs_source_t *source = nullptr; // STRONG ref, engine-owned (+ one showing ref)
	std::string requestedName;      // OWNED copy -- never an alias into transient settings memory
	SenderFormat format = SenderFormat::Srgb87; // fixed per attach (change = detach + re-attach)
	bool audioOnly = false; // audio-without-video: live slot with no GPU objects and no sender name

	// Graphics-thread-only after init.
	spoutDX *sender = nullptr;
	gs_texrender_t *curr = nullptr; // publish buffer: GS_BGRA_UNORM (87) or GS_RGBA16F (10, Fp16)
	gs_texrender_t *prev = nullptr; // second publish buffer, same format (curr/prev flip per frame)
	// PASS-1 composite target: GS_RGBA16F, linear light, colors multiplied by alpha.
	gs_texrender_t *intermediate = nullptr;
	bool initialized = false;

	// Bookkeeping (written on the graphics thread / read anywhere) -- guarded by engine mutex_.
	std::string resolvedName;
	std::string actualName;
	uint64_t sends = 0;
	bool lastSendOk = false;
	bool initFailed = false;
	bool dead = false; // excluded from rendering; GPU teardown queued/done
	bool divergenceLogged = false;
};

SpoutSenderEngine::SpoutSenderEngine() = default;

SpoutSenderEngine::~SpoutSenderEngine()
{
	stop();
}

bool SpoutSenderEngine::start()
{
	std::lock_guard<std::mutex> lock(mutex_);
	if (running_)
		return true;
	if (!obs_initialized()) {
		std::fprintf(stderr, "[SpoutSenderEngine] start() before libobs is up -- refused\n");
		return false;
	}
	obs_add_main_render_callback(&SpoutSenderEngine::renderAll, this);
	running_ = true;
	return true;
}

// Queued-task payload: tear down ONE slot's GPU objects. Runs on the graphics thread (or inline
// if already there), which serializes it against renderAll -- by the time it runs, no render
// iteration can be touching the slot (it was marked dead under the mutex first).
void SpoutSenderEngine::teardownSlotGpuTask(void *param)
{
	auto *slot = static_cast<Slot *>(param);

	if (slot->sender) {
		slot->sender->ReleaseSender();
		slot->sender->CloseDirectX11(); // flushes the shared immediate context -- graphics thread only
		delete slot->sender;
		slot->sender = nullptr;
	}
	if (slot->intermediate) {
		gs_texrender_destroy(slot->intermediate);
		slot->intermediate = nullptr;
	}
	if (slot->prev) {
		gs_texrender_destroy(slot->prev);
		slot->prev = nullptr;
	}
	if (slot->curr) {
		gs_texrender_destroy(slot->curr);
		slot->curr = nullptr;
	}
	slot->initialized = false;
}

void SpoutSenderEngine::stop()
{
	// 1. Remove the render callback FIRST. obs_remove_main_render_callback takes the same mutex
	//    the callbacks execute under, so once it returns no callback is mid-flight and none will
	//    fire again -- the synchronization point for everything below. Idempotent via running_.
	bool wasRunning = false;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		if (!running_ && slots_.empty())
			return;
		wasRunning = running_;
		running_ = false;
	}
	if (wasRunning && obs_initialized())
		obs_remove_main_render_callback(&SpoutSenderEngine::renderAll, this);

	// 2. Claim OWNERSHIP of every slot record (move the unique_ptrs out under the mutex), then
	//    tear down what we own: GPU objects on the graphics thread (blocking; guarded on
	//    obs_initialized() so a stop() after libobs is gone degrades to a leak report instead of
	//    a crash), source refs + name reservation on this thread. Ownership -- not raw pointers
	//    into slots_ -- is what makes a concurrent detach() safe: whichever side wins the mutex
	//    owns the record outright, so nothing is ever double-freed or freed under the other's
	//    feet. The loop re-checks slots_ so an attach() racing stop() can never leak: its slot
	//    lands in slots_ and is claimed by the next pass (it never initialized -- the callback is
	//    already removed -- so it owns no GPU objects).
	for (;;) {
		std::vector<std::unique_ptr<Slot>> taken;
		{
			std::lock_guard<std::mutex> lock(mutex_);
			if (slots_.empty())
				break;
			taken = std::move(slots_);
			slots_.clear(); // moved-from state is unspecified; make "empty" definite
		}
		for (auto &owned : taken) {
			owned->dead = true;
			// Audio-only slots own no GPU objects and never enter a render snapshot --
			// nothing to tear down or serialize against on the graphics thread.
			if (!owned->audioOnly && obs_initialized())
				obs_queue_task(OBS_TASK_GRAPHICS, &SpoutSenderEngine::teardownSlotGpuTask,
					       owned.get(), true);
			if (owned->source) {
				obs_source_dec_active(owned->source); // pairs the attach-time inc_active
				obs_source_release(owned->source);
				owned->source = nullptr;
			}
			if (!owned->resolvedName.empty())
				allocator_.release(owned->resolvedName);
		} // <- the records die here, AFTER the graphics thread is provably done with them
	}

	// 3. The shared effect: no callback and no slot is left to draw with it.
	if (straighten_ && obs_initialized()) {
		obs_enter_graphics();
		gs_effect_destroy(straighten_);
		obs_leave_graphics();
	}
	straighten_ = nullptr;
}

bool SpoutSenderEngine::isRunning()
{
	std::lock_guard<std::mutex> lock(mutex_);
	return running_;
}

bool SpoutSenderEngine::parseFormat(const std::string &name, SenderFormat &out)
{
	if (name == "srgb87") {
		out = SenderFormat::Srgb87;
		return true;
	}
	if (name == "linear87") {
		out = SenderFormat::Linear87;
		return true;
	}
	if (name == "fp16") {
		out = SenderFormat::Fp16;
		return true;
	}
	return false;
}

const char *SpoutSenderEngine::formatName(SenderFormat format)
{
	switch (format) {
	case SenderFormat::Linear87:
		return "linear87";
	case SenderFormat::Fp16:
		return "fp16";
	case SenderFormat::Srgb87:
		break;
	}
	return "srgb87";
}

int SpoutSenderEngine::attach(obs_source_t *source, const std::string &machine, int port,
			      const std::string &sourceName, SenderFormat format, const std::string &stickyName)
{
	if (!source || sourceName.empty())
		return -1;

	// Audio-without-video sources (audio capture, audio-only media) hold a live slot -- the
	// active ref is the app's broadcast edge -- but never render: no GPU objects are created and
	// no sender name is allocated or reserved (there is no video to publish; senderName stays
	// null for the slot's lifetime by construction).
	const uint32_t outputFlags = obs_source_get_output_flags(source);
	const bool audioOnly = (outputFlags & OBS_SOURCE_AUDIO) && !(outputFlags & OBS_SOURCE_VIDEO);

	// Pre-resolve the published name NOW (M2.2 allocator): registry probe + local reservation.
	// Resolution must happen at attach, not at graphics-thread init -- a sender only appears in
	// the session registry at its FIRST SendTexture, so two attaches in the same frame would both
	// probe "free" and collide without the local reservation.
	std::string requested;
	std::string resolved;
	bool wasSticky = false;
	if (!audioOnly) {
		requested = SpoutNaming::makeSenderName(machine, port, sourceName);
		// Sticky re-attach: a record that already owns a reservation publishes under the SAME
		// name (name stability for name-keyed consumers); otherwise resolve fresh. `wasSticky`
		// is the explicit path flag -- the rollback discriminator below.
		resolved = allocator_.resolve(machine, port, sourceName, stickyName, &wasSticky);
		if (resolved.empty()) {
			std::fprintf(stderr,
				     "[SpoutSenderEngine] attach refused: no free sender name for '%s'\n",
				     requested.c_str());
			return -1;
		}
		if (!wasSticky && resolved != requested) {
			std::fprintf(stderr,
				     "[SpoutSenderEngine] name collision: requested '%s' -> resolved '%s'\n",
				     requested.c_str(), resolved.c_str());
		}
	}

	obs_source_t *ref = obs_source_get_ref(source);
	if (!ref) {
		// Roll back a FRESH reservation only; a sticky reuse keeps its reservation (the record
		// still owns the name -- release happens at record removal/shutdown, never here). The
		// explicit flag, NOT string equality, discriminates: a STALE sticky (e.g. released by a
		// wholesale stop()) that freshly re-resolved to the same string is a fresh reservation
		// and must be rolled back too.
		if (!resolved.empty() && !wasSticky)
			allocator_.release(resolved);
		return -1; // source already destroyed
	}
	// MAIN_VIEW activation (raises showing AND active): attached-to-sender is the app's "live"
	// state -- media playback gates on obs_source_active(), capture sources only need showing.
	obs_source_inc_active(ref);

	auto slot = std::make_unique<Slot>();
	slot->source = ref;
	slot->requestedName = requested;
	slot->resolvedName = resolved;
	slot->format = format;
	slot->audioOnly = audioOnly;

	std::lock_guard<std::mutex> lock(mutex_);
	slot->id = nextSlotId_++;
	const int id = slot->id;
	slots_.push_back(std::move(slot));
	return id;
}

void SpoutSenderEngine::detach(int slotId)
{
	// 1. Claim OWNERSHIP of the record under the mutex (move it out of slots_) -- every render
	//    snapshot taken after this excludes it, and no concurrent stop()/detach() can reach it
	//    at all (exactly-once teardown by construction, no raw-pointer lifetime to reason about).
	std::unique_ptr<Slot> owned;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		for (auto it = slots_.begin(); it != slots_.end(); ++it) {
			if ((*it)->id == slotId && !(*it)->dead) {
				(*it)->dead = true;
				owned = std::move(*it);
				slots_.erase(it);
				break;
			}
		}
	}
	if (!owned)
		return;

	// 2. GPU teardown on the graphics thread (blocking). A render iteration that snapshotted the
	//    slot BEFORE step 1 has finished by the time this queued task runs (same thread), which
	//    is why the record must stay alive until here -- hence ownership, not erase-then-free.
	//    Audio-only slots own no GPU objects and never enter a render snapshot: skip the queue.
	if (!owned->audioOnly && obs_initialized())
		obs_queue_task(OBS_TASK_GRAPHICS, &SpoutSenderEngine::teardownSlotGpuTask, owned.get(), true);

	// 3. Release the source refs. We are the sole owner; no other thread can touch this record.
	//    The name reservation is intentionally NOT released (sticky-name contract): the caller's
	//    record keeps the name across broadcast cycles so a re-attach publishes the SAME name --
	//    a name-keyed consumer bound to it must never see the name re-issued to a different
	//    source. The reservation drops only via releaseSenderName() (record removal/teardown) or
	//    stop() (shutdown).
	if (owned->source) {
		obs_source_dec_active(owned->source); // pairs the attach-time inc_active
		obs_source_release(owned->source);
		owned->source = nullptr;
	}
	// `owned` destructs here -- after the graphics thread is provably done with the slot.
}

void SpoutSenderEngine::releaseSenderName(const std::string &resolvedName)
{
	// The single per-source reservation release (sticky-name contract): called when the owning
	// source record is removed or the instance tears down -- never on broadcast detach.
	if (!resolvedName.empty())
		allocator_.release(resolvedName);
}

std::string SpoutSenderEngine::slotResolvedName(int slotId)
{
	std::lock_guard<std::mutex> lock(mutex_);
	for (const auto &s : slots_) {
		if (s->id == slotId && !s->dead)
			return s->resolvedName;
	}
	return std::string();
}

size_t SpoutSenderEngine::activeCount()
{
	std::lock_guard<std::mutex> lock(mutex_);
	size_t n = 0;
	for (const auto &s : slots_) {
		if (!s->dead && !s->initFailed)
			n++;
	}
	return n;
}

std::vector<SenderSlotInfo> SpoutSenderEngine::slotInfos()
{
	std::lock_guard<std::mutex> lock(mutex_);
	std::vector<SenderSlotInfo> out;
	out.reserve(slots_.size());
	for (const auto &s : slots_) {
		if (s->dead)
			continue;
		SenderSlotInfo info;
		info.slotId = s->id;
		info.requestedName = s->requestedName;
		info.resolvedName = s->resolvedName;
		info.actualName = s->actualName;
		info.sends = s->sends;
		info.lastSendOk = s->lastSendOk;
		info.initFailed = s->initFailed;
		info.audioOnly = s->audioOnly;
		info.format = s->format;
		out.push_back(std::move(info));
	}
	return out;
}

bool SpoutSenderEngine::senderRegistered(const std::string &name)
{
	// Pure shared-memory registry lookup; no D3D11 init involved.
	spoutSenderNames names;
	return names.FindSenderName(name.c_str());
}

bool SpoutSenderEngine::setFlushMode(FlushMode mode)
{
	std::lock_guard<std::mutex> lock(mutex_);
	if (running_) {
		// flushMode_ is read lock-free on the graphics thread; changing it mid-run would
		// race (and mid-run mode flips are not a meaningful measurement anyway).
		std::fprintf(stderr, "[SpoutSenderEngine] setFlushMode refused while running\n");
		return false;
	}
	flushMode_ = mode;
	return true;
}

bool SpoutSenderEngine::setMaxSenders(int maxSenders)
{
	std::lock_guard<std::mutex> lock(mutex_);
	if (running_) {
		// maxSenders_ is read lock-free on the graphics thread (first-slot init); changing it
		// mid-run would race, and the SetMaxSenders call only happens once per process anyway.
		std::fprintf(stderr, "[SpoutSenderEngine] setMaxSenders refused while running\n");
		return false;
	}
	maxSenders_ = maxSenders;
	return true;
}

SpoutSenderEngine::FlushMode SpoutSenderEngine::flushMode()
{
	std::lock_guard<std::mutex> lock(mutex_);
	return flushMode_;
}

void SpoutSenderEngine::enablePerfStats(bool on)
{
	statsEnabled_.store(on, std::memory_order_relaxed);
	if (!on) {
		std::lock_guard<std::mutex> lock(statsMutex_);
		samples_.clear();
	}
}

std::vector<PerfFrameSample> SpoutSenderEngine::drainPerfSamples()
{
	std::vector<PerfFrameSample> out;
	std::lock_guard<std::mutex> lock(statsMutex_);
	out.swap(samples_);
	return out;
}

// ===== GRAPHICS THREAD from here down. gs context is already entered (the main render callback
// fires inside render_main_texture); never obs_enter_graphics here, never touch Qt. =====

void SpoutSenderEngine::renderAll(void *param, uint32_t cx, uint32_t cy)
{
	(void)cx;
	(void)cy;
	static_cast<SpoutSenderEngine *>(param)->renderAllImpl();
}

void SpoutSenderEngine::renderAllImpl()
{
	// Multi-mix guard: main render callbacks fire once per video MIX per frame. The GUI process
	// has the preview display (one mix); should an extra view/canvas ever appear, this keeps each
	// sender at exactly one send per video frame.
	const uint32_t frame = obs_get_total_frames();
	if (frame != 0 && frame == lastRenderedFrame_)
		return;
	lastRenderedFrame_ = frame;

	// Snapshot live slots under the mutex; render outside it (never hold our mutex across
	// obs/gs/Send calls). flushMode_ is constant while running (setFlushMode contract), so reading
	// it under the same lock is exact.
	std::vector<Slot *> live;
	bool batched = false;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		live.reserve(slots_.size());
		for (auto &s : slots_) {
			if (!s->dead && !s->initFailed && !s->audioOnly)
				live.push_back(s.get());
		}
		batched = (flushMode_ == FlushMode::Batched);
	}

	const bool collectStats = statsEnabled_.load(std::memory_order_relaxed);
	PerfFrameSample sample;
	std::vector<spoutDX *> toSignal; // batched mode: senders to signal after the single Flush
	if (batched)
		toSignal.reserve(live.size());

	for (Slot *slot : live)
		renderSlot(slot, batched, collectStats, sample, toSignal);

	// Batched mode (M2.4 A/B lever): every slot's copy is queued; ONE Flush submits them all,
	// THEN each sender gets its frame signal (signal must never precede the flush). All senders
	// share the one OBS immediate context, so any sender's context works.
	if (batched && !toSignal.empty()) {
		const auto t0 = std::chrono::steady_clock::now();
		if (ID3D11DeviceContext *ctx = toSignal.front()->GetDX11Context())
			ctx->Flush();
		if (collectStats)
			sample.flushMs = std::chrono::duration<double, std::milli>(
						 std::chrono::steady_clock::now() - t0)
						 .count();
		for (spoutDX *sender : toSignal)
			sender->SignalNewFrame();
	}

	if (collectStats && !live.empty()) {
		std::lock_guard<std::mutex> lock(statsMutex_);
		// Backstop only -- the harness drains every measure window; 100k frames is minutes of
		// leakage headroom, not a working size.
		if (samples_.size() < 100000)
			samples_.push_back(sample);
	}
}

bool SpoutSenderEngine::initSlotOnRenderThread(Slot *slot)
{
	// Two publish buffers in the slot's SenderFormat: GS_BGRA_UNORM (DXGI 87) for the 8-bit
	// formats, GS_RGBA16F (DXGI 10) for Fp16. The underlying texture's DXGI format IS the published
	// format: CheckSender derives the registered sender format from the texture desc on the first
	// send, so no explicit SetSenderFormat call is needed.
	const gs_color_format outFormat = (slot->format == SenderFormat::Fp16) ? GS_RGBA16F : GS_BGRA_UNORM;
	slot->curr = gs_texrender_create(outFormat, GS_ZS_NONE);
	slot->prev = gs_texrender_create(outFormat, GS_ZS_NONE);

	// PASS-1 composite target (see the header of this file).
	slot->intermediate = gs_texrender_create(GS_RGBA16F, GS_ZS_NONE);

	if (!straighten_) {
		char *error = nullptr;
		straighten_ = gs_effect_create(kStraightenEffect, "moxrelay_straighten.effect", &error);
		if (!straighten_)
			blog(LOG_ERROR, "[SpoutSenderEngine] straighten effect failed: %s",
			     error ? error : "(no message)");
		bfree(error);
		if (!straighten_)
			return false;
	}

	slot->sender = new spoutDX;

	// Raise the global Spout sender cap once per PROCESS (a registry write, not per-sender state) to
	// the configured maxSenders_ (from AppSettings, default 64), clamped to >= 1. Graphics-thread-only
	// code path, so a plain local static is race-free. The vendored overrun-safe clamp (SpoutShared-
	// Memory/SpoutSenderNames) keeps a larger cap from reading past a smaller pre-existing shared map.
	static bool maxSendersSet = false;
	if (!maxSendersSet) {
		slot->sender->SetMaxSenders(maxSenders_ < 1 ? 1 : maxSenders_);
		maxSendersSet = true;
	}

	// Reuse the OBS D3D11 device -- never a device per sender (requires the gs context, which the
	// main render callback guarantees).
	auto *device = static_cast<ID3D11Device *>(gs_get_device_obj());
	if (!device) {
		std::fprintf(stderr, "[SpoutSenderEngine] gs_get_device_obj returned null\n");
		return false;
	}
	slot->sender->OpenDirectX11(device);
	// OpenDirectX11 returns true UNCONDITIONALLY -- the real check is the device pointer.
	if (!slot->sender->GetDX11Device()) {
		std::fprintf(stderr, "[SpoutSenderEngine] spoutDX adopted no D3D11 device\n");
		return false;
	}

	// The name was pre-resolved (and locally reserved) by the SenderNameAllocator at attach;
	// constant since. The GetName() read-back after the first send remains the backstop for the
	// residual attach->first-send race (a foreign process registering the name in between).
	slot->sender->SetSenderName(slot->resolvedName.c_str());

	slot->initialized = true;
	return true;
}

void SpoutSenderEngine::renderSlot(Slot *slot, bool batched, bool collectStats, PerfFrameSample &sample,
				   std::vector<spoutDX *> &toSignal)
{
	using clock = std::chrono::steady_clock;
	const auto msSince = [](clock::time_point t0) {
		return std::chrono::duration<double, std::milli>(clock::now() - t0).count();
	};

	if (!slot->initialized) {
		if (!initSlotOnRenderThread(slot)) {
			blog(LOG_ERROR, "[SpoutSenderEngine] '%s' has no sender: its setup failed",
			     slot->requestedName.c_str());
			std::lock_guard<std::mutex> lock(mutex_);
			slot->initFailed = true;
			return;
		}
	}

	// The texrenders track the SOURCE's own dimensions (per-source native resolution is free);
	// 0x0 (closed window, warming capture) skips the frame -- the sender freezes on the last
	// frame, which is the designed Spout behavior (receivers keep displaying it).
	const uint32_t width = obs_source_get_base_width(slot->source);
	const uint32_t height = obs_source_get_base_height(slot->source);
	if (width == 0 || height == 0)
		return;

	const SenderFormat fmt = slot->format;

	struct vec4 background;
	vec4_zero(&background); // transparent black; encoding-invariant at 0.

	// Capture the host's ambient device sRGB state so this shared main-render callback leaves the
	// compositor exactly as it found it.
	const bool prevLin = gs_get_linear_srgb();
	const bool prevFb = gs_framebuffer_srgb_enabled();

	// Set true ONLY when the publish buffer's (curr) begin succeeds this frame. A mid-stream begin
	// failure (e.g. device lost) leaves curr holding a stale texture, so without this guard the
	// publish below would send a stale frame AND advance the buffer -- gate both on a fresh render.
	bool publishBegan = false;

	// PASS 1: composite source -> intermediate in LINEAR light, over the transparent black.
	const auto pass1Start = clock::now();
	bool composited = false;
	gs_set_linear_srgb(true); // MASTER switch the source render path reads
	gs_texrender_reset(slot->intermediate);
	const gs_color_space space = (fmt == SenderFormat::Srgb87) ? GS_CS_SRGB : GS_CS_SRGB_16F;
	if (gs_texrender_begin_with_color_space(slot->intermediate, width, height, space)) {
		gs_enable_framebuffer_srgb(false); // no-op on a float target; off states the linear intent
		gs_clear(GS_CLEAR_COLOR, &background, 0.0f, 0);
		gs_ortho(0.0f, (float)width, 0.0f, (float)height, -100.0f, 100.0f);

		gs_blend_state_push();
		if (endsInDelayedMultipliedColors(slot->source))
			gs_blend_function(GS_BLEND_ONE, GS_BLEND_ZERO);
		else
			gs_blend_function_separate(GS_BLEND_SRCALPHA, GS_BLEND_INVSRCALPHA, GS_BLEND_ONE,
						   GS_BLEND_INVSRCALPHA);
		obs_source_video_render(slot->source);
		gs_blend_state_pop();

		gs_enable_framebuffer_srgb(false);
		gs_texrender_end(slot->intermediate);
		composited = true;
	}
	if (collectStats)
		sample.pass1Ms += msSince(pass1Start);

	// PASS 2: straighten intermediate -> curr. Neither publish format has an sRGB view, so the store
	// is always verbatim: whatever the shader emits is stored.
	const auto pass2Start = clock::now();
	gs_set_linear_srgb(false);
	gs_texrender_reset(slot->curr);
	gs_texture_t *tex = composited ? gs_texrender_get_texture(slot->intermediate) : nullptr;
	if (tex && gs_texrender_begin_with_color_space(slot->curr, width, height, space)) {
		gs_enable_framebuffer_srgb(false);
		gs_ortho(0.0f, (float)width, 0.0f, (float)height, -100.0f, 100.0f);

		gs_blend_state_push();
		gs_blend_function(GS_BLEND_ONE, GS_BLEND_ZERO); // every pixel is written
		gs_effect_set_texture(gs_effect_get_param_by_name(straighten_, "image"), tex);
		while (gs_effect_loop(straighten_, fmt == SenderFormat::Srgb87 ? "Srgb" : "Linear"))
			gs_draw_sprite(tex, 0, width, height);
		gs_blend_state_pop();

		gs_texrender_end(slot->curr);
		publishBegan = true;
	}
	if (collectStats)
		sample.pass2Ms += msSince(pass2Start);

	// Restore the host's ambient sRGB state.
	gs_set_linear_srgb(prevLin);
	gs_enable_framebuffer_srgb(prevFb);

	// PUBLISH: curr already holds this frame's final published bytes. Send the CURRENT frame (the
	// buffer just rendered) -- zero added latency, no priming/first-frame skip -- then flip the
	// double buffer. The adopted OBS immediate context runs the recorded copy in order, after the
	// draws that produced curr; batched mode records the copy only (no flush, no frame signal),
	// and renderAllImpl issues the single shared Flush + per-sender signals afterwards.
	gs_texture_t *curr_tex = publishBegan ? gs_texrender_get_texture(slot->curr) : nullptr;
	if (!curr_tex)
		return; // begin failed (e.g. device lost): nothing valid to send, do NOT flip the buffer

	auto *curr_d3d11 = static_cast<ID3D11Texture2D *>(gs_texture_get_obj(curr_tex));
	const auto sendStart = clock::now();
	const bool ok = batched ? slot->sender->SendTextureNoFlush(curr_d3d11)
				: slot->sender->SendTexture(curr_d3d11);
	if (collectStats)
		sample.sendMs += msSince(sendStart);
	if (ok) {
		if (batched)
			toSignal.push_back(slot->sender);
		if (collectStats)
			sample.slotsSent++;
	}

	// ADVANCE the double buffer (send-CURRENT + index flip): the next frame renders into the OTHER
	// buffer, leaving the just-published buffer untouched for a full frame while its copy drains.
	std::swap(slot->curr, slot->prev);

	std::string actual;
	if (ok && slot->actualName.empty()) {
		// Read back the name Spout actually registered. The pre-resolve makes divergence
		// near-impossible, but RegisterSenderName can still auto-suffix on a lost race;
		// published names (M2.3 helper-config) must always be the ACTUAL name.
		const char *n = slot->sender->GetName();
		actual = n ? n : "";
	}

	std::string divergedFrom;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		slot->lastSendOk = ok;
		if (ok) {
			slot->sends++;
			if (!actual.empty())
				slot->actualName = actual;
			if (!slot->actualName.empty() && slot->actualName != slot->resolvedName &&
			    !slot->divergenceLogged) {
				slot->divergenceLogged = true;
				divergedFrom = slot->resolvedName;
				// STICKY-NAME SYNC (adoption): the PUBLISHED name is what receivers latch
				// onto, so the bookkeeping must follow the adoption -- move the allocator
				// reservation to the adopted name and make it the slot's canonical resolved
				// name. slotInfos() then carries it, the owning record mirrors it into its
				// sticky name (refresh path), and every later re-attach re-announces the
				// name that was actually published -- never the lost pre-registration one.
				// rebind() is pure set ops (no registry probe, no D3D): graphics-thread safe.
				allocator_.rebind(slot->resolvedName, slot->actualName);
				slot->resolvedName = slot->actualName;
			}
		}
	}
	if (!divergedFrom.empty()) {
		std::fprintf(stderr,
			     "[SpoutSenderEngine] WARNING: Spout registered '%s' (requested '%s') -- "
			     "adopting the actual name\n",
			     slot->actualName.c_str(), divergedFrom.c_str());
	}
	if (!ok) {
		std::fprintf(stderr, "[SpoutSenderEngine] SendTexture failed (slot %d, '%s')\n", slot->id,
			     slot->requestedName.c_str());
	}
}

} // namespace moxrelay
