#pragma once

#include <stdbool.h>

void tr_capture_wake_dpms(void);

/* Holds org.freedesktop.ScreenSaver and PowerManagement inhibitions while active. */
void tr_kde_set_inhibit(bool active);
