// libnximport: NSP Direct Stage 2 -- ExeFS-only extraction (nximport_extract_exefs) and direct
// read-only encrypted RomFS handle (nximport_romfs_*) for Python tools (ctypes) and Java RomfsCheck.
#define _FILE_OFFSET_BITS 64
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "nximport.h"
#include "nx_internal.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define DIRECT_MAX_FILES 4

static pthread_mutex_t g_direct_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_direct_keys[1024];

static const char *leaf_of(const char *p) {
    const char *a = strrchr(p, '/'), *b = strrchr(p, '\\');
    const char *s = (!a || (b && b > a)) ? b : a;
    return s ? s + 1 : p;
}

static int parse_tid16(const char *s, uint64_t *out) {
    if (!s || strlen(s) != 16) return -1;
    uint8_t b[8];
    if (nx_hex(s, b, 8)) return -1;
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v = (v << 8) | b[i];
    *out = v;
    return 0;
}

static int has_ncz(const NxContainer *c, char *out_name, size_t n) {
    for (int i = 0; i < c->n; i++) {
        size_t l = strlen(c->e[i].name);
        if (l > 4 && !strcasecmp(c->e[i].name + l - 4, ".ncz")) {
            if (out_name && n) snprintf(out_name, n, "%s", c->e[i].name);
            return 1;
        }
    }
    return 0;
}

static int crypt_supported(const NxNca *n, int sec, int patch_ok, const char *role) {
    int t = n->sec[sec].crypt_type;
    if (t == 1 || t == 3 || (t == 4 && patch_ok)) return 1;
    nx_err("the %s's RomFS section uses encryption type %d (%s), which cannot be read directly", role, t,
           t == 2 ? "AES-XTS" : t == 4 ? "a patch of another title's RomFS" : (t == 5 || t == 6) ? "AES-CTR without layer hashes" : "unknown");
    return 0;
}

static int open_direct_nca(NxNca *n, const NxTitle *t, const char *id, const char *role) {
    char nm[48];
    snprintf(nm, sizeof nm, "%s.nca", id);
    const NxEntry *e = id[0] ? nx_container_find(t->c, nm) : NULL;
    if (!e) {
        nx_err("%s: the %s NCA %s is not in the file", leaf_of(t->c->path), role, id[0] ? nm : "(none in CNMT)");
        return -1;
    }
    if (nx_nca_open(n, t->c, e)) return -1;
    if (!n->key_ok) {
        if (n->has_rights && t->c->personal)
            nx_err("%s: the %s NCA's ticket is personalized (its title key is wrapped for one console), which cannot be read", leaf_of(t->c->path), role);
        else
            nx_err("%s: the %s NCA cannot be decrypted: %s", leaf_of(t->c->path), role, n->key_why);
        nx_nca_close(n);
        return -1;
    }
    return 0;
}

static int ensure_keys_locked(void) {
    const char *kp = getenv("DM_NX_KEYS");
    if (kp && *kp) {
        if (nx_keys.loaded && !strcmp(g_direct_keys, kp)) return 0;
        g_direct_keys[0] = 0;
        if (nximport_keys(kp)) return -1;
        snprintf(g_direct_keys, sizeof g_direct_keys, "%s", kp);
        return 0;
    }
    if (nx_keys.loaded) return 0;
    nx_err("DM_NX_KEYS is not set and keys are not loaded");
    return -1;
}

// ---- directory and file helpers for nximport_extract_exefs

static int mkdirs_p(const char *path) {
    char buf[1200];
    size_t len = strlen(path);
    if (!len || len >= sizeof buf) { nx_err("path too long: %s", path); return -1; }
    memcpy(buf, path, len + 1);
    for (size_t i = 1; i <= len; i++) {
        if (buf[i] != '/' && buf[i] != '\\' && buf[i] != 0) continue;
        if (i == 2 && buf[1] == ':') continue;   // Windows drive prefix C:/
        char saved = buf[i];
        buf[i] = 0;
        if (buf[0]) {
            struct stat st;
            if (stat(buf, &st) != 0) {
                if (nx_mkdir(buf, 0755) && errno != EEXIST) {
                    nx_err("cannot create directory %s: %s", buf, strerror(errno));
                    return -1;
                }
            } else if (!S_ISDIR(st.st_mode)) {
                nx_err("%s exists and is not a directory", buf);
                return -1;
            }
        }
        buf[i] = saved;
    }
    return 0;
}

static void rm_tree_best_effort(const char *path) {
    struct stat st;
#ifdef _WIN32
    if (stat(path, &st) != 0) return;
#else
    if (lstat(path, &st) != 0) return;
    if (S_ISLNK(st.st_mode)) { unlink(path); return; }
#endif
    if (!S_ISDIR(st.st_mode)) { unlink(path); return; }
    DIR *d = opendir(path);
    if (!d) return;
    struct dirent *e;
    char child[1400];
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (snprintf(child, sizeof child, "%s/%s", path, e->d_name) < (int)sizeof child)
            rm_tree_best_effort(child);
    }
    closedir(d);
    rmdir(path);
}

