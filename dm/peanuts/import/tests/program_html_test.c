// program_html_test: per-program HtmlDocument content in .nup packages, with no game data: synthetic base and update dumps (nsp_fixture.h) whose
// CNMTs list programs 0, 1 and 2 with HtmlDocument records (content type 4) for programs 0 and 2. Program 0 carries a base document and an update
// document patched over it (BKTR); program 2 carries two base documents and two update documents; program 1 has none. Compressed variants
// (ncz_fixture.h) check the same packages through NCZs and their progress/checksum path.
#define _GNU_SOURCE
#include "nximport.h"
#include "ncz_fixture.h"
#include <sys/stat.h>
#include <unistd.h>

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static const uint64_t TID = 0x0100ABCD00000000ull;
static const uint64_t UPD_TID = TID + 0x800;
static const uint32_t UVER = 0x20000;
static const uint64_t APP = TID;
enum { NP = 3, DOC_HASH = 0x4000 };

typedef struct PkgContent { FxBuf buf; int ct; uint8_t id_off; uint8_t id[16], sha[32]; uint64_t size; } PkgContent;
static void content_add(const FxKeys *k, PkgContent *list, int *n, FxNca *nca, int ct, uint8_t id_off) {
    PkgContent *c = &list[(*n)++]; memset(c, 0, sizeof *c);
    fx_nca(k, nca, &c->buf);
    nx_sha256(c->buf.p, c->buf.n, c->sha);
    memcpy(c->id, c->sha, 16);
    c->ct = ct; c->id_off = id_off; c->size = c->buf.n;
}

// A program NCA: ExeFS (main and main.npdm with a fresh build ID), a small RomFS (a file of the program and version)
static void content_program(const FxKeys *k, PkgContent *list, int *n, uint64_t title_id, int p, int update) {
    FxNca nca; FxFile f; memset(&nca, 0, sizeof nca); memset(&f, 0, sizeof f);
    nca.content_type = 0; nca.title_id = title_id; fx_fill(nca.key, 16);
    uint8_t build[32]; fx_exefs(&nca.sec[0], build);
    snprintf(f.path, sizeof f.path, "program%d_%s.bin", p, update ? "update" : "base");
    f.size = 97u + (uint64_t)p * 13u + (update ? 7u : 0u); f.base = -1;
    uint8_t *d = fx_bytes((size_t)f.size); f.data = d;
    FxBuf img = {0}; fx_romfs(&f, 1, &img);
    FxSec *S = &nca.sec[1]; S->present = 1; S->fs_type = NX_FS_ROMFS; S->crypt = 3; S->data_off = 0x1000;
    uint8_t *h = fx_bytes(0x1000); fx_put(&S->body, h, 0x1000); free(h);
    fx_put(&S->body, img.p, img.n); fx_hash_sec(S);
    content_add(k, list, n, &nca, 1, (uint8_t)p);
    free(d); free(img.p); free(nca.sec[0].body.p); free(nca.sec[1].body.p);
}

// An HtmlDocument NCA with a plain RomFS section (content type 3, Manual): html-document/... under the image root
static void content_doc_plain(const FxKeys *k, PkgContent *list, int *n, uint64_t title_id, uint8_t id_off, const FxBuf *img) {
    FxNca nca; memset(&nca, 0, sizeof nca);
    nca.content_type = 3; nca.title_id = title_id; fx_fill(nca.key, 16);
    FxSec *S = &nca.sec[0]; S->present = 1; S->fs_type = NX_FS_ROMFS; S->crypt = 3; S->data_off = DOC_HASH;
    uint8_t *h = fx_bytes(DOC_HASH); fx_put(&S->body, h, DOC_HASH); free(h);
    fx_put(&S->body, img->p, img->n); fx_hash_sec(S);
    content_add(k, list, n, &nca, 4, id_off);
    free(nca.sec[0].body.p);
}

