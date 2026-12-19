// program_test: a multi-program application's programs, each a .nup of its own (nximport_set_program), with no game data: one base NSP whose CNMT lists
// three Program records, program indices 1, 0, 2 in that order (a record's order is not its index: Hotline Miami Collection lists a game before its picker).
#define _GNU_SOURCE
#include "nximport.h"
#include "nsp_fixture.h"
#include <unistd.h>

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
static const uint64_t TID = 0x0100FACE00C0C000ull;
enum { NP = 3 };

// The base: NP program NCAs (an ExeFS with main and main.npdm, a small RomFS) and one meta NCA whose CNMT has a Program record per program index
static void multi(const FxKeys *k, const char *path, char builds[NP][33]) {
    static const int order[NP] = { 1, 0, 2 };
    FxBuf nca[NP], cnmt = {0}, mb = {0}, pfs = {0}; FxNca n[NP], meta; FxEnt e[NP + 1]; char hex[33];
    uint8_t h[0x20] = {0}, ext[0x10] = {0}, rec[NP][0x38];
    for (int i = 0; i < NP; i++) {
        FxFile f[2]; FxBuf img = {0}; uint8_t build[32]; memset(f, 0, sizeof f); memset(&n[i], 0, sizeof n[i]); memset(&nca[i], 0, sizeof nca[i]); memset(rec[i], 0, 0x38);
        for (int q = 0; q < 2; q++) { snprintf(f[q].path, sizeof f[q].path, "program%d/file%d.bin", i, q); f[q].size = 1000 + 37 * (uint64_t)(i * 2 + q); f[q].data = fx_bytes((size_t)f[q].size); f[q].base = -1; }
        fx_romfs(f, 2, &img);
        fx_exefs(&n[i].sec[0], build); fx_hex(builds[i], build, 16);
        FxSec *S = &n[i].sec[1]; S->present = 1; S->fs_type = NX_FS_ROMFS; S->crypt = 3; S->data_off = FX_HASH;
        { uint8_t *hash = fx_bytes(FX_HASH); fx_put(&S->body, hash, FX_HASH); free(hash); }
        fx_put(&S->body, img.p, img.n); fx_hash_sec(S);
        n[i].title_id = TID + (uint64_t)i; fx_fill(n[i].key, 16);
        fx_nca(k, &n[i], &nca[i]);
        { uint8_t sha[32]; nx_sha256(nca[i].p, nca[i].n, sha); memcpy(n[i].id, sha, 16); memcpy(rec[i], sha, 32); }
        memcpy(rec[i] + 0x20, n[i].id, 16); for (int q = 0; q < 6; q++) rec[i][0x30 + q] = (uint8_t)((uint64_t)nca[i].n >> (8 * q));
        rec[i][0x36] = 1; rec[i][0x37] = (uint8_t)i;   // a Program record, of program index i
        free(img.p); for (int q = 0; q < 2; q++) free((void *)f[q].data);
    }
    fx_w64(h, TID); fx_w32(h + 8, 0); h[0xC] = 0x80; fx_w16(h + 0xE, sizeof ext); fx_w16(h + 0x10, NP);
    fx_put(&cnmt, h, sizeof h); fx_put(&cnmt, ext, sizeof ext);
    for (int i = 0; i < NP; i++) fx_put(&cnmt, rec[order[i]], 0x38);
    memset(&meta, 0, sizeof meta); meta.content_type = 1; meta.title_id = TID; fx_fill(meta.key, 16);
    meta.sec[0].present = 1; meta.sec[0].fs_type = NX_FS_PFS0; meta.sec[0].crypt = 3; meta.sec[0].data_off = 0x200;
    { uint8_t *hash = fx_bytes(0x200); fx_put(&meta.sec[0].body, hash, 0x200); free(hash);
      FxEnt ce; snprintf(ce.name, sizeof ce.name, "Application_%016llx.cnmt", (unsigned long long)TID); ce.p = cnmt.p; ce.n = cnmt.n;
      fx_fs0(&ce, 1, 0, &meta.sec[0].body); fx_hash_sec(&meta.sec[0]); }
    fx_nca(k, &meta, &mb);
    { uint8_t sha[32]; nx_sha256(mb.p, mb.n, sha); memcpy(meta.id, sha, 16); }
    for (int i = 0; i < NP; i++) { fx_hex(hex, n[i].id, 16); snprintf(e[i].name, sizeof e[i].name, "%s.nca", hex); e[i].p = nca[i].p; e[i].n = nca[i].n; }
    fx_hex(hex, meta.id, 16); snprintf(e[NP].name, sizeof e[NP].name, "%s.cnmt.nca", hex); e[NP].p = mb.p; e[NP].n = mb.n;
    fx_fs0(e, NP + 1, 0, &pfs); fx_write(path, pfs.p, pfs.n);
    for (int i = 0; i < NP; i++) { free(nca[i].p); free(n[i].sec[0].body.p); free(n[i].sec[1].body.p); }
    free(cnmt.p); free(mb.p); free(pfs.p); free(meta.sec[0].body.p);
}