// PEANUTS begin: the staged folder goes into place file by file when it cannot be renamed there (GitHub issue #2524). On a Galaxy Tab S9+ (Android 16) the rename of
// <out>/.staging/updates/<version> to <out>/updates/<version> answers "Operation not permitted", on the SD card and on internal storage, every time, while the files
// in it were written and renamed in their own folder without trouble. So a folder that will not move is made at the destination and its entries moved one by one,
// and a file that will not move either is copied (synced) and its source removed.
// how: NX_MOVE_ANY the whole thing by one rename when the system allows it, as before; NX_MOVE_FILES no rename of a folder; NX_MOVE_COPY no rename at all. The last
// two are what the fallback does, for the unit test to run it where every rename works
static int copy_file_synced(const char *src, const char *dst) {
    char tmp[1400];
    if (snprintf(tmp, sizeof tmp, "%s.partial", dst) >= (int)sizeof tmp) { nx_err("output path too long"); return -1; }
    int in = open(src, O_RDONLY | O_CLOEXEC);
    if (in < 0) { nx_err("cannot read %s: %s", src, strerror(errno)); return -1; }
    int out = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (out < 0) { nx_err("cannot create %s: %s", tmp, strerror(errno)); close(in); return -1; }
    uint8_t *buf = malloc(NX_CHUNK);
    int rc = buf ? 0 : -1;
    if (!buf) nx_err("out of memory");
    while (!rc) {
        ssize_t got = read(in, buf, NX_CHUNK);
        if (got < 0) { if (errno == EINTR) continue; nx_err("read %s failed: %s", src, strerror(errno)); rc = -1; break; }
        if (!got) break;
        size_t put = 0;
        while (put < (size_t)got) {
            ssize_t w = write(out, buf + put, (size_t)got - put);
            if (w < 0) { if (errno == EINTR) continue; nx_err("write %s failed: %s", tmp, strerror(errno)); rc = -1; break; }
            put += (size_t)w;
        }
    }
    free(buf);
    if (!rc && fsync(out)) { nx_err("fsync %s failed: %s", tmp, strerror(errno)); rc = -1; }
    close(out);
    close(in);
    if (rc) { unlink(tmp); return -1; }
    unlink(dst);
    if (rename(tmp, dst)) { nx_err("rename %s -> %s failed: %s", tmp, dst, strerror(errno)); unlink(tmp); return -1; }
    return 0;
}

int nx_move_tree(const char *src, const char *dst, int how) {
    struct stat st;
    if (stat(src, &st) != 0) { nx_err("cannot move %s: %s", src, strerror(errno)); return -1; }
    int is_dir = S_ISDIR(st.st_mode);
    if (how == NX_MOVE_ANY || (how == NX_MOVE_FILES && !is_dir)) {
        if (!is_dir) unlink(dst);   // a file replaces the one there (Windows does not rename over a file)
        if (!rename(src, dst)) return 0;
        // a folder in the way (one the earlier version left) is not a refused move: never mix files into it
        if (is_dir && (errno == ENOTEMPTY || errno == EEXIST)) { nx_err("rename %s -> %s failed: %s", src, dst, strerror(errno)); return -1; }
    }
    int why = errno;   // what the rename said, for the message when the fallback fails too
    if (!is_dir) {
        if (copy_file_synced(src, dst)) return -1;
        unlink(src);
        return 0;
    }
    if (nx_mkdir(dst, 0755) && errno != EEXIST) {
        if (how == NX_MOVE_ANY) nx_err("rename %s -> %s failed: %s, and the folder cannot be made there: %s", src, dst, strerror(why), strerror(errno));
        else nx_err("cannot create directory %s: %s", dst, strerror(errno));
        return -1;
    }
    DIR *d = opendir(src);
    if (!d) { nx_err("cannot list %s: %s", src, strerror(errno)); return -1; }
    struct dirent *e;
    char a[1400], b[1400];
    int rc = 0;
    while (!rc && (e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (snprintf(a, sizeof a, "%s/%s", src, e->d_name) >= (int)sizeof a || snprintf(b, sizeof b, "%s/%s", dst, e->d_name) >= (int)sizeof b) { nx_err("output path too long"); rc = -1; break; }
        rc = nx_move_tree(a, b, how);
    }
    closedir(d);
    if (!rc) rmdir(src);
    return rc;
}
// PEANUTS end

static int write_node_file(const NxNode *f, const char *dst, long long *done, long long total,
                           void (*progress)(void *, const char *, long long, long long), void *user) {
    char tmp[1400];
    if (snprintf(tmp, sizeof tmp, "%s.partial", dst) >= (int)sizeof tmp) { nx_err("output path too long"); return -1; }
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) { nx_err("cannot create %s: %s", tmp, strerror(errno)); return -1; }
    uint8_t *buf = malloc(NX_CHUNK);
    if (!buf) { close(fd); unlink(tmp); nx_err("out of memory"); return -1; }
    uint64_t off = 0;
    int rc = 0;
    while (off < f->size) {
        if (atomic_load(&nx_stop)) { nx_err("the import was stopped"); rc = -1; break; }
        size_t chunk = (f->size - off) < NX_CHUNK ? (size_t)(f->size - off) : NX_CHUNK;
        if (nx_node_read(f, off, buf, chunk)) { rc = -1; break; }
        size_t put = 0;
        while (put < chunk) {
            ssize_t w = write(fd, buf + put, chunk - put);
            if (w < 0) { if (errno == EINTR) continue; nx_err("write %s failed: %s", tmp, strerror(errno)); rc = -1; break; }
            put += (size_t)w;
        }
        if (rc) break;
        off += chunk;
        *done += (long long)chunk;
        if (progress) progress(user, "exefs", *done, total);
    }
    free(buf);
    if (!rc && fsync(fd)) { nx_err("fsync %s failed: %s", tmp, strerror(errno)); rc = -1; }
    close(fd);
    if (rc) { unlink(tmp); return -1; }
    unlink(dst);
    if (rename(tmp, dst)) { nx_err("rename %s -> %s failed: %s", tmp, dst, strerror(errno)); unlink(tmp); return -1; }
    return 0;
}