// An HtmlDocument NCA whose RomFS is a BKTR patch over a base section: seg maps the bytes that stay the base's plaintext, at base offsets
static void content_doc_patch(const FxKeys *k, PkgContent *list, int *n, uint64_t title_id, uint8_t id_off, const FxBuf *upd_img, const FxSeg *seg, int nseg) {
    FxNca nca; memset(&nca, 0, sizeof nca);
    nca.content_type = 3; nca.title_id = title_id; fx_fill(nca.key, 16);
    FxSec *S = &nca.sec[0]; S->present = 1; S->fs_type = NX_FS_ROMFS; S->crypt = 4; S->data_off = DOC_HASH;
    FxBuf virt = {0};
    uint8_t *h = fx_bytes(DOC_HASH); fx_put(&virt, h, DOC_HASH); free(h);
    fx_put(&virt, upd_img->p, upd_img->n);
    fx_layers(&virt, NX_FS_ROMFS, DOC_HASH, S->hinfo); S->hinfo_set = 1;
    fx_patch(&virt, seg, nseg, S);
    content_add(k, list, n, &nca, 4, id_off);
    free(virt.p); free(nca.sec[0].body.p);
}

// A package (base kind 0 or update kind 1): the content NCAs and one meta NCA with their CNMT records, in the order the content list gives
static void build_package(const FxKeys *k, const char *path, uint64_t title_id, int kind, uint32_t ver, uint64_t app_id, PkgContent *content, int nc) {
    FxBuf cnmt = {0}, mb = {0}, pfs = {0}; FxNca meta; FxEnt *e = calloc((size_t)nc + 1, sizeof *e);
    uint8_t h[0x20] = {0}, ext[0x10] = {0}, rec[0x38];
    fx_w64(h, title_id); fx_w32(h + 8, ver); h[0xC] = (uint8_t)(0x80 + kind); fx_w16(h + 0xE, sizeof ext); fx_w16(h + 0x10, (uint16_t)nc);
    fx_w64(ext, kind ? app_id : 0);
    fx_put(&cnmt, h, sizeof h); fx_put(&cnmt, ext, sizeof ext);
    for (int i = 0; i < nc; i++) {
        memset(rec, 0, 0x38);
        memcpy(rec, content[i].sha, 32); memcpy(rec + 0x20, content[i].id, 16);
        for (int q = 0; q < 6; q++) rec[0x30 + q] = (uint8_t)(content[i].size >> (8 * q));
        rec[0x36] = (uint8_t)content[i].ct; rec[0x37] = content[i].id_off;
        fx_put(&cnmt, rec, 0x38);
    }
    memset(&meta, 0, sizeof meta); meta.content_type = 1; meta.title_id = title_id; fx_fill(meta.id, 16); fx_fill(meta.key, 16);
    meta.sec[0].present = 1; meta.sec[0].fs_type = NX_FS_PFS0; meta.sec[0].crypt = 3; meta.sec[0].data_off = 0x200;
    { uint8_t *hash = fx_bytes(0x200); fx_put(&meta.sec[0].body, hash, 0x200); free(hash);
      FxEnt ce; snprintf(ce.name, sizeof ce.name, "%s_%016llx.cnmt", kind == 0 ? "Application" : "Patch", (unsigned long long)title_id); ce.p = cnmt.p; ce.n = cnmt.n;
      fx_fs0(&ce, 1, 0, &meta.sec[0].body); fx_hash_sec(&meta.sec[0]); }
    fx_nca(k, &meta, &mb);
    { uint8_t sha[32]; nx_sha256(mb.p, mb.n, sha); memcpy(meta.id, sha, 16); }
    char hex[33];
    for (int i = 0; i < nc; i++) { fx_hex(hex, content[i].id, 16); snprintf(e[i].name, sizeof e[i].name, "%s.nca", hex); e[i].p = content[i].buf.p; e[i].n = content[i].buf.n; }
    fx_hex(hex, meta.id, 16); snprintf(e[nc].name, sizeof e[nc].name, "%s.cnmt.nca", hex); e[nc].p = mb.p; e[nc].n = mb.n;
    fx_fs0(e, nc + 1, 0, &pfs); fx_write(path, pfs.p, pfs.n);
    free(e); free(cnmt.p); free(mb.p); free(pfs.p); free(meta.sec[0].body.p);
}

