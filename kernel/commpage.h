// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once
#include <cstdint>

namespace idroid::commpage {
// Maps and fills both commpages. Call after vm::reserve_all().
void install();
// mach_timebase_info: ticks * numer / denom = nanoseconds.
extern uint64_t g_timebase_numer, g_timebase_denom;
// mach_absolute_time()'s ticks a second, before install() too. What gives the guest a clock of
// its own must answer with that one's rate here: loader.cpp's set_counter_rate() goes by it.
uint64_t frequency();
}  // namespace idroid::commpage