static int extract_pfs0_dir(NxNca *nca, int sec, const char *dir, long long *done, long long total,
                            void (*progress)(void *, const char *, long long, long long), void *user) {
    if (mkdirs_p(dir)) return -1;
    NxNode *root = nx_pfs0_tree(nca, sec);
    if (!root) return -1;
    int rc = 0;
    for (int i = 0; i < root->nkids && !rc; i++) {
        NxNode *k = root->kids[i];
        if (k->is_dir || !k->name[0] || strchr(k->name, '/') || strchr(k->name, '\\') || !strcmp(k->name, ".") || !strcmp(k->name, "..")) continue;
        char dst[1400];
        if (snprintf(dst, sizeof dst, "%s/%s", dir, k->name) >= (int)sizeof dst) { nx_err("path too long"); rc = -1; break; }
        rc = write_node_file(k, dst, done, total, progress, user);
    }
    nx_node_free(root);
    return rc;
}

static void extract_control_nacp(const NxTitle *t, const char *ver_dir) {
    if (!t || !t->control[0]) return;
    NxNca ctrl;
    memset(&ctrl, 0, sizeof ctrl);
    if (nx_title_control(t, &ctrl)) return;
    int rsec = nx_nca_find_section(&ctrl, NX_FS_ROMFS);
    if (rsec >= 0) {
        NxNode *root = nx_romfs_tree(&ctrl, rsec);
        if (root) {
            NxNode *nacp = nx_node_find(root, "control.nacp");
            if (nacp && !nacp->is_dir && nacp->size > 0 && nacp->size <= (1u << 20)) {
                char cdir[1400], dst[1400];
                if (snprintf(cdir, sizeof cdir, "%s/control", ver_dir) < (int)sizeof cdir &&
                    snprintf(dst, sizeof dst, "%s/control/control.nacp", ver_dir) < (int)sizeof dst &&
                    !mkdirs_p(cdir)) {
                    long long dummy = 0;
                    (void)write_node_file(nacp, dst, &dummy, (long long)nacp->size, NULL, NULL);
                }
            }
            nx_node_free(root);
        }
    }
    nx_nca_close(&ctrl);
}

static int valid_manifest_path(const char *p) {
    if (!p || !*p) return 0;
    for (const char *s = p; *s; s++) {
        if (*s == '|' || *s == '\n' || *s == '\r' || *s == '\t') return 0;
    }
    return 1;
}

typedef struct DirectSrc {
    NxContainer c;
    NxTitle *ts;
    int n;
    const char *path;
} DirectSrc;

typedef struct DirectAoc {
    int index;
    uint64_t tid;
    const char *path;
} DirectAoc;

static int cmp_aoc(const void *a, const void *b) {
    const DirectAoc *x = a, *y = b;
    return x->index < y->index ? -1 : x->index > y->index ? 1 : 0;
}

