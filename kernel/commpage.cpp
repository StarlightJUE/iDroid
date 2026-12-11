// SPDX-License-Identifier: GPL-3.0-or-later

// The commpages: the read-write one at 0xFFFFFC000 and the read-only one at 0xFFFFF4000
// (layout version 1). Offsets from xnu osfmk/arm/cpu_capabilities.h.
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/sysinfo.h>
#include <unistd.h>

#include <cstring>
#include <initializer_list>
#include <ctime>

#include "commpage.h"
#include "log.h"
#include "vm.h"

namespace idroid::commpage {
namespace {

template <typename T>
void put(uint8_t* page, uint32_t off, T v) {
  memcpy(page + off, &v, sizeof v);
}

uint64_t cntfrq() {
  uint64_t f;
  asm volatile("mrs %0, cntfrq_el0" : "=r"(f));
  return f;
}

uint64_t cntvct() {
  uint64_t v;
  asm volatile("isb; mrs %0, cntvct_el0" : "=r"(v));
  return v;
}

// Host HWCAPs -> Darwin cpu_capabilities64.
uint64_t capabilities(int ncpu) {
  unsigned long hw = getauxval(AT_HWCAP), hw2 = getauxval(AT_HWCAP2);
  uint64_t c = 0x100 /*AdvSIMD*/ | 0x400 /*Vfp*/ | 0x1000 /*Event*/ | 0x2000 /*FMA*/ |
               0x20 /*Cache64*/ | 0x80 /*FastThreadLocalStorage*/ | 0x800 /*UCNormalMemory*/;
  c |= static_cast<uint64_t>(ncpu & 0xFF) << 16;
  if (ncpu == 1) c |= 0x8000;
  if (hw & HWCAP_FPHP) c |= 0x8;                    // FP16
  if (hw & HWCAP_ASIMDHP) c |= 0x200;               // AdvSIMD HPFPCvt
  if (hw & HWCAP_ASIMDFHM) c |= 0x4000;             // FHM
  if (hw & HWCAP_AES) c |= 0x01000000;              // ARMv8 crypto
  if (hw & HWCAP_ATOMICS) c |= 0x02000000;          // LSE
  if (hw & HWCAP_CRC32) c |= 0x04000000;
  if (hw & HWCAP_SHA512) c |= 0x80000000ull;
  if (hw & HWCAP_SHA3) c |= 0x100000000ull;
  if (hw & HWCAP_FCMA) c |= 0x200000000ull;
  if (hw & HWCAP_FLAGM) c |= 0x10000000000ull;
  if (hw2 & HWCAP2_FLAGM2) c |= 0x20000000000ull;
  if (hw & HWCAP_ASIMDDP) c |= 0x40000000000ull;   // DotProd
  if (hw & HWCAP_ASIMDRDM) c |= 0x80000000000ull;
  if (hw & HWCAP_SB) c |= 0x200000000000ull;
  if (hw2 & HWCAP2_FRINT) c |= 0x400000000000ull;
  if (hw & HWCAP_LRCPC) c |= 0x1000000000000ull;
  if (hw & HWCAP_ILRCPC) c |= 0x2000000000000ull;
  if (hw & HWCAP_JSCVT) c |= 0x4000000000000ull;
  if (hw & HWCAP_PACA) c |= 0x8000000000000ull;    // instructions exist; keys are off
  if (hw & HWCAP_DCPOP) c |= 0x10000000000000ull;
  if (hw2 & HWCAP2_DCPODP) c |= 0x20000000000000ull;
  if (hw & HWCAP_USCAT) c |= 0x40000000000000ull;  // LSE2
  if (hw & HWCAP_DIT) c |= 0x200000000000000ull;
  // Never: SME/SME2 (Apple's ABI for them is not the host's), AMX, TPRO.
  return c;
}

}  // namespace

uint64_t g_timebase_numer = 1, g_timebase_denom = 1;

uint64_t frequency() { return cntfrq(); }

void install() {
  for (uint64_t addr : {vm::kCommpage, vm::kCommpageRo}) {
    if (mmap(reinterpret_cast<void*>(addr), vm::kPage, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
      fatal("commpage map failed");
    vm::mark(addr, vm::kPage, true);
  }
  auto* rw = reinterpret_cast<uint8_t*>(vm::kCommpage);
  auto* ro = reinterpret_cast<uint8_t*>(vm::kCommpageRo);
  int ncpu = static_cast<int>(sysconf(_SC_NPROCESSORS_CONF));
  uint64_t caps = capabilities(ncpu);
  struct sysinfo si;
  sysinfo(&si);
  uint64_t mem = static_cast<uint64_t>(si.totalram) * si.mem_unit;

  for (uint8_t* p : {rw, ro}) {
    memcpy(p + 0x000, "commpage 64-bit\0", 16);
    put<uint64_t>(p, 0x010, caps);
    put<uint16_t>(p, 0x01E, 3);                        // _COMM_PAGE_THIS_VERSION
    put<uint32_t>(p, 0x020, static_cast<uint32_t>(caps));
    put<uint8_t>(p, 0x022, static_cast<uint8_t>(ncpu));
    put<uint8_t>(p, 0x024, 14);                        // user page shift 32
    put<uint8_t>(p, 0x025, 14);                        // user page shift 64
    put<uint16_t>(p, 0x026, 64);                       // cache line
    put<uint8_t>(p, 0x02F, 1);                         // clusters
    put<uint8_t>(p, 0x034, static_cast<uint8_t>(ncpu));
    put<uint8_t>(p, 0x035, static_cast<uint8_t>(ncpu));
    put<uint8_t>(p, 0x036, static_cast<uint8_t>(ncpu));
    put<uint8_t>(p, 0x037, 14);                        // kernel page shift
    put<uint64_t>(p, 0x038, mem);
    put<uint32_t>(p, 0x080, 0xda33d83d);               // CPUFAMILY_ARM_BLIZZARD_AVALANCHE (A15)
    put<uint32_t>(p, 0x084, 0);                        // dev firmware: no
  }
  // mach_absolute_time() = CNTVCT + offset, in CNTVCT ticks; mach_timebase_info
  // gives the ratio to nanoseconds. The offset makes absolute time start near zero,
  // as after a boot.
  uint64_t f = frequency();
  uint64_t a = 1000000000ull, b = f;
  while (b) { uint64_t t = a % b; a = b; b = t; }
  g_timebase_numer = 1000000000ull / a;
  g_timebase_denom = f / a;
  // One offset for every process (fork inherits it): absolute time is system-wide.
  static uint64_t s_offset = static_cast<uint64_t>(-static_cast<int64_t>(cntvct())) + f;
  put<uint64_t>(rw, 0x088, s_offset);
  put<uint8_t>(rw, 0x090, 1);                          // USER_TIMEBASE_SPEC: isb; mrs cntvct
  put<uint8_t>(rw, 0x091, 0);                          // no continuous hw clock
  put<uint64_t>(rw, 0x098, 0);                         // continuous == absolute (no sleep)
  struct timespec now;
  clock_gettime(CLOCK_REALTIME, &now);
  put<uint64_t>(rw, 0x0A0, static_cast<uint64_t>(now.tv_sec) * 1000000 + now.tv_nsec / 1000 - 1000000);
  put<uint8_t>(rw, 0x0C8, 0);                          // no approximate time
  mprotect(ro, vm::kPage, PROT_READ);
  mprotect(rw, vm::kPage, PROT_READ);  // the guest only reads it; the kernel remaps to write
  ILOG(kLoad, "commpage caps %#llx ncpu %d mem %llu timebase %llu/%llu",
       (unsigned long long)caps, ncpu, (unsigned long long)mem,
       (unsigned long long)g_timebase_numer, (unsigned long long)g_timebase_denom);
}

}  // namespace idroid::commpage