static void doc_image_add(FxFile *f, int *nf, const char *path, const uint8_t *data, size_t size) {
    FxFile *x = &f[(*nf)++]; memset(x, 0, sizeof *x); snprintf(x->path, sizeof x->path, "%s", path);
    x->size = size; x->data = data; x->base = -1;
}

static void extract_check(const char *nup, const char *path, const uint8_t *want, size_t n, const char *dir, int line) {
    char out[700]; snprintf(out, sizeof out, "%s/extract.bin", dir);
    int rc = nximport_nup_extract(nup, path, out);
    checks++;
    if (rc) { fails++; printf("FAIL line %d: extract %s: %s\n", line, path, nximport_last_error()); return; }
    FILE *fp = fopen(out, "rb"); if (!fp) { fails++; printf("FAIL line %d: open extracted %s\n", line, path); return; }
    fseek(fp, 0, SEEK_END); long sz = ftell(fp); fseek(fp, 0, SEEK_SET);
    uint8_t *got = malloc(sz > 0 ? (size_t)sz : 1); size_t rd = fread(got, 1, sz > 0 ? (size_t)sz : 0, fp); fclose(fp);
    if ((size_t)sz != n || rd != n || memcmp(got, want, n)) { fails++; printf("FAIL line %d: extracted %s differs (%ld bytes, want %zu)\n", line, path, sz, n); }
    free(got); unlink(out);
}
#define EXTRACT_EQ(nup, path, want, n, dir) extract_check((nup), (path), (const uint8_t *)(want), (n), (dir), __LINE__)

typedef struct { char **v; int n, cap; } PathList;
static void pathlist_free(PathList *p) { for (int i = 0; i < p->n; i++) free(p->v[i]); free(p->v); memset(p, 0, sizeof *p); }
static int path_cb(void *u, const char *path, unsigned long long size, unsigned long long off, int codec) {
    (void)size; (void)off; (void)codec; PathList *p = u;
    if (p->n == p->cap) { p->cap = p->cap ? p->cap * 2 : 64; p->v = realloc(p->v, sizeof *p->v * (size_t)p->cap); }
    p->v[p->n++] = strdup(path); return 0;
}
static int has_path(const PathList *p, const char *want) { for (int i = 0; i < p->n; i++) if (!strcmp(p->v[i], want)) return 1; return 0; }
static int has_substr(const PathList *p, const char *sub) { for (int i = 0; i < p->n; i++) if (strstr(p->v[i], sub)) return 1; return 0; }

typedef struct { char step[300]; long long done, total; int prep_seen, prep_done; long long prep_total; } Prog;
static void progress_cb(void *u, const char *step, long long done, long long total) {
    Prog *p = u;
    if (!strncmp(step, "unpack/", 7) || !strncmp(step, "check/", 6)) {
        p->prep_seen = 1; snprintf(p->step, sizeof p->step, "%s", step); p->done = done; p->total = total;
        if (done == total) { p->prep_done = 1; p->prep_total = total; }
    }
}