int nximport_extract_exefs(const char *out_dir, const char **inputs, int n_inputs, const char *base_title_id,
                           void (*progress)(void *user, const char *step, long long done, long long total), void *user) {
    DirectSrc *src = NULL;
    DirectAoc *aocs = NULL;
    int naoc = 0, aoc_cap = 0, rc = -1;
    uint64_t base_tid = 0;
    NxNca base_prog, upd_prog;
    int has_base_prog = 0, has_upd_prog = 0;
    char stage[1300] = "";   // the new version's ExeFS goes here first: a failed or stopped extract leaves the earlier one as it was
    memset(&base_prog, 0, sizeof base_prog);
    memset(&upd_prog, 0, sizeof upd_prog);

    if (!nx_keys.loaded) { nx_err("keys not loaded (nximport_keys)"); return -1; }
    if (!out_dir || !*out_dir) { nx_err("no output directory"); return -1; }
    if (parse_tid16(base_title_id, &base_tid)) { nx_err("bad base title id %s", base_title_id ? base_title_id : "(null)"); return -1; }
    if (n_inputs < 1 || !inputs) { nx_err("no inputs"); return -1; }

    for (int i = 0; i < n_inputs; i++) {
        if (!valid_manifest_path(inputs[i])) {
            nx_err("path contains a character not supported by direct NSP loading ('|', tab or newline): %s", inputs[i] ? inputs[i] : "(null)");
            return -1;
        }
    }

    if (!(src = calloc((size_t)n_inputs, sizeof *src))) { nx_err("out of memory"); return -1; }
    for (int i = 0; i < n_inputs; i++) src[i].c.fd = -1;

    if (progress) progress(user, "probe", 0, 0);
    for (int i = 0; i < n_inputs; i++) {
        if (atomic_load(&nx_stop)) NX_FAIL("the import was stopped");
        src[i].path = inputs[i];
        if (nx_container_open_rt(&src[i].c, inputs[i], -1)) goto fail;
        char ncz[256] = "";
        if (has_ncz(&src[i].c, ncz, sizeof ncz))
            NX_FAIL("%s is a compressed dump (NSZ / XCZ: it holds %s), which cannot be read directly: import it to a .nup", leaf_of(inputs[i]), ncz);
        if (nx_container_titles(&src[i].c, &src[i].ts, &src[i].n)) goto fail;
    }

    const NxTitle *base = NULL, *upd = NULL;
    const char *base_path = NULL, *upd_path = NULL;
    for (int i = 0; i < n_inputs; i++) {
        for (int k = 0; k < src[i].n; k++) {
            const NxTitle *t = &src[i].ts[k];
            if (t->kind == 0 && t->title_id == base_tid && !base) { base = t; base_path = src[i].path; }
            else if (t->kind == 1 && t->app_id == base_tid && (!upd || t->version > upd->version)) { upd = t; upd_path = src[i].path; }
            else if (t->kind == 1 && t->app_id != base_tid) {
                fprintf(stderr, "nximport: skipping update %s (v%u for %016llX, expected %s)\n",
                        leaf_of(src[i].path), t->version, (unsigned long long)t->app_id, base_title_id);
            }
        }
    }
    if (!base && !upd) NX_FAIL("no base or update of title %s found in the inputs", base_title_id);

    int brom = -1, urom = -1;
    if (base) {
        if (open_direct_nca(&base_prog, base, base->program, "base program")) goto fail;
        has_base_prog = 1;
        brom = nx_nca_find_section(&base_prog, NX_FS_ROMFS);
    }
    if (upd) {
        if (open_direct_nca(&upd_prog, upd, upd->program, "update program")) goto fail;
        has_upd_prog = 1;
        urom = nx_nca_find_section(&upd_prog, NX_FS_ROMFS);
    }

    // Validate the RomFS can be opened directly (same checks as dm/peanuts/peanuts_nsp.c)
    NxNca *rom_nca = NULL;
    int rom_sec = -1;
    const char *role = "base";
    if (urom >= 0) {
        rom_nca = &upd_prog; rom_sec = urom; role = "update";
        if (upd_prog.sec[urom].crypt_type == 4) {
            if (brom < 0) {
                // Stub base with no RomFS: only valid if update's BKTR carries all bytes itself (checked by nx_nca_set_base / reloc)
                if (!has_base_prog) NX_FAIL("the update v%u patches the base game's RomFS: the base dump must be among the files", upd->version);
                NX_FAIL("the update v%u patches the base game's RomFS, which the base dump lacks", upd->version);
            }
            if (!crypt_supported(&base_prog, brom, 0, "base")) goto fail;
            if (nx_nca_set_base(&upd_prog, urom, &base_prog, brom)) goto fail;
        }
    } else if (brom >= 0) {
        rom_nca = &base_prog; rom_sec = brom;
        if (base_prog.sec[brom].sparse) NX_FAIL("the base dump's RomFS is sparse: the update dump must be among the files");
    } else {
        NX_FAIL("the game %s has no RomFS section", base_title_id);
    }
    if (!crypt_supported(rom_nca, rom_sec, 1, role)) goto fail;
    if (nx_sec_prepare(rom_nca, rom_sec)) goto fail;
    {
        NxNode *rtree = nx_romfs_tree(rom_nca, rom_sec);
        if (!rtree) goto fail;
        int empty = rtree->nkids == 0;
        nx_node_free(rtree);
        if (empty) NX_FAIL("the game %s has an empty RomFS", base_title_id);
    }

    // Validate any add-on content (DLC) in the inputs
    for (int i = 0; i < n_inputs; i++) {
        for (int k = 0; k < src[i].n; k++) {
            const NxTitle *t = &src[i].ts[k];
            if (t->kind != 2 || t->app_id != base_tid) continue;
            int idx = (int)(t->title_id & 0xfff);
            if (idx <= 0 || idx > 2000) continue;
            int dup = 0;
            for (int q = 0; q < naoc; q++) if (aocs[q].index == idx) dup = 1;
            if (dup) continue;
            NxNca dn; memset(&dn, 0, sizeof dn);
            if (open_direct_nca(&dn, t, t->data, "add-on data")) goto fail;
            int ds = nx_nca_find_section(&dn, NX_FS_ROMFS);
            if (ds < 0) { nx_nca_close(&dn); continue; }   // metadata-only DLC with no RomFS (unlock key)
            if (!crypt_supported(&dn, ds, 0, "add-on") || nx_sec_prepare(&dn, ds)) { nx_nca_close(&dn); goto fail; }
            NxNode *dt = nx_romfs_tree(&dn, ds);
            nx_nca_close(&dn);
            if (!dt) goto fail;
            nx_node_free(dt);
            if (naoc == aoc_cap) {
                int nc = aoc_cap ? aoc_cap * 2 : 8;
                DirectAoc *na = realloc(aocs, sizeof *na * (size_t)nc);
                if (!na) NX_FAIL("out of memory");
                aocs = na; aoc_cap = nc;
            }
            aocs[naoc].index = idx; aocs[naoc].tid = t->title_id; aocs[naoc].path = src[i].path;
            naoc++;
        }
    }
    if (naoc > 1) qsort(aocs, (size_t)naoc, sizeof *aocs, cmp_aoc);

    // Choose active ExeFS (update's if it has one, else base's)
    NxNca *exe_nca = NULL;
    int exe_sec = -1;
    uint32_t ver = upd ? upd->version : 0;
    if (has_upd_prog) {
        int s = nx_nca_find_section(&upd_prog, NX_FS_PFS0);
        if (s >= 0) { exe_nca = &upd_prog; exe_sec = s; }
    }
    if (!exe_nca && has_base_prog) {
        int s = nx_nca_find_section(&base_prog, NX_FS_PFS0);
        if (s >= 0) { exe_nca = &base_prog; exe_sec = s; }
    }
    if (!exe_nca || exe_sec < 0) NX_FAIL("the game %s has no ExeFS section", base_title_id);

    // Verify ExeFS hashes as we read it (small: tens of MB)
    (void)nx_sec_verify(exe_nca, exe_sec, leaf_of(upd ? upd_path : base_path));

    // Measure total ExeFS bytes for progress
    long long total = 0, done = 0;
    {
        NxNode *et = nx_pfs0_tree(exe_nca, exe_sec);
        if (!et) goto fail;
        if (!nx_node_find(et, "main") || !nx_node_find(et, "main.npdm")) {
            nx_node_free(et);
            NX_FAIL("the program's ExeFS has no main or main.npdm");
        }
        for (int i = 0; i < et->nkids; i++) if (!et->kids[i]->is_dir) total += (long long)et->kids[i]->size;
        nx_node_free(et);
    }

    if (mkdirs_p(out_dir)) goto fail;
    if (snprintf(stage, sizeof stage, "%s/.staging", out_dir) >= (int)sizeof stage) { stage[0] = 0; NX_FAIL("output path too long"); }
    rm_tree_best_effort(stage);   // one a crash left

    char ver_dir[1300], final_dir[1300], exefs_dir[1400];
    if (ver > 0) {
        if (snprintf(ver_dir, sizeof ver_dir, "%s/updates/%u", stage, ver) >= (int)sizeof ver_dir ||
            snprintf(final_dir, sizeof final_dir, "%s/updates/%u", out_dir, ver) >= (int)sizeof final_dir) NX_FAIL("output path too long");
    } else {
        if (snprintf(ver_dir, sizeof ver_dir, "%s/base", stage) >= (int)sizeof ver_dir ||
            snprintf(final_dir, sizeof final_dir, "%s/base", out_dir) >= (int)sizeof final_dir) NX_FAIL("output path too long");
    }
    if (snprintf(exefs_dir, sizeof exefs_dir, "%s/exefs", ver_dir) >= (int)sizeof exefs_dir) NX_FAIL("output path too long");
    if (progress) progress(user, "exefs", 0, total);
    if (extract_pfs0_dir(exe_nca, exe_sec, exefs_dir, &done, total, progress, user)) goto fail;

    // Control NACP (optional: display version and supported languages)
    extract_control_nacp(upd && upd->control[0] ? upd : base, ver_dir);

    // Write nsp-direct.tsv atomically
    {
        char mtmp[1400], mdst[1400];
        if (snprintf(mtmp, sizeof mtmp, "%s/nsp-direct.tsv.partial", out_dir) >= (int)sizeof mtmp ||
            snprintf(mdst, sizeof mdst, "%s/nsp-direct.tsv", out_dir) >= (int)sizeof mdst)
            NX_FAIL("output path too long");
        FILE *mf = fopen(mtmp, "wb");
        if (!mf) NX_FAIL("cannot create %s: %s", mtmp, strerror(errno));
        fprintf(mf, "format\t1\n");
        fprintf(mf, "title_id\t%016llX\n", (unsigned long long)base_tid);
        fprintf(mf, "version\t%u\n", ver);
        if (base_path) fprintf(mf, "base\t%s\n", base_path);
        if (upd_path) fprintf(mf, "update\t%s\n", upd_path);
        for (int i = 0; i < naoc; i++)
            fprintf(mf, "aoc\t%d\t%016llX\t%s\n", aocs[i].index, (unsigned long long)aocs[i].tid, aocs[i].path);
        int ferr = ferror(mf);
        if (fflush(mf)) ferr = 1;
        if (fsync(fileno(mf))) ferr = 1;
        if (fclose(mf)) ferr = 1;
        if (ferr) { unlink(mtmp); NX_FAIL("failed writing %s", mtmp); }
        // Only now the earlier version's base/ and updates/ go, so DumpLayout sees only this version, and the staged one takes their place
        char old[1400];
        if (snprintf(old, sizeof old, "%s/base", out_dir) < (int)sizeof old) rm_tree_best_effort(old);
        if (snprintf(old, sizeof old, "%s/updates", out_dir) < (int)sizeof old) rm_tree_best_effort(old);
        if (ver > 0) {
            if (snprintf(old, sizeof old, "%s/updates", out_dir) >= (int)sizeof old || mkdirs_p(old)) { unlink(mtmp); NX_FAIL("cannot create %s/updates", out_dir); }
        }
        if (nx_move_tree(ver_dir, final_dir, NX_MOVE_ANY)) { unlink(mtmp); goto fail; }   // PEANUTS: file by file where the folder will not move (#2524)
        unlink(mdst);
        if (rename(mtmp, mdst)) { unlink(mtmp); NX_FAIL("rename %s -> %s failed: %s", mtmp, mdst, strerror(errno)); }
    }

    rc = 0;
fail:
    if (stage[0]) rm_tree_best_effort(stage);
    if (has_upd_prog) nx_nca_close(&upd_prog);
    if (has_base_prog) nx_nca_close(&base_prog);
    if (src) {
        for (int i = 0; i < n_inputs; i++) {
            nx_titles_free(src[i].ts, src[i].n);
            nx_container_close(&src[i].c);
        }
        free(src);
    }
    free(aocs);
    return rc;
}