// main's build ID (first 16 bytes, hex) in a .nup's base package, "" when it cannot be read
static const char *build_in(const char *nup, const char *dir, const char *main);
static const char *build_of(const char *nup, const char *dir) { return build_in(nup, dir, "base/exefs/main"); }
// PEANUTS: the same of any package's main (program/<n>/base/exefs/main: the program n packages of one .nup, android/NUP.md Programs)
static const char *build_in(const char *nup, const char *dir, const char *main) {
    static char out[33]; char f[500]; uint8_t b[0x60]; out[0] = 0;
    snprintf(f, sizeof f, "%s/main.out", dir);
    if (nximport_nup_extract(nup, main, f)) return out;
    FILE *fp = fopen(f, "rb"); if (!fp) return out;
    if (fread(b, 1, sizeof b, fp) == sizeof b) fx_hex(out, b + 0x40, 16);
    fclose(fp); unlink(f); return out;
}

int main(void) {
    const char *td = getenv("TMPDIR"); char dir[400], keys[500], nsp[500], nup[500], tid[17], builds[NP][33]; FxKeys k;
    snprintf(dir, sizeof dir, "%s/program_test-XXXXXX", td && *td ? td : "/tmp");
    if (!mkdtemp(dir)) { perror(dir); return 2; }
    snprintf(keys, sizeof keys, "%s/prod.keys", dir); fx_keys_make(&k, keys);
    if (nximport_keys(keys)) { printf("the fixture's keys do not load: %s\n", nximport_last_error()); return 2; }
    snprintf(nsp, sizeof nsp, "%s/multi.nsp", dir); snprintf(nup, sizeof nup, "%s/out.nup", dir); snprintf(tid, sizeof tid, "%016llx", (unsigned long long)TID);
    multi(&k, nsp, builds);
    const char *in[] = { nsp };
    nximport_set_keep_base(0);

    { NxImportInfo info[4]; int n = 0; nximport_set_program(0);
      CHECK(!nximport_probe(nsp, info, 4, &n) && n == 1 && info[0].programs == 7, "probe: one title with programs 0, 1 and 2 (%d titles, mask 0x%x, %s)", n, n ? info[0].programs : 0, nximport_last_error()); }
    nximport_set_program(0);
    CHECK(!nximport_write_nup(nup, in, 1, tid, NULL, NULL) && !strcmp(build_of(nup, dir), builds[0]), "by default program 0, though its record is not the first (%s, want %s)", build_of(nup, dir), builds[0]);
    // PEANUTS: the default .nup also holds the other programs, as program/<n>/ packages of title ID + n, each with its own code
    for (int p = 1; p < NP; p++) { char sel[64]; snprintf(sel, sizeof sel, "program/%d/base/exefs/main", p);
      CHECK(!strcmp(build_in(nup, dir, sel), builds[p]), "the default .nup's program %d (%s, want %s; %s)", p, build_in(nup, dir, sel), builds[p], nximport_last_error()); }
    for (int p = 1; p < NP; p++) { nximport_set_program(p);
      CHECK(!nximport_write_nup(nup, in, 1, tid, NULL, NULL) && !strcmp(build_of(nup, dir), builds[p]), "program %d (%s, want %s; %s)", p, build_of(nup, dir), builds[p], nximport_last_error()); }
    nximport_set_program(3); remove(nup);
    CHECK(nximport_write_nup(nup, in, 1, tid, NULL, NULL) && strstr(nximport_last_error(), "has no program 3") && access(nup, F_OK),
          "a program the title does not have is refused, and nothing is written: \"%s\"", nximport_last_error());
    nximport_set_program(0);

    char cmd[600]; snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir); if (system(cmd)) {}
    printf("program_test: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
