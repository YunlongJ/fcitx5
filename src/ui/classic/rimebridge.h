/*
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#ifndef _FCITX_RIMEBRIDGE_H_
#define _FCITX_RIMEBRIDGE_H_

#include <string>
#include <fcitx/addoninstance.h>
#include <fcitx/inputcontext.h>

// Global index of the highlighted rime candidate, or -1.
FCITX_ADDON_DECLARE_FUNCTION(RimeEngine, globalCursor, int(InputContext *));
// Highlight a rime candidate by global index without committing.
FCITX_ADDON_DECLARE_FUNCTION(RimeEngine, highlightCandidate,
                             bool(InputContext *, int));
// Identity of the current composition, stable while moving the highlight.
FCITX_ADDON_DECLARE_FUNCTION(RimeEngine, compositionKey,
                             std::string(InputContext *));
FCITX_ADDON_DECLARE_FUNCTION(RimeEngine, toggleAsciiMode, bool(InputContext *));

#endif