// ---- Direct encrypted RomFS reader handle (NxRomfs)

struct NxRomfs {
    NxContainer c[DIRECT_MAX_FILES];
    int nc;
    NxTitle *ts[DIRECT_MAX_FILES];
    int nts[DIRECT_MAX_FILES];
    NxNca base, upd;
    int has_base, has_upd;
    NxNca *top;
    int sec;
    uint64_t n;
    NxRomfsEnt *e;
    uint64_t *offs;      // per-entry NCA section offset for files (0 for dirs)
    char *names;
    uint64_t pool_size;
};

static int count_nx_tree(const NxNode *d, uint64_t *n, uint64_t *names, uint64_t *dirs) {
    ++*dirs;
    for (int i = 0; i < d->nkids; i++) {
        const NxNode *k = d->kids[i];
        size_t l = strlen(k->name);
        if (!l || l > 0x300 || memchr(k->name, '/', l) || !strcmp(k->name, ".") || !strcmp(k->name, "..")) return -1;
        ++*n;
        *names += l;
        if (k->is_dir && count_nx_tree(k, n, names, dirs)) return -1;
    }
    return 0;
}

static int build_flat_index(NxRomfs *r, const NxNode *root) {
    uint64_t n = 1, names = 0, dirs = 0;
    if (count_nx_tree(root, &n, &names, &dirs)) { nx_err("RomFS contains an invalid entry name"); return -1; }
    if (n > UINT32_MAX || names > UINT32_MAX) { nx_err("RomFS has too many entries"); return -1; }
    const NxNode **queue = malloc(sizeof *queue * (size_t)dirs);
    uint64_t *ent_of = malloc(sizeof *ent_of * (size_t)dirs);
    r->e = calloc((size_t)n, sizeof *r->e);
    r->offs = calloc((size_t)n, sizeof *r->offs);
    r->names = malloc((size_t)(names ? names : 1));
    if (!queue || !ent_of || !r->e || !r->offs || !r->names) {
        free(queue); free(ent_of); nx_err("out of memory"); return -1;
    }
    r->n = n;
    r->pool_size = names;
    r->e[0].is_dir = 1;
    uint64_t at = 0, k = 1, qh = 0, qt = 0;
    queue[qt] = root; ent_of[qt++] = 0;
    while (qh < qt) {
        const NxNode *d = queue[qh];
        uint64_t me = ent_of[qh++];
        r->e[me].first = k;
        r->e[me].size = (uint64_t)d->nkids;
        for (int j = 0; j < d->nkids; j++, k++) {
            const NxNode *c = d->kids[j];
            size_t nl = strlen(c->name);
            NxRomfsEnt *x = &r->e[k];
            x->name_off = (uint32_t)at;
            x->name_len = (uint16_t)nl;
            memcpy(r->names + at, c->name, nl);
            at += nl;
            if (c->is_dir) {
                x->is_dir = 1;
                queue[qt] = c; ent_of[qt++] = k;
            } else {
                x->is_dir = 0;
                x->size = c->size;
                r->offs[k] = c->off;
            }
        }
    }
    free(queue);
    free(ent_of);
    return 0;
}

