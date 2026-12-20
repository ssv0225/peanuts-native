// Is [addr32, addr32+len) mapped inside the AArch32 guest window?
//
// The window is one PROT_NONE reservation with regions committed inside it (TLS, aux, host mirror, the main stack's
// first 4 MiB, the heap, and whatever the guest maps itself). The guard gaps between those regions are inside
// [ARM32_GUEST_MIN, ARM32_GUEST_TOP), so a bounds test alone accepts an address the host cannot read, and the host
// then faults on a guest's bad pointer instead of reporting it.
//
// This asks the kernel. It is used where the host takes a guest pointer from a calling convention (SendSyncRequest's
// buffer, the Break diagnostics), never on the interpreter path: the translator's own loads use arm32_ptr and the
// guest's faults stay the guest's.
#include "arm32.h"
#include <stdio.h>

int arm32_range_is_mapped(uint32_t addr32, uint64_t len) {
    if (!len) return 1;                                  // asks for nothing
    if (!addr32 || !g_guest32_base) return 0;            // null, or no window yet: nothing to read
    uint64_t lo = (uint64_t)addr32, hi = lo + len;       // 64-bit: a length that overruns 4 GiB falls outside every mapping
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return 1;                                    // no maps to consult (not Linux): do not turn a diagnostic limit into a refusal
    char line[512];
    int ok = 0;
    const uint64_t base = (uintptr_t)g_guest32_base;
    while (fgets(line, sizeof line, f)) {
        unsigned long a = 0, b = 0;
        char perm[8] = {0};
        if (sscanf(line, "%lx-%lx %7s", &a, &b, perm) != 3) continue;
        if (perm[0] != 'r') continue;                    // must be readable: PROT_NONE and write-only pages fault on a read
        if ((uint64_t)a < base || (uint64_t)b > base + 0x100000000ULL) continue;   // not part of the guest window
        uint64_t ga = (uint64_t)a - base, gb = (uint64_t)b - base;
        if (ga <= lo && hi <= gb) { ok = 1; break; }     // one mapping holds the whole range
    }
    fclose(f);
    return ok;
}