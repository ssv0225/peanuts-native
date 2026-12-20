// arm32_ptr_checked and arm32_range_is_mapped: the host must not dereference a guest pointer inside the guest window
// that nothing mapped. The window is reserved PROT_NONE and only some regions are committed, so the guard gaps inside
// it (the one beside a committed stack, and the per-thread stacks the guest maps itself) lie between ARM32_GUEST_MIN
// and ARM32_GUEST_TOP and pass a plain bounds test.
//
// Galaxy showed both halves of this: a Break from a thread whose sp sat at the top of its committed stack walked into
// the guard while printing the abort's backtrace (SEGV_ACCERR at guest +0x2d6b5000, reported to the player as a crash).
//
// The function is the production one: the Makefile target compiles ../arm32_range.c beside this file, so the test
// exercises the real source and not a copy. That file reads g_guest32_base, the host's guest window.
#include "../arm32.h"
#include <stdio.h>
#include <sys/mman.h>

uint8_t *g_guest32_base;   // the window arm32_range.c asks about

// arm32_log_unmapped lives beside the host's SVC adapter; here it records that a refusal was reported.
static int logged;
void arm32_log_unmapped(uint32_t addr32, uint64_t len, const char *what) { (void)addr32; (void)len; (void)what; logged++; }

static int checks, fails;
#define CHECK(c, msg) do { checks++; if (!(c)) { fails++; fprintf(stderr, "FAIL: %s (line %d)\n", msg, __LINE__); } } while (0)

int main(void) {
    uint8_t *win = mmap(NULL, 0x100010000ULL, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    CHECK(win != MAP_FAILED, "reserve the guest window");
    if (win == MAP_FAILED) return 1;
    g_guest32_base = win;

    // A committed run with a PROT_NONE guard right after it, as the layout's regions have.
    const uint32_t lo = 0x2d6a5000u, guard = 0x2d6b5000u;   // Galaxy's guard starts exactly at +0x2d6b5000
    CHECK(mprotect(win + lo, 0x10000, PROT_READ | PROT_WRITE) == 0, "commit a run below the guard");

    CHECK(arm32_range_is_mapped(lo, 4), "a committed word is mapped");
    CHECK(arm32_range_is_mapped(lo, 0x10000), "a committed page run is mapped");
    CHECK(!arm32_range_is_mapped(guard, 4), "the guard page past the run is not mapped");
    CHECK(!arm32_range_is_mapped(lo + 0x10000 - 4, 8), "a range running into the guard is refused");
    CHECK(!arm32_range_is_mapped(0x00400000u, 4), "an uncommitted part of the window is not mapped");
    CHECK(!arm32_range_is_mapped(0x30000000u, 4), "a far offset inside the window is not mapped");
    CHECK(!arm32_range_is_mapped(0, 4), "a null guest pointer is refused");
    CHECK(arm32_range_is_mapped(lo, 0), "a zero length asks for nothing");

    // The conversion: mapped gives the window address, unmapped gives NULL, never a bad pointer.
    CHECK(arm32_ptr_checked(lo, 4, "test") == (void *)(win + lo), "a mapped pointer converts");
    CHECK(logged == 0, "a mapped pointer is not reported");
    CHECK(arm32_ptr_checked(guard, 4, "test") == NULL, "a guard pointer is refused, not converted");
    CHECK(logged == 1, "the refusal is reported, once per bad pointer");

    munmap(win, 0x100010000ULL);
    printf("%s: %d checks, %d failed\n", fails ? "FAILED" : "PASS", checks, fails);
    return fails ? 1 : 0;
}