void nximport_romfs_close(NxRomfs *r) {
    if (!r) return;
    if (r->has_upd) nx_nca_close(&r->upd);
    if (r->has_base) nx_nca_close(&r->base);
    for (int i = 0; i < r->nc; i++) {
        nx_titles_free(r->ts[i], r->nts[i]);
        nx_container_close(&r->c[i]);
    }
    free(r->e);
    free(r->offs);
    free(r->names);
    free(r);
}

NxRomfs *nximport_romfs_open(const char *spec) {
    NxRomfs *r = NULL;
    NxNode *tree = NULL;
    char parts[2048];
    int aoc = -1;

    pthread_mutex_lock(&g_direct_mu);
    if (!spec || strncmp(spec, "nsp:", 4) || strlen(spec + 4) >= sizeof parts) {
        nx_err("not a dump spec (expected nsp:<file>[|<file>...])");
        goto fail;
    }
    if (ensure_keys_locked()) goto fail;
    if (!(r = calloc(1, sizeof *r))) { nx_err("out of memory"); goto fail; }
    for (int i = 0; i < DIRECT_MAX_FILES; i++) r->c[i].fd = -1;

    strcpy(parts, spec + 4);
    for (char *p = parts, *next; p; p = next) {
        if ((next = strchr(p, '|'))) *next++ = 0;
        if (!strncmp(p, "aoc/", 4) && p[4] && strspn(p + 4, "0123456789") == strlen(p + 4) && !next) {
            if (strlen(p + 4) > 4) NX_FAIL("no add-on content %s in the dump", p + 4);
            aoc = atoi(p + 4);
            break;
        }
        if (!*p) NX_FAIL("empty file path in dump spec");
        if (r->nc == DIRECT_MAX_FILES) NX_FAIL("more than %d files in dump spec", DIRECT_MAX_FILES);
        NxContainer *c = &r->c[r->nc];
        if (nx_container_open_rt(c, p, -1)) { c->fd = -1; goto fail; }
        r->nc++;
        char ncz[256] = "";
        if (has_ncz(c, ncz, sizeof ncz))
            NX_FAIL("%s is a compressed dump (NSZ / XCZ: %s), which cannot be read directly", leaf_of(p), ncz);
        if (nx_container_titles(c, &r->ts[r->nc - 1], &r->nts[r->nc - 1])) goto fail;
    }
    if (!r->nc) NX_FAIL("no file in dump spec");

    if (aoc >= 0) {
        const NxTitle *t = NULL;
        for (int i = 0; i < r->nc && !t; i++)
            for (int k = 0; k < r->nts[i] && !t; k++)
                if (r->ts[i][k].kind == 2 && (int)(r->ts[i][k].title_id & 0xfff) == aoc) t = &r->ts[i][k];
        if (!t) NX_FAIL("no add-on content %d in the dump", aoc);
        if (open_direct_nca(&r->base, t, t->data, "add-on data")) goto fail;
        r->has_base = 1; r->top = &r->base; r->sec = nx_nca_find_section(r->top, NX_FS_ROMFS);
        if (r->sec < 0) NX_FAIL("add-on %016llx has no RomFS", (unsigned long long)t->title_id);
        if (!crypt_supported(r->top, r->sec, 0, "add-on")) goto fail;
    } else {
        const NxTitle *base = NULL, *upd = NULL;
        for (int i = 0; i < r->nc; i++)
            for (int k = 0; k < r->nts[i]; k++)
                if (r->ts[i][k].kind == 0 && !base) base = &r->ts[i][k];
        uint64_t app = base ? base->title_id : 0;
        for (int i = 0; i < r->nc; i++)
            for (int k = 0; k < r->nts[i]; k++) {
                const NxTitle *x = &r->ts[i][k];
                if (x->kind == 1 && (!app || x->app_id == app) && (!upd || x->version > upd->version)) upd = x;
            }
        if (!base && !upd) NX_FAIL("no base or update of a game in the dump");
        int brom = -1, urom = -1;
        const char *role = "base";
        if (base) { if (open_direct_nca(&r->base, base, base->program, "base program")) goto fail; r->has_base = 1; brom = nx_nca_find_section(&r->base, NX_FS_ROMFS); }
        if (upd) { if (open_direct_nca(&r->upd, upd, upd->program, "update program")) goto fail; r->has_upd = 1; urom = nx_nca_find_section(&r->upd, NX_FS_ROMFS); }
        if (urom >= 0) {
            r->top = &r->upd; r->sec = urom; role = "update";
            if (r->upd.sec[urom].crypt_type == 4) {
                if (brom < 0) NX_FAIL("the update v%u patches the base game's RomFS: the base dump must be among the files", upd->version);
                if (!crypt_supported(&r->base, brom, 0, "base")) goto fail;
                if (nx_nca_set_base(&r->upd, urom, &r->base, brom)) goto fail;
            }
        } else if (brom >= 0) {
            r->top = &r->base; r->sec = brom;
            if (r->base.sec[brom].sparse) NX_FAIL("the base dump's RomFS is sparse: the update dump must be among the files");
        } else NX_FAIL("the game has no RomFS");
        if (!crypt_supported(r->top, r->sec, 1, role)) goto fail;
    }

    if (nx_sec_share(r->top, r->sec)) goto fail;
    if (!(tree = nx_romfs_tree(r->top, r->sec))) goto fail;
    if (build_flat_index(r, tree)) goto fail;
    nx_node_free(tree);
    pthread_mutex_unlock(&g_direct_mu);
    return r;

fail:
    nx_node_free(tree);
    nximport_romfs_close(r);
    pthread_mutex_unlock(&g_direct_mu);
    return NULL;
}

