/**
 * @file src/compat/moonlight.h
 * @brief Import Moonlight's internal C declarations with C++ atomic support.
 */
#pragma once

// standard includes
// C++23's compatibility header defines atomic types using C++ templates. Load it before the C linkage block.
#include <stdatomic.h>

// lib includes
extern "C" {
#include <moonlight-common-c/src/Limelight-internal.h>
}

// Productivity protocol extensions are opt-in per streaming session.
#ifndef LI_FF_CLIPBOARD_V1
  #define LI_FF_CLIPBOARD_V1 0x04
#endif
#ifndef LI_FF_COMBINED_DISPLAY_V1
  #define LI_FF_COMBINED_DISPLAY_V1 0x08
#endif
#ifndef ML_FF_CLIPBOARD_V1
  #define ML_FF_CLIPBOARD_V1 0x04
#endif
#ifndef ML_FF_COMBINED_DISPLAY_V1
  #define ML_FF_COMBINED_DISPLAY_V1 0x08
#endif

inline constexpr const char *MOONLIGHT_COMBINED_DISPLAY_NAME = "*/*moonlight-combined*";
