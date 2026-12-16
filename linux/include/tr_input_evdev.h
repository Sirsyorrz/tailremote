#pragma once

#include <stdint.h>

/* KeyboardEvent.code to Linux evdev keycode, 0 when unmapped. */
uint32_t tr_input_dom_code_to_evdev(const char *code);