uint64_t nximport_romfs_count(const NxRomfs *r) { return r ? r->n : 0; }
const NxRomfsEnt *nximport_romfs_entries(const NxRomfs *r) { return r ? r->e : NULL; }
const char *nximport_romfs_names(const NxRomfs *r, uint64_t *pool_size) {
    if (pool_size) *pool_size = r ? r->pool_size : 0;
    return r ? r->names : NULL;
}

int64_t nximport_romfs_find(const NxRomfs *r, const char *rel_path) {
    if (!r || !r->n) return -1;
    if (!rel_path) return 0;
    uint64_t k = 0;
    const char *p = rel_path;
    while (*p) {
        while (*p == '/' || *p == '\\') p++;
        if (!*p) break;
        const char *end = p;
        while (*end && *end != '/' && *end != '\\') end++;
        size_t len = (size_t)(end - p);
        if (!(len == 1 && p[0] == '.')) {
            if (!r->e[k].is_dir) return -1;
            uint64_t lo = r->e[k].first, hi = lo + r->e[k].size;
            int found = 0;
            while (lo < hi) {
                uint64_t mid = lo + (hi - lo) / 2;
                const NxRomfsEnt *x = &r->e[mid];
                int c = memcmp(r->names + x->name_off, p, x->name_len < len ? x->name_len : len);
                if (!c) c = (x->name_len > len) - (x->name_len < len);
                if (!c) { k = mid; found = 1; break; }
                if (c < 0) lo = mid + 1; else hi = mid;
            }
            if (!found) return -1;
        }
        p = end;
    }
    return (int64_t)k;
}

int64_t nximport_romfs_read(const NxRomfs *r, uint64_t idx, uint64_t off, void *buf, size_t len) {
    if (!r || idx >= r->n || r->e[idx].is_dir) { nx_err("invalid RomFS file entry"); return -1; }
    uint64_t sz = r->e[idx].size;
    if (off >= sz || !len) return 0;
    if (len > sz - off) len = (size_t)(sz - off);
    if (nx_sec_read_tc(r->top, r->sec, r->offs[idx] + off, buf, len, NULL)) return -1;
    return (int64_t)len;
}

int64_t nximport_romfs_read_file(const char *spec, const char *rel_path, void *buf, size_t max_len) {
    NxRomfs *r = nximport_romfs_open(spec);
    if (!r) return -1;
    int64_t idx = nximport_romfs_find(r, rel_path);
    if (idx < 0 || r->e[idx].is_dir) {
        nx_err("%s: %s not found", spec, rel_path ? rel_path : "");
        nximport_romfs_close(r);
        return -1;
    }
    int64_t got = nximport_romfs_read(r, (uint64_t)idx, 0, buf, max_len);
    nximport_romfs_close(r);
    return got;
}
