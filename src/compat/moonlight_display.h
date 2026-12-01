/**
 * @file src/compat/moonlight_display.h
 * @brief Combined-display selection constants without Moonlight's networking headers.
 */
#pragma once

// Keep this independent of Limelight-internal.h: its Windows socket headers
// redefine errno identifiers such as EAGAIN, which codec users also need.
inline constexpr const char *MOONLIGHT_COMBINED_DISPLAY_NAME = "*/*moonlight-combined*";
