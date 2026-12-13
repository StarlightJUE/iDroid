// SPDX-License-Identifier: GPL-3.0-or-later

#include "isa_compat.h"

#include <asm/sigcontext.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/uio.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <cstdint>
#include <cstring>

#include "log.h"
#include "vm.h"

namespace idroid::isa_compat {
namespace {

bool g_jscvt, g_address_pac, g_generic_pac, g_rcpc;
std::atomic<int> g_hwcap_state{0};
std::atomic<uint64_t> g_keep_lo{0};
std::atomic<uint64_t> g_keep_hi{0};
std::atomic_flag g_patch_lock = ATOMIC_FLAG_INIT;
std::array<uint64_t, 2> g_generic_key;

void ensure_hwcap() {
  if (g_hwcap_state.load(std::memory_order_acquire) != 0) return;
  const unsigned long hwcap = getauxval(AT_HWCAP);
  g_jscvt = !(hwcap & HWCAP_JSCVT);
  g_address_pac = !(hwcap & HWCAP_PACA);
  g_generic_pac = !(hwcap & HWCAP_PACG);
  g_rcpc = !(hwcap & HWCAP_LRCPC);
  g_hwcap_state.store(1, std::memory_order_release);
}

bool is_plain_replacement(uint32_t insn) {
  return insn == 0xD503201Fu ||                           // NOP
         insn == 0xD65F03C0u ||                           // RET
         (insn & 0xFFDFF81Fu) == 0xD61F0000u ||           // BR / BLR
         (insn & 0xFFFFFFE0u) == 0xD53BE040u ||           // mrs xN, CNTVCT_EL0
         (insn & 0x3FFFFC00u) == 0x08DFFC00u ||           // LDAR{B,H}
         (insn & 0xFFC00000u) == 0xF9400000u ||           // LDR unsigned imm
         (insn & 0xFFE00C00u) == 0xF8400000u ||           // LDUR
         (insn & 0xFFE00C00u) == 0xF8400C00u;             // LDR pre-index
}

void try_self_patch(uint64_t pc, uint32_t expected_old, uint32_t replacement) {
  if ((pc & 3u) != 0 || !vm::range_in_guest(pc, sizeof(uint32_t))) return;
  const uint64_t klo = g_keep_lo.load(std::memory_order_relaxed);
  const uint64_t khi = g_keep_hi.load(std::memory_order_relaxed);
  if (klo < khi && pc >= klo && pc < khi) return;

  while (g_patch_lock.test_and_set(std::memory_order_acquire)) {}
  auto* target = reinterpret_cast<uint32_t*>(pc);
  if (__atomic_load_n(target, __ATOMIC_RELAXED) == expected_old) {
    const uint64_t page = vm::round_down(pc);
    void* at = reinterpret_cast<void*>(page);
    if (mprotect(at, vm::kPage, PROT_READ | PROT_WRITE | PROT_EXEC) == 0) {
      __atomic_store_n(target, replacement, __ATOMIC_RELEASE);
      __builtin___clear_cache(reinterpret_cast<char*>(pc),
                              reinterpret_cast<char*>(pc + sizeof(uint32_t)));
      mprotect(at, vm::kPage, PROT_READ | PROT_EXEC);
    }
  }
  g_patch_lock.clear(std::memory_order_release);
}

fpsimd_context* fp_context(mcontext_t& m) {
  auto* p = m.__reserved;
  auto* end = p + sizeof m.__reserved;
  while (static_cast<size_t>(end - p) >= sizeof(_aarch64_ctx)) {
    auto* header = reinterpret_cast<_aarch64_ctx*>(p);
    if (header->size < sizeof *header || (header->size & 15) || header->size > end - p)
      break;
    if (header->magic == FPSIMD_MAGIC && header->size == sizeof(fpsimd_context))
      return reinterpret_cast<fpsimd_context*>(p);
    p += header->size;
  }
  return nullptr;
}

// FJCVTZS truncates toward zero modulo 2^32. The Z flag records whether the
// signed conversion was exact, with negative zero treated as inexact.
bool jscvt(mcontext_t& m, uint32_t insn) {
  auto* fp = fp_context(m);
  if (!fp || (fp->fpcr & 3)) return false;  // Alternate FP modes (AH/FIZ).
  const uint64_t bits = fp->vregs[(insn >> 5) & 31];
  const unsigned exponent = (bits >> 52) & 0x7ff;
  const uint64_t fraction = bits & ((1ull << 52) - 1);
  const bool negative = bits >> 63;
  constexpr uint32_t kInvalid = 1u, kInexact = 1u << 4, kInputDenormal = 1u << 7;
  uint32_t result = 0, exception = 0;
  bool exact = bits == 0;

  if (exponent == 0x7ff) {
    exception = kInvalid;
  } else if (exponent < 1023) {
    if (exponent || fraction)
      exception = exponent == 0 && (fp->fpcr & (1u << 24)) ? kInputDenormal : kInexact;
  } else {
    const unsigned shift = exponent - 1023;
    const uint64_t significand = (1ull << 52) | fraction;
    uint64_t magnitude = 0;
    bool integral = true;
    if (shift < 52) {
      const unsigned right = 52 - shift;
      magnitude = significand >> right;
      integral = (significand & ((1ull << right) - 1)) == 0;
    } else if (shift < 84) {
      magnitude = significand << (shift - 52);
    }
    result = static_cast<uint32_t>(negative ? 0 - magnitude : magnitude);
    const bool in_range = shift <= 31 && magnitude <= (negative ? 0x80000000ull : 0x7fffffffull);
    exception = !in_range ? kInvalid : !integral ? kInexact : 0;
    exact = exception == 0;
  }
  if (fp->fpcr & (exception << 8)) return false;  // Trapping FP exceptions.
  fp->fpsr |= exception;
  if ((insn & 31) != 31) m.regs[insn & 31] = result;
  m.pstate = (m.pstate & ~0xf0000000ull) | (exact ? 1ull << 30 : 0);
  m.pc += 4;
  return true;
}

// Software PACGA yields a keyed 32-bit code in the upper half of the result.
// Keep the key across guest forks so related processes compute the same code.
uint64_t generic_code(uint64_t pointer, uint64_t modifier) {
  const auto [k0, k1] = g_generic_key;
  uint64_t v0 = 0x736f6d6570736575ull ^ k0;
  uint64_t v1 = 0x646f72616e646f6dull ^ k1;
  uint64_t v2 = 0x6c7967656e657261ull ^ k0;
  uint64_t v3 = 0x7465646279746573ull ^ k1;
  // SipHash-2-4 over the two 64-bit operands.
  const auto round = [&] {
    v0 += v1;
    v1 = std::rotl(v1, 13) ^ v0;
    v0 = std::rotl(v0, 32);
    v2 += v3;
    v3 = std::rotl(v3, 16) ^ v2;
    v0 += v3;
    v3 = std::rotl(v3, 21) ^ v0;
    v2 += v1;
    v1 = std::rotl(v1, 17) ^ v2;
    v2 = std::rotl(v2, 32);
  };
  for (const uint64_t word : {pointer, modifier, uint64_t{16} << 56}) {
    v3 ^= word;
    round();
    round();
    v0 ^= word;
  }
  v2 ^= 0xff;
  for (unsigned i = 0; i < 4; ++i) round();
  return (v0 ^ v1 ^ v2 ^ v3) & 0xffffffff00000000ull;
}

// The cache already contains unsigned addresses and ikernel disables guest
// address-authentication keys on hosts that implement them. The shared cache's
// authenticated branches, PAC/AUT, XPACD and most LDRAA are rewritten to plain forms when
// it is prepared, and XPACI and the stubs' BRAA where fwprep ran on a host without PAuth
// (tools/fwprep/cache.go: rewriteCode); what reaches here is the LDRAA whose offset no LDR
// takes, corecrypto, and code outside the cache (dyld, the programs).
bool address_pac(mcontext_t& m, uint32_t insn) {
  const uint32_t op = insn & 0xffffe000u;
  const uint32_t unary = insn & 0xffffffe0u;
  if (op == 0xdac10000u || (op == 0xdac12000u && ((insn >> 5) & 31) == 31) ||
      unary == 0xdac143e0u || unary == 0xdac147e0u) {
    m.pc += 4;  // PAC/AUT, their zero-modifier variants, and XPAC.
    return true;
  }

  const uint32_t branch = insn & 0xffdff800u;
  const bool reg_branch = branch == 0xd71f0800u ||
      (branch == 0xd61f0800u && (insn & 31) == 31);
  const bool ret = insn == 0xd65f0bffu || insn == 0xd65f0fffu;
  if (reg_branch || ret) {
    const unsigned reg = ret ? 30 : (insn >> 5) & 31;
    if (reg == 31) return false;
    const uint64_t target = m.regs[reg];
    if ((target & 3) || !vm::range_in_guest(target, 4)) return false;
    if (!ret && (insn & (1u << 21))) m.regs[30] = m.pc + 4;
    m.pc = target;
    return true;
  }

  if ((insn & 0xff200400u) != 0xf8200400u) return false;  // LDRAA/LDRAB.
  const unsigned rn = (insn >> 5) & 31;
  const unsigned rt = insn & 31;
  const bool write_back = insn & (1u << 11);
  if (write_back && rn == rt && rn != 31) return false;
  if (rn == 31 && (m.sp & 15)) return false;
  const int imm = static_cast<int>((insn >> 12) & 0x1ff) - static_cast<int>((insn >> 13) & 0x200);
  const uint64_t addr = (rn == 31 ? m.sp : m.regs[rn]) + imm * 8;
  uint64_t value;
  if (!vm::range_in_guest(addr, sizeof value)) return false;
  iovec local{&value, sizeof value};
  iovec remote{reinterpret_cast<void*>(addr), sizeof value};
  // A bad guest operand should fail without faulting in the host signal handler.
  const int saved_errno = errno;
  const auto bytes = process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
  errno = saved_errno;
  if (bytes != sizeof value) return false;
  if (rt != 31) m.regs[rt] = value;
  if (write_back) {
    if (rn == 31) m.sp = addr;
    else m.regs[rn] = addr;
  }
  m.pc += 4;
  return true;
}

// LDAPR{B,H}: a load-acquire, done as LDAR's stronger one. The shared cache's are LDAR
// already where fwprep ran on a host without RCpc (tools/fwprep/cache.go); this is for the
// rest (corecrypto, dyld, the programs).
bool ldapr(mcontext_t& m, uint32_t insn) {
  const unsigned size = 1u << (insn >> 30);
  const unsigned rn = (insn >> 5) & 31;
  const unsigned rt = insn & 31;
  const uint64_t addr = rn == 31 ? m.sp : m.regs[rn];
  // What the hardware would fault on faults here too: unaligned, or not readable (looked at
  // without touching it, so as not to fault in the signal handler).
  if ((addr & (size - 1)) || !vm::range_in_guest(addr, size)) return false;
  uint64_t probe;
  iovec local{&probe, size};
  iovec remote{reinterpret_cast<void*>(addr), size};
  const int saved_errno = errno;
  const auto bytes = process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
  errno = saved_errno;
  if (bytes != static_cast<ssize_t>(size)) return false;
  uint64_t value;
  switch (size) {
    case 1: value = __atomic_load_n(reinterpret_cast<uint8_t*>(addr), __ATOMIC_ACQUIRE); break;
    case 2: value = __atomic_load_n(reinterpret_cast<uint16_t*>(addr), __ATOMIC_ACQUIRE); break;
    case 4: value = __atomic_load_n(reinterpret_cast<uint32_t*>(addr), __ATOMIC_ACQUIRE); break;
    default: value = __atomic_load_n(reinterpret_cast<uint64_t*>(addr), __ATOMIC_ACQUIRE); break;
  }
  if (rt != 31) m.regs[rt] = value;
  m.pc += 4;
  return true;
}

}  // namespace

void init() {
  ensure_hwcap();
  if (g_generic_pac && getrandom(g_generic_key.data(), sizeof g_generic_key, 0) != sizeof g_generic_key)
    fatal("cannot initialize software PACGA key");
  if (g_jscvt || g_address_pac || g_generic_pac || g_rcpc)
    ILOG(kLoad, "software ARM64 instructions:%s%s%s%s", g_jscvt ? " JSCVT" : "",
         g_address_pac ? " address PAuth" : "", g_generic_pac ? " PACGA" : "", g_rcpc ? " RCpc" : "");
}

void set_keep_range(uint64_t lo, uint64_t hi) {
  g_keep_lo.store(lo, std::memory_order_relaxed);
  g_keep_hi.store(hi, std::memory_order_release);
}

uint32_t plain_instruction(uint32_t insn) {
  ensure_hwcap();
  if ((insn & 0xFFFFFFE0u) == 0xD53BE020u) {
    return 0xD53BE040u | (insn & 31u);  // mrs xN, CNTPCT_EL0 -> CNTVCT_EL0
  }
  if (g_address_pac) {
    if (insn == 0xD65F0BFFu || insn == 0xD65F0FFFu) return 0xD65F03C0u;  // RETAA/RETAB -> RET
    const uint32_t branch = insn & 0xFFDFF800u;
    if (branch == 0xD71F0800u || (branch == 0xD61F0800u && (insn & 31u) == 31u)) {
      return 0xD61F0000u | (insn & (1u << 21)) | (insn & (31u << 5));  // BR/BLR
    }
    const uint32_t op = insn & 0xFFFFE000u;
    const uint32_t unary = insn & 0xFFFFFFE0u;
    if (op == 0xDAC10000u || (op == 0xDAC12000u && ((insn >> 5) & 31u) == 31u) ||
        unary == 0xDAC147E0u || unary == 0xDAC143E0u) {
      return 0xD503201Fu;  // PAC/AUT/XPACD/XPACI -> NOP
    }
    if ((insn & 0xFF200400u) == 0xF8200400u) {
      const uint32_t rn = (insn >> 5) & 31u;
      const uint32_t rt = insn & 31u;
      const int32_t off = (static_cast<int32_t>((insn >> 12) & 0x1FFu) -
                           static_cast<int32_t>((insn >> 13) & 0x200u)) * 8;
      if (insn & (1u << 11)) {
        if (rn != rt && off >= -256 && off <= 255)
          return 0xF8400C00u | ((static_cast<uint32_t>(off) & 0x1FFu) << 12) | (rn << 5) | rt;
      } else if (off >= 0) {
        return 0xF9400000u | (static_cast<uint32_t>(off / 8) << 10) | (rn << 5) | rt;
      } else if (off >= -256) {
        return 0xF8400000u | ((static_cast<uint32_t>(off) & 0x1FFu) << 12) | (rn << 5) | rt;
      }
    }
  }
  if (g_rcpc && (insn & 0x3FFFFC00u) == 0x38BFC000u) {
    return 0x08DFFC00u | (insn & 0xC00003FFu);  // LDAPR{B,H} -> LDAR{B,H}
  }
  return 0;
}

// The host lets a guest read these counters only where its kernel enables them at EL0 (CNTKCTL_EL1),
// and Android leaves the physical counter off: a guest that times its frames reads CNTPCT_EL0 and
// takes SIGILL. Both counters count the same ticks at the same rate, so the physical one answers
// with the virtual one's reading, and CNTFRQ_EL0 with the host's rate.
static uint64_t host_counter() {
  uint64_t v;
  asm volatile("isb; mrs %0, cntvct_el0" : "=r"(v));
  return v;
}

static uint64_t host_frequency() {
  uint64_t f;
  asm volatile("mrs %0, cntfrq_el0" : "=r"(f));
  return f;
}

bool emulate(ucontext_t* uc) {
  auto& m = uc->uc_mcontext;
  uint32_t insn;
  memcpy(&insn, reinterpret_cast<void*>(m.pc), sizeof insn);
  if (const uint32_t plain = plain_instruction(insn)) {
    try_self_patch(m.pc, insn, plain);
  }
  // Before the feature flags: a host that has all of JSCVT, PAuth and RCpc still traps these.
  const uint32_t op = insn & 0xffffffe0u;
  if (op == 0xd53be000u ||  // mrs xN, CNTFRQ_EL0
      op == 0xd53be020u ||  // mrs xN, CNTPCT_EL0
      op == 0xd53be040u) {  // mrs xN, CNTVCT_EL0
    const unsigned rt = insn & 31;
    if (rt != 31) m.regs[rt] = op == 0xd53be000u ? host_frequency() : host_counter();
    m.pc += 4;
    return true;
  }
  if (g_jscvt && (insn & 0xfffffc00u) == 0x1e7e0000u)
    return jscvt(m, insn);
  if (g_generic_pac && (insn & 0xffe0fc00u) == 0x9ac03000u) {
    const unsigned rd = insn & 31;
    const unsigned rn = (insn >> 5) & 31;
    const unsigned rm = (insn >> 16) & 31;
    if (rd != 31) m.regs[rd] = generic_code(rn == 31 ? 0 : m.regs[rn], rm == 31 ? m.sp : m.regs[rm]);
    m.pc += 4;
    return true;
  }
  if (g_rcpc && (insn & 0x3ffffc00u) == 0x38bfc000u)
    return ldapr(m, insn);
  if (g_address_pac && address_pac(m, insn))
    return true;
  if (is_plain_replacement(insn)) {
    // Another thread patched this word in D-cache while our I-cache still held the trap.
    __builtin___clear_cache(reinterpret_cast<char*>(m.pc),
                            reinterpret_cast<char*>(m.pc + sizeof(uint32_t)));
    asm volatile("isb");
    return true;
  }
  return false;
}

}  // namespace idroid::isa_compat