int main(void) {
    const char *td = getenv("TMPDIR"); char dir[400], keys[500], base[500], upd[500], cbase[500], cupd[500], nup[500], nup1[500], nup2[500], nupc[500], tid[17];
    snprintf(dir, sizeof dir, "%s/program_html_test-XXXXXX", td && *td ? td : "/tmp");
    if (!mkdtemp(dir)) { perror(dir); return 2; }
    snprintf(keys, sizeof keys, "%s/prod.keys", dir); FxKeys k; fx_keys_make(&k, keys);
    if (nximport_keys(keys)) { printf("the fixture's keys do not load: %s\n", nximport_last_error()); return 2; }
    snprintf(base, sizeof base, "%s/base.nsp", dir); snprintf(upd, sizeof upd, "%s/update.nsp", dir);
    snprintf(cbase, sizeof cbase, "%s/base-nsz.nsp", dir); snprintf(cupd, sizeof cupd, "%s/update-nsz.nsp", dir);
    snprintf(nup, sizeof nup, "%s/out.nup", dir); snprintf(nup1, sizeof nup1, "%s/out-p1.nup", dir);
    snprintf(nup2, sizeof nup2, "%s/out-p2.nup", dir); snprintf(nupc, sizeof nupc, "%s/out-compressed.nup", dir);
    snprintf(tid, sizeof tid, "%016llx", (unsigned long long)TID);

    // ---- the documents' images
    // Program 0's base document: two files, the index replaced by the update document (same size, same layout), a big asset shared
    static uint8_t idx_base[200], idx_upd[200];
    for (size_t i = 0; i < sizeof idx_base; i++) { idx_base[i] = (uint8_t)('A' + (i % 26)); idx_upd[i] = (uint8_t)('a' + (i % 26)); }
    memcpy(idx_base, "BASE-PROGRAM0-PAUSE", 19); memcpy(idx_upd, "UPDATE-PROGRAM0-PAUSE", 21);
    uint8_t *big = fx_bytes(50000);
    FxFile p0bf[2], p0uf[2]; int nf = 0;
    doc_image_add(p0bf, &nf, "html-document/launcher_pause_menu.htdocs/index.html", idx_base, sizeof idx_base);
    doc_image_add(p0bf, &nf, "html-document/launcher_pause_menu.htdocs/big.bin", big, 50000);
    memcpy(p0uf, p0bf, sizeof p0bf); p0uf[0].data = idx_upd;   // same sizes, same paths, so the same layout
    FxBuf p0_bimg = {0}, p0_uimg = {0};
    fx_romfs(p0bf, 2, &p0_bimg); fx_romfs(p0uf, 2, &p0_uimg);
    // map the image ranges that stay the base's (everything but the replaced index) into the base's plaintext section
    FxSeg p0seg[2]; int p0ns = 0;
    uint64_t ch0 = DOC_HASH + p0uf[0].at, ch1 = ch0 + p0uf[0].size;
    if (p0uf[0].at) { p0seg[p0ns].v = DOC_HASH; p0seg[p0ns].len = p0uf[0].at; p0seg[p0ns++].b = DOC_HASH; }
    if (ch1 < DOC_HASH + p0_uimg.n) { p0seg[p0ns].v = ch1; p0seg[p0ns].len = DOC_HASH + p0_uimg.n - ch1; p0seg[p0ns++].b = ch1; }
    // Program 2: two base documents and two update documents. Update document 1 is plain; update document 2 is a BKTR patch over the
    // second base document (same layout, distinct pad bytes), so matching only the program id offset would patch the first base document.
    FxFile b0f[2], b1f[2], u0f[2], u1f[2]; FxBuf p2b[2] = {{0}, {0}}, p2u[2] = {{0}, {0}};
    static const char *base_paths[2] = { "html-document/base_one/index.html", "html-document/base_two/index.html" };
    static const char *upd_paths[2] = { "html-document/update_one/index.html", "html-document/base_two/index.html" };
    static const char base_txt[2][64] = { "PROGRAM2-BASE-ONE-CONTENT", "PROGRAM2-BASE-TWO-CONTENT" };
    static const char upd_txt[2][64] = { "PROGRAM2-UPDATE-ONE-CONTENT", "PROGRAM2-UPD-TWO-CONTENT!" };   // second is 25 bytes, as base_txt[1]
    uint8_t *pad = fx_bytes(30000), *pad2 = fx_bytes(30000); memset(pad2, 0x5A, 30000);
    int n = 0;
    doc_image_add(b0f, &n, base_paths[0], (const uint8_t *)base_txt[0], strlen(base_txt[0])); doc_image_add(b0f, &n, "html-document/pad.bin", pad, 30000); fx_romfs(b0f, 2, &p2b[0]);
    n = 0; doc_image_add(b1f, &n, base_paths[1], (const uint8_t *)base_txt[1], strlen(base_txt[1])); doc_image_add(b1f, &n, "html-document/pad.bin", pad2, 30000); fx_romfs(b1f, 2, &p2b[1]);
    n = 0; doc_image_add(u0f, &n, upd_paths[0], (const uint8_t *)upd_txt[0], strlen(upd_txt[0])); doc_image_add(u0f, &n, "html-document/pad.bin", pad, 30000); fx_romfs(u0f, 2, &p2u[0]);
    n = 0; doc_image_add(u1f, &n, upd_paths[1], (const uint8_t *)upd_txt[1], strlen(upd_txt[1])); doc_image_add(u1f, &n, "html-document/pad.bin", pad2, 30000); fx_romfs(u1f, 2, &p2u[1]);
    FxSeg p2seg[2]; int p2ns = 0;
    { uint64_t ch0 = DOC_HASH + u1f[0].at, ch1 = ch0 + u1f[0].size;
      if (u1f[0].at) { p2seg[p2ns].v = DOC_HASH; p2seg[p2ns].len = u1f[0].at; p2seg[p2ns++].b = DOC_HASH; }
      if (ch1 < DOC_HASH + p2u[1].n) { p2seg[p2ns].v = ch1; p2seg[p2ns].len = DOC_HASH + p2u[1].n - ch1; p2seg[p2ns++].b = ch1; } }

    // ---- the packages: program records (in a non-program order, as a real CNMT may list them), then documents
    PkgContent bc[16], uc[16]; int nb = 0, nu = 0; memset(bc, 0, sizeof bc); memset(uc, 0, sizeof uc);
    static const int order[NP] = { 2, 0, 1 };
    for (int i = 0; i < NP; i++) { int p = order[i]; content_program(&k, bc, &nb, TID + (uint64_t)p, p, 0); content_program(&k, uc, &nu, UPD_TID + (uint64_t)p, p, 1); }
    content_doc_plain(&k, bc, &nb, TID + 0, 0, &p0_bimg);
    content_doc_patch(&k, uc, &nu, UPD_TID + 0, 0, &p0_uimg, p0seg, p0ns);
    content_doc_plain(&k, bc, &nb, TID + 2, 2, &p2b[0]);
    content_doc_plain(&k, bc, &nb, TID + 2, 2, &p2b[1]);
    content_doc_plain(&k, uc, &nu, UPD_TID + 2, 2, &p2u[0]);
    content_doc_patch(&k, uc, &nu, UPD_TID + 2, 2, &p2u[1], p2seg, p2ns);
    build_package(&k, base, TID, 0, 0, TID, bc, nb);
    build_package(&k, upd, UPD_TID, 1, UVER, APP, uc, nu);

    // ---- 1: the full .nup (base kept): program 0 as base/update, programs 1 and 2 under program/<n>
    nximport_set_program(0); nximport_set_keep_base(1);
    const char *inputs[2] = { base, upd };
    CHECK(!nximport_write_nup(nup, inputs, 2, tid, NULL, NULL), "the importer writes the multi-program .nup: %s", nximport_last_error());
    PathList pl = {0};
    CHECK(!nximport_verify_nup(nup, path_cb, &pl), ".nup verifies: %s", nximport_last_error());
    const char *p0b_path = "base/html/html1/html-document/launcher_pause_menu.htdocs/index.html";
    const char *p0bh_path = "base/html/html1/html-document/launcher_pause_menu.htdocs/big.bin";
    const char *p0u_path = "update/131072/html/html1/html-document/launcher_pause_menu.htdocs/index.html";
    const char *p0uh_path = "update/131072/html/html1/html-document/launcher_pause_menu.htdocs/big.bin";
    const char *p2bh1_path = "program/2/base/html/html1/html-document/base_one/index.html";
    const char *p2bh2_path = "program/2/base/html/html2/html-document/base_two/index.html";
    const char *p2uh1_path = "program/2/update/131072/html/html1/html-document/update_one/index.html";
    const char *p2uh2_path = "program/2/update/131072/html/html2/html-document/base_two/index.html";
    const char *p2uh2_pad = "program/2/update/131072/html/html2/html-document/pad.bin";
    CHECK(has_path(&pl, p0b_path) && has_path(&pl, p0u_path), "program 0 base and update carry html/html1");
    CHECK(has_path(&pl, p0bh_path) && has_path(&pl, p0uh_path), "their html1 holds the whole document tree");
    CHECK(has_path(&pl, p2bh1_path) && has_path(&pl, p2bh2_path), "program 2 base carries html1 and html2");
    CHECK(has_path(&pl, p2uh1_path) && has_path(&pl, p2uh2_path), "program 2 update carries html1 and html2");
    CHECK(has_path(&pl, "program/1/base/exefs/main") && has_path(&pl, "program/1/update/131072/exefs/main"), "program 1's packages are present");
    CHECK(!has_substr(&pl, "program/1/base/html") && !has_substr(&pl, "program/1/update/131072/html"), "program 1 has no html package tree");
    CHECK(!has_path(&pl, "program/2/update/131072/html/html1/html-document/base_one/index.html") &&
          !has_path(&pl, "program/2/update/131072/html/html1/html-document/base_two/index.html") &&
          !has_substr(&pl, "program/2/update/131072/html/html1/html-document/base"),
          "the program 2 update package never carries the base documents' html1 page");
    EXTRACT_EQ(nup, p0b_path, idx_base, sizeof idx_base, dir);
    EXTRACT_EQ(nup, p0u_path, idx_upd, sizeof idx_upd, dir);
    EXTRACT_EQ(nup, p0bh_path, big, 50000, dir);
    EXTRACT_EQ(nup, p0uh_path, big, 50000, dir);
    EXTRACT_EQ(nup, p2bh1_path, base_txt[0], strlen(base_txt[0]), dir);
    EXTRACT_EQ(nup, p2bh2_path, base_txt[1], strlen(base_txt[1]), dir);
    EXTRACT_EQ(nup, p2uh1_path, upd_txt[0], strlen(upd_txt[0]), dir);
    EXTRACT_EQ(nup, p2uh2_path, upd_txt[1], strlen(upd_txt[1]), dir);
    EXTRACT_EQ(nup, p2uh2_pad, pad2, 30000, dir);   // the patch reads the second base document's section, not the first's zero pad

    // ---- 2: a single program: program 2 alone has its documents under base/update, program 1 alone has no html/
    nximport_set_program(2);
    CHECK(!nximport_write_nup(nup2, inputs, 2, tid, NULL, NULL), "program 2 alone writes: %s", nximport_last_error());
    PathList p2 = {0}; CHECK(!nximport_verify_nup(nup2, path_cb, &p2), "program 2 .nup verifies: %s", nximport_last_error());
    CHECK(has_path(&p2, "base/html/html1/html-document/base_one/index.html") && has_path(&p2, "base/html/html2/html-document/base_two/index.html"), "program 2's base documents are html1 and html2");
    CHECK(has_path(&p2, "update/131072/html/html1/html-document/update_one/index.html") && has_path(&p2, "update/131072/html/html2/html-document/base_two/index.html"), "program 2's update documents are html1 and html2");
    CHECK(!has_substr(&p2, "launcher_pause_menu"), "program 2 alone carries none of program 0's pages");
    EXTRACT_EQ(nup2, "update/131072/html/html2/html-document/base_two/index.html", upd_txt[1], strlen(upd_txt[1]), dir);
    EXTRACT_EQ(nup2, "update/131072/html/html2/html-document/pad.bin", pad2, 30000, dir);
    nximport_set_program(1);
    CHECK(!nximport_write_nup(nup1, inputs, 2, tid, NULL, NULL), "a program without HtmlDocument content writes: %s", nximport_last_error());
    PathList p1 = {0}; CHECK(!nximport_verify_nup(nup1, path_cb, &p1), "program 1 .nup verifies: %s", nximport_last_error());
    CHECK(has_path(&p1, "base/exefs/main") && has_path(&p1, "update/131072/exefs/main"), "program 1 has its base and update packages");
    CHECK(!has_substr(&p1, "/html/") && !has_path(&p1, "base/html") && !has_path(&p1, "update/131072/html"), "and no html tree anywhere");
    nximport_set_program(0);

    // ---- 3: compressed copies of both dumps (every content NCA over DOC_HASH becomes an NCZ, HtmlDocument ones included)
    NzOpt opt; memset(&opt, 0, sizeof opt); opt.wlog = 20; opt.real = 0;
    CHECK(!nz_convert(base, cbase, &opt) && !nz_convert(upd, cupd, &opt), "the fixture dumps written again as NSZ/XCZ-like NSPs");
    { NxContainer cb, cu; uint64_t sum = 0; int html_ncz = 0;
      if (!nx_container_open(&cb, cbase) && !nx_container_open(&cu, cupd)) {
          NxContainer *cs[2] = { &cb, &cu };
          for (int z = 0; z < 2; z++) for (int i = 0; i < cs[z]->n; i++) {
              const NxEntry *e = &cs[z]->e[i]; size_t l = strlen(e->name);
              if (l < 4 || strcasecmp(e->name + l - 4, ".ncz")) continue;
              NxNcz *nz = NULL; if (!nx_ncz_open(&nz, cs[z], e)) { sum += nx_ncz_body(nz); nx_ncz_close(nz); }
              for (int c = 0; c < nb; c++) if (bc[c].ct == 4 && !nx_hex_prefix(e->name, bc[c].id)) html_ncz++;
              for (int c = 0; c < nu; c++) if (uc[c].ct == 4 && !nx_hex_prefix(e->name, uc[c].id)) html_ncz++;
          }
      } else { CHECK(0, "open the compressed dumps"); }
      nx_container_close(&cb); nx_container_close(&cu);
      CHECK(html_ncz >= 5, "the compressed dumps hold NCZs for all %d HtmlDocument NCAs (%d)", nb + nu - NP * 2, html_ncz);
      Prog prog; memset(&prog, 0, sizeof prog);
      const char *cin[2] = { cbase, cupd };
      nximport_set_keep_base(1);
      CHECK(!nximport_write_nup(nupc, cin, 2, tid, progress_cb, &prog), "the compressed dumps import: %s", nximport_last_error());
      CHECK(prog.prep_seen && prog.prep_total == (long long)sum && prog.prep_done,
            "the preparation progress covers every NCZ, HtmlDocument ones included (%lld of %llu bytes, done %d, step %s)", prog.prep_total, (unsigned long long)sum, prog.prep_done, prog.step);
      PathList pc = {0};
      CHECK(!nximport_verify_nup(nupc, path_cb, &pc), "the compressed .nup verifies: %s", nximport_last_error());
      int same = pc.n == pl.n; for (int i = 0; same && i < pl.n; i++) same = !strcmp(pc.v[i], pl.v[i]);
      CHECK(same, "its file list is the plain .nup's (%d entries)", pc.n);
      EXTRACT_EQ(nupc, p0b_path, idx_base, sizeof idx_base, dir);
      EXTRACT_EQ(nupc, p0u_path, idx_upd, sizeof idx_upd, dir);
      EXTRACT_EQ(nupc, p0uh_path, big, 50000, dir);
      EXTRACT_EQ(nupc, p2uh1_path, upd_txt[0], strlen(upd_txt[0]), dir);
      EXTRACT_EQ(nupc, p2uh2_path, upd_txt[1], strlen(upd_txt[1]), dir);
      EXTRACT_EQ(nupc, p2uh2_pad, pad2, 30000, dir);
      pathlist_free(&pc);
    }

    pathlist_free(&pl); pathlist_free(&p2); pathlist_free(&p1);
    for (int i = 0; i < nb; i++) free(bc[i].buf.p); for (int i = 0; i < nu; i++) free(uc[i].buf.p);
    free(big); free(pad); free(pad2); free(p0_bimg.p); free(p0_uimg.p); free(p2b[0].p); free(p2b[1].p); free(p2u[0].p); free(p2u[1].p);
    char cmd[600]; snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir); if (system(cmd)) {}
    printf("program_html_test: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
