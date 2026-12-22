// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ToxMox / MoxRelay contributors
//
// WindowAlphaFilter -- puts a see-through window's colors on the footing every other source has.
//
// Windows hands a captured window over with its colors multiplied by alpha as sRGB VALUES. Every
// filter and the sender engine work on colors multiplied by alpha as LIGHT, and once a filter has
// drawn the picture the two cannot be told apart. So the helper puts a filter of its own next to the
// source, ahead of every filter a client adds, that turns the one into the other.
//
// It is the helper's own business: no filter record, no wire id, never listed or saved.

#pragma once

#include <obs.h>

namespace moxrelay {

// Make the filter type known to libobs. Call once after obs_startup.
void registerWindowAlphaFilter();

// Add the filter to a window or game capture source; does nothing for any other type. Call before
// any other filter is added: the first one added is the one next to the source.
void addWindowAlphaFilter(obs_source_t *source);

} // namespace moxrelay
