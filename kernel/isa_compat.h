// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <sys/ucontext.h>

namespace idroid::isa_compat {

void init();
bool emulate(ucontext_t* uc);
// Returns the equivalent plain ARM64 instruction if `insn` is safe to rewrite
// unconditionally (e.g. CNTPCT_EL0 -> CNTVCT_EL0, or PAuth/RCpc instructions on a
// host lacking those extensions), or 0 otherwise.
uint32_t plain_instruction(uint32_t insn);
// Marks an executable address range [lo, hi) that must never be modified at runtime
// (used for /usr/lib/system/libcorecrypto.dylib whose FIPS check hashes __TEXT).
void set_keep_range(uint64_t lo, uint64_t hi);

}  // namespace idroid::isa_compat
