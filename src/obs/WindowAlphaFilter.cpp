// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ToxMox / MoxRelay contributors
//
// WindowAlphaFilter implementation. The decision is made per frame from what the source is doing
// now, so a window that changes its capture method or loses its alpha needs no notice: solid pixels
// pass through unchanged, and so does a picture that is not multiplied as sRGB values.

#include "WindowAlphaFilter.hpp"

#include <graphics/graphics.h>
#include <util/base.h>
#include <util/bmem.h>

#include <cstring>

namespace moxrelay {

namespace {

constexpr const char *kFilterId = "moxrelay_window_alpha";

// The sampled color is decoded, so encoding it gives the window's own value back. A clear pixel
// keeps whatever it holds; a color brighter than its alpha allows is held at full strength.
const char *const kWindowAlphaEffect = R"effect(
uniform float4x4 ViewProj;
uniform texture2d image;

sampler_state def_sampler {
	Filter   = Point;
	AddressU = Clamp;
	AddressV = Clamp;
};

struct VertInOut {
	float4 pos : POSITION;
	float2 uv  : TEXCOORD0;
};

VertInOut VSDefault(VertInOut vert_in)
{
	VertInOut vert_out;
	vert_out.pos = mul(float4(vert_in.pos.xyz, 1.0), ViewProj);
	vert_out.uv  = vert_in.uv;
	return vert_out;
}

float Encode(float u)
{
	return (u <= 0.0031308) ? (12.92 * u) : ((1.055 * pow(u, 1.0 / 2.4)) - 0.055);
}

float Decode(float u)
{
	return (u <= 0.04045) ? (u / 12.92) : pow((u + 0.055) / 1.055, 2.4);
}

float AsLight(float u, float alpha)
{
	return Decode(saturate(Encode(saturate(u)) / alpha)) * alpha;
}

float4 PSDraw(VertInOut vert_in) : TARGET
{
	float4 rgba = image.Sample(def_sampler, vert_in.uv);
	if (rgba.a <= 0.0 || rgba.a >= 1.0)
		return rgba;
	return float4(AsLight(rgba.r, rgba.a), AsLight(rgba.g, rgba.a), AsLight(rgba.b, rgba.a), rgba.a);
}

technique Draw
{
	pass
	{
		vertex_shader = VSDefault(vert_in);
		pixel_shader  = PSDraw(vert_in);
	}
}
)effect";

struct WindowAlpha {
	obs_source_t *self = nullptr;
	gs_effect_t *effect = nullptr;
};

bool isSource(obs_source_t *source, const char *id)
{
	const char *sourceId = source ? obs_source_get_unversioned_id(source) : nullptr;
	return sourceId && std::strcmp(sourceId, id) == 0;
}

// A window is always handed over multiplied. A game capture says so itself: without its
// transparency switch it is solid, and without its premultiplied switch the capture multiplies the
// colors as light when it draws them.
bool multipliedAsValues(obs_source_t *source)
{
	if (!isSource(source, "game_capture"))
		return true;
	bool multiplied = false;
	if (obs_data_t *settings = obs_source_get_settings(source)) {
		multiplied = obs_data_get_bool(settings, "allow_transparency") &&
			     obs_data_get_bool(settings, "premultiplied_alpha");
		obs_data_release(settings);
	}
	return multiplied;
}

const char *getName(void *)
{
	return "MoxRelay window alpha";
}

void *create(obs_data_t *, obs_source_t *self)
{
	auto *filter = new WindowAlpha;
	filter->self = self;
	char *error = nullptr;
	obs_enter_graphics();
	filter->effect = gs_effect_create(kWindowAlphaEffect, "moxrelay_window_alpha.effect", &error);
	obs_leave_graphics();
	if (!filter->effect)
		blog(LOG_ERROR, "[WindowAlphaFilter] effect failed, see-through windows will be too dark: %s",
		     error ? error : "(no message)");
	bfree(error);
	return filter;
}

void destroy(void *data)
{
	auto *filter = static_cast<WindowAlpha *>(data);
	if (filter->effect) {
		obs_enter_graphics();
		gs_effect_destroy(filter->effect);
		obs_leave_graphics();
	}
	delete filter;
}

void render(void *data, gs_effect_t *)
{
	auto *filter = static_cast<WindowAlpha *>(data);
	// A capture on an HDR display arrives as light already.
	if (!filter->effect ||
	    obs_source_get_color_space(obs_filter_get_target(filter->self), 0, nullptr) != GS_CS_SRGB ||
	    !multipliedAsValues(obs_filter_get_parent(filter->self))) {
		obs_source_skip_video_filter(filter->self);
		return;
	}
	if (!obs_source_process_filter_begin_with_color_space(filter->self, GS_RGBA, GS_CS_SRGB,
							      OBS_NO_DIRECT_RENDERING))
		return;
	gs_blend_state_push();
	gs_blend_function(GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);
	obs_source_process_filter_tech_end(filter->self, filter->effect, 0, 0, "Draw");
	gs_blend_state_pop();
}

gs_color_space getColorSpace(void *data, size_t count, const gs_color_space *preferred)
{
	auto *filter = static_cast<WindowAlpha *>(data);
	return obs_source_get_color_space(obs_filter_get_target(filter->self), count, preferred);
}

} // namespace

void registerWindowAlphaFilter()
{
	obs_source_info info = {};
	info.id = kFilterId;
	info.type = OBS_SOURCE_TYPE_FILTER;
	info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_SRGB;
	info.get_name = getName;
	info.create = create;
	info.destroy = destroy;
	info.video_render = render;
	info.video_get_color_space = getColorSpace;
	obs_register_source(&info);
}

void addWindowAlphaFilter(obs_source_t *source)
{
	if (!isSource(source, "window_capture") && !isSource(source, "game_capture"))
		return;
	obs_source_t *filter = obs_source_create_private(kFilterId, "window alpha", nullptr);
	if (!filter) {
		blog(LOG_ERROR, "[WindowAlphaFilter] not created, a see-through window will be too dark");
		return;
	}
	obs_source_filter_add(source, filter); // the source's chain keeps the only ref
	obs_source_release(filter);
}

} // namespace moxrelay
