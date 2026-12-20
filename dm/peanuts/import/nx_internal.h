// libnximport internals: keys, containers (PFS0/NSP, HFS0/XCI, a bare NCA), NCA sections (none/CTR/BKTR, compressed), PFS0 and RomFS trees, CNMT titles.
#ifndef NX_INTERNAL_H
#define NX_INTERNAL_H
#include <stddef.h>
#include <stdint.h>
#include "nx_crypto.h"
#include "nx_compat.h"

#define NX_CHUNK (1u << 20)   // 1 MiB: the progress callback's step and the extract buffer (the writer's pipeline chunks are PIPE_CHUNK in nximport.c)
#define NX_FS_ROMFS 0         // NCA fs header FsType
#define NX_FS_PFS0 1

void nx_err(const char *fmt, ...) __attribute__((format(printf, 1, 2)));   // sets nximport_last_error()
#define NX_FAIL(...) do { nx_err(__VA_ARGS__); goto fail; } while (0)
// PEANUTS: moves a file or a folder into place (nx_direct.c): by one rename, else entry by entry, a file that will not move copied. 0, or -1 with nx_err set
enum { NX_MOVE_ANY = 0, NX_MOVE_FILES = 1, NX_MOVE_COPY = 2 };   // NX_MOVE_FILES: no rename of a folder; NX_MOVE_COPY: no rename at all (the fallbacks, for the test)
int nx_move_tree(const char *src, const char *dst, int how);

// ---- keys (nximport_keys)
typedef struct NxTitleKey { uint8_t rights[16], key[16]; } NxTitleKey;
typedef struct NxKeys {
    int loaded;
    uint8_t header_key[32]; int has_header_key;
    uint8_t kaek[3][32][16]; uint8_t has_kaek[3][32];   // [application, ocean, system][generation]
    uint8_t titlekek[32][16]; uint8_t has_titlekek[32];
    NxTitleKey *tk; int ntk;                             // title.keys
} NxKeys;
extern NxKeys nx_keys;
int nx_hex(const char *s, uint8_t *out, size_t n);       // exactly 2n hex digits → bytes; 0 ok
int nx_hex_prefix(const char *s, uint8_t out[16]);       // the 32 hex digits a name starts with (an NCA id) → bytes; 0 ok

// ---- containers
typedef struct NxEntry { char name[0x100]; uint64_t off, size; } NxEntry;   // off: in the file
typedef struct NxContainer { int fd; char path[1024]; int kind; /* 0 nsp 1 xci 2 bare nca */ NxEntry *e; int n; NxTitleKey *tik; int ntik; int personal; /* tickets passed over: personalized (their title key is wrapped for one console) */ } NxContainer;
int nx_container_open(NxContainer *c, const char *path);
// The same for a reader that stays open while a game runs (dm/peanuts/peanuts_nsp.c): no sequential read-ahead hint (its reads are random), and with fd >= 0 the
// container reads a duplicate of that descriptor (the caller keeps its own; path is then only the name in messages)
int nx_container_open_rt(NxContainer *c, const char *path, int fd);
void nx_container_close(NxContainer *c);
const NxEntry *nx_container_find(const NxContainer *c, const char *name);
int nx_pread_all(int fd, void *buf, size_t n, uint64_t off);   // 0 ok (short read = error)

// ---- NCA
struct NxNca;
typedef struct NxReloc { uint64_t virt, phys, end; uint32_t patch; } NxReloc;
typedef struct NxSubsec { uint64_t off, end; uint32_t ctr_val; } NxSubsec;
typedef struct NxBktr { NxReloc *r; uint32_t nr; NxSubsec *s; uint32_t ns; uint64_t total; uint64_t tables_off; } NxBktr;
// PEANUTS: a sparse section (the fs header's SparseInfo @0x148, Atmosphère SparseStorage): virtual ranges of the section read from the NCA body at phys_base + phys (patch = 0)
// or as zeros (patch = 1, the storage index), each decrypted with the counter of its virtual position; no entries: the whole section is zeros
typedef struct NxSparse { NxReloc *r; uint32_t nr; uint64_t phys_base; } NxSparse;
// a compressed section (the fs header's CompressionInfo @0x178, LibHac/Atmosphère CompressedStorage): entries of the data level, sorted by virtual offset
typedef struct NxCompEntry { uint64_t virt, end, phys; uint32_t psize; uint8_t type; /* 0 none 1 zeros 3 LZ4 */ } NxCompEntry;
// a reader's scratch for compressed sections: the last decompressed LZ4 entry (cached = its index in comp->e) and the compressed bytes' buffer.
// One per thread: nx_sec_read_tc(..., cache) with a thread's own; NULL uses the section's built-in one (single-threaded callers). Free with nx_comp_cache_free.
typedef struct NxCompCache { const struct NxComp *comp; uint8_t *out, *in; size_t outcap, incap; uint32_t cached; } NxCompCache;
typedef struct NxComp { NxCompEntry *e; uint32_t n; uint64_t total, table_off; NxCompCache cache; int shared; /* nx_sec_share */ } NxComp;
void nx_comp_cache_free(NxCompCache *c);
// A check of a section's raw bytes against the hash layers its NCA carries (nx_verify.c, set by nx_sec_verify; the importer only, the run-time reader never
// sets one): read() is called after every nx_sec_read_raw of the section with the bytes read, from any thread, and fails (-1 with the reason) when they do
// not match; free() when the NCA is closed
typedef struct NxCheck {
    int (*read)(struct NxCheck *k, struct NxNca *n, int sec, uint64_t off, const uint8_t *buf, size_t len);
    void (*free)(struct NxCheck *k);
} NxCheck;
typedef struct NxSection {
    int present, fs_type /* NX_FS_ROMFS 0, NX_FS_PFS0 1 */, hash_type, crypt_type /* 1 none 2 xts 3 ctr 4 bktr */;
    uint64_t off, size;          // in the NCA
    uint8_t ctr[16];             // the section's counter template (bytes 0..8; 8..16 come from the offset)
    uint64_t data_off;           // the PFS0 header's or the RomFS header's offset in the section
    NxBktr *bktr; struct NxNca *base; int base_sec;
    int compressed;              // the header has a compression table (loaded on the first read: for a BKTR section it lives in the patched bytes)
    NxComp *comp;
    NxSparse *sparse;            // PEANUTS: the sparse layer's table (nx_nca_open), below everything else
    NxCheck *check;              // not NULL: every raw read is checked against the section's hash layers (nx_sec_verify)
} NxSection;
// An NCA whose bytes come from somewhere else than a plain file (an NCZ, nx_ncz.c): the reader asks it instead of reading fd. Set only by the importer
// (nximport.c); the run-time reader's copy of this file never has one.
typedef struct NxStore {
    uint64_t size;   // the NCA's size
    // the NCA's bytes [off, off + len) as the original NCA holds them (encrypted where it was): 0 ok
    int (*raw)(struct NxStore *s, uint64_t off, void *buf, size_t len);
    // the same range decrypted with AES-CTR key key and counter template tmpl (the counter of position off), when the store holds it so: 1 done,
    // 0 not held so (the reader then decrypts the raw bytes itself), -1 an error
    int (*plain)(struct NxStore *s, const uint8_t key[16], const uint8_t tmpl[16], uint64_t off, void *buf, size_t len);
    // where a read ending at or after off can end without splitting the store's unit (a compressed block), else off
    uint64_t (*unit_end)(struct NxStore *s, uint64_t off);
} NxStore;
typedef struct NxNca {
    int fd; uint64_t base_off, size; char id[0x41];
    uint8_t hdr[0xC00];
    uint64_t title_id; int content_type /* 0 program 1 meta 2 control 3 manual 4 data 5 public data */, key_gen, has_rights;
    NxAes key; uint8_t key_raw[16]; int key_ok; char key_why[160];
    NxSection sec[4];
    NxStore *store;              // not NULL: the NCA's bytes come from it (nx_nca_open_store), fd and base_off are unused
} NxNca;
int nx_nca_open(NxNca *n, const NxContainer *c, const NxEntry *e);
// the same for an NCA whose bytes a store gives (the store outlives the NCA; nx_nca_close does not close it)
int nx_nca_open_store(NxNca *n, const NxContainer *c, const NxEntry *e, NxStore *store);
void nx_nca_close(NxNca *n);
int nx_nca_find_section(const NxNca *n, int fs_type);   // the first section of that type (an ExeFS is the lowest PFS0), -1 none
int nx_nca_set_base(NxNca *patch, int sec, NxNca *base, int base_sec);   // a BKTR section's base RomFS section; loads the tables
// the section's bytes: decrypted, virtual for BKTR, and for a compressed section the data level [data_off, data_off + the decompressed size) decompressed
// (the hash layers before data_off stay raw, so the trees' data_off-relative offsets hold for every section)
int nx_sec_read(NxNca *n, int sec, uint64_t off, void *buf, size_t len);
int nx_sec_read_tc(NxNca *n, int sec, uint64_t off, void *buf, size_t len, NxCompCache *cache);   // the same with a caller's (thread's) scratch; needs nx_sec_prepare first
int nx_sec_read_raw(NxNca *n, int sec, uint64_t off, void *buf, size_t len);   // the same without the decompression (the bytes the hash layer covers)
int nx_sec_read_unchecked(NxNca *n, int sec, uint64_t off, void *buf, size_t len);   // nx_sec_read_raw without the section's own check (the check's reads)
// The section's hash layers (nx_verify.c, the importer only): the fs header against its SHA-256 in the NCA header, then a RomFS's IVFC levels or a PFS0's hash
// table, each block of a level against its hash one level up, from the master hash in the fs header down. From then on every raw read of the data level is
// checked against them as it is read (NxCheck); each block once. what names the file in the messages ("<file>: the update v131072"). 0 ok, also for a section
// that has no hash layers this reader knows (nothing is checked then); -1 when a level does not match or cannot be read: the file is damaged or incomplete.
// A patch (BKTR) section is set up after nx_nca_set_base: its levels are read through the patched image
int nx_sec_verify(NxNca *n, int sec, const char *what);
void nx_sec_check_count(const NxNca *n, int sec, uint64_t *checked, uint64_t *blocks);   // data blocks checked so far, of how many (0, 0: no check)
// Loads a compressed section's table now (it is otherwise loaded on the first read, which is not thread-safe). 0 ok; a plain section: nothing to do.
int nx_sec_prepare(NxNca *n, int sec);
// A run-time reader's cache of decoded LZ4 entries: one for the process, shared by every section that asked for it and by every thread (8 shards, each with its
// own lock and its least recently used entries; a read that covers an entry whole decodes straight into the caller's buffer and never enters it). NX_SHCACHE_BYTES
// is its size: 16 MiB did as well as 64 MiB on a replay of Echoes of Wisdom, and 4 MiB nearly as well.
// nx_sec_share: prepares the section and, when it is compressed, moves its partial reads to that cache; after it nx_sec_read / nx_sec_read_tc(..., NULL) on the
// section write nothing of its state and may run on any number of threads at once (a plain section's reads always may).
#define NX_SHCACHE_BYTES (16u << 20)
int nx_sec_share(NxNca *n, int sec);
#ifdef NX_TEST_HOOKS   // the tests only (defined for the test programs in CMakeLists.txt): not in the importer's library nor in the host
void nx_shcache_budget(size_t bytes);   // another size (entries held beyond it go as their shards are next written)
void nx_shcache_stats(uint64_t *hits, uint64_t *misses, uint64_t *held, uint64_t *entries);   // any pointer may be NULL
void nx_ncz_test_unlinked_refuses(int on);   // a solid NCZ's body file behaves as on storage that refuses writes to a file unlinked while open (issue #829)
#endif
// Chunking a read of [off, want_end) of a section (want_end <= limit): an end at or after want_end that does not split an LZ4 entry when one can be found
// before limit (so parallel readers never decompress one entry twice), else want_end. A plain section: want_end.
uint64_t nx_sec_chunk_end(NxNca *n, int sec, uint64_t off, uint64_t want_end, uint64_t limit);
// 1 when the virtual range of a BKTR section is one unbroken run of the base section's bytes (then *base_off is its start there), else 0
int nx_bktr_maps_to_base(const NxNca *n, int sec, uint64_t off, uint64_t size, uint64_t *base_off);

// ---- trees
typedef struct NxNode {
    char *name; int is_dir; struct NxNode **kids; int nkids, cap;
    uint64_t size; NxNca *nca; int sec; uint64_t off;   // a file: its bytes are section bytes [off, off + size)
    uint32_t id, name_off; uint64_t ext_off, ext_stored; int codec; uint8_t sha[32]; int shared, written;   // the .nup writer's fields
} NxNode;
NxNode *nx_node_new(const char *name, size_t nlen, int is_dir);
NxNode *nx_node_add(NxNode *dir, NxNode *kid);   // kids kept sorted by bytes (memcmp order; a repeated name is an error → NULL)
void nx_node_free(NxNode *n);
NxNode *nx_node_find(NxNode *root, const char *path);   // "a/b/c"
int nx_node_read(const NxNode *f, uint64_t off, void *buf, size_t len);
int nx_node_read_tc(const NxNode *f, uint64_t off, void *buf, size_t len, NxCompCache *cache);   // a thread's read (see nx_sec_read_tc)
NxNode *nx_pfs0_tree(NxNca *n, int sec);   // the files of a PFS0 section as one directory
NxNode *nx_romfs_tree(NxNca *n, int sec);  // the RomFS of a section (its root directory)
int nx_node_read_whole(const NxNode *f, uint8_t **out, size_t max);   // a small file in memory (malloc), -1 if bigger than max

// ---- LZ4 (nx_lz4.c): one block (no frame) into dst; the decoded length, -1 when malformed or not fitting
long nx_lz4_decompress(const uint8_t *src, size_t slen, uint8_t *dst, size_t dlen);

// ---- titles (CNMT)
// An HtmlDocument record of a base or update package (content type 4 in the CNMT; its NCA's own content type is Manual). The document number is
// 1..nhtml in CNMT order (id offset order): html1, html2, ... in the package's html/ tree. The CNMT's id offset names the program in a
// multi-program title (Super Mario 3D All-Stars' program 2 document has id offset 2); a package can hold more than one document of its program.
typedef struct NxHtmlDoc {
    char id[33]; uint8_t sha[32]; uint64_t size; uint8_t id_off; uint16_t doc;
} NxHtmlDoc;
typedef struct NxTitle {
    uint64_t title_id, app_id; int kind /* 0 base 1 update 2 dlc */; uint32_t version;
    char program[33], control[33], data[33];   // NCA ids (hex, "" none)
    uint8_t program_sha[32], control_sha[32], data_sha[32];   // their SHA-256 as the CNMT records it (the whole NCA's)
    uint64_t program_size, control_size, data_size;           // and their sizes
    NxHtmlDoc *html; int nhtml;                                 // HtmlDocument records of this program/package (malloc'd; free with nx_titles_free)
    uint32_t programs;                                          // a base's or an update's program indices (bit n: a Program record of index n), whichever is read
    const NxContainer *c; const NxEntry *meta;
    char name[256], publisher[256];
} NxTitle;
extern int nx_program, nx_program_max;   // the program index a base's and an update's records are read for (nximport_set_program; 0: the game itself); PEANUTS: nx_program_max,
                                         // the highest program index (1-15) a base or update CNMT read since names (nximport_write_nup_take writes programs 1 to it)
int nx_container_titles(NxContainer *c, NxTitle **out, int *count);   // every CNMT in the container (malloc'd array)
void nx_titles_free(NxTitle *ts, int n);                              // frees each title's html records and the array (NULL is fine)
int nx_title_control(const NxTitle *t, NxNca *control);               // opens the control NCA (-1 none)

// ---- NCZ (nx_ncz.c, the importer only): an NCA compressed by nsz and its kin, the content of an NSZ or XCZ. The first 0x4000 bytes are the NCA's
// own, the rest its decrypted body as zstd, solid (one stream) or in blocks; with the key and counter of every encrypted range, so the original NCA is
// rebuilt byte for byte (the bytes encrypted again). A block NCZ is read where it is; a solid one is unpacked once into a temporary file first.
typedef struct NxNcz NxNcz;
int nx_ncz_open(NxNcz **out, const NxContainer *c, const NxEntry *e);   // reads and checks the tables; 0 ok
void nx_ncz_close(NxNcz *z);                                            // also deletes its temporary file
NxStore *nx_ncz_store(NxNcz *z);
int nx_ncz_solid(const NxNcz *z);
uint64_t nx_ncz_body(const NxNcz *z);       // the bytes of its body (what nx_ncz_prepare decompresses)
int nx_ncz_keys(const NxNcz *z, const uint8_t key[16]);   // 1 when every encrypted range has this key
// Solid: decompressed into a temporary file in tmp_dir (made when missing), which the store reads from then on. Block: every block read once. Either way
// sha is the rebuilt NCA's SHA-256. tick(user, bytes) is called on this thread as the body goes by. 0 ok. tmp_dir NULL: a solid NCZ is only hashed (and
// cannot be read afterwards)
int nx_ncz_prepare(NxNcz *z, const char *tmp_dir, uint8_t sha[32], void (*tick)(void *user, uint64_t bytes), void *user);
void nx_ncz_thread_done(void);              // frees this thread's block cache (the writer's threads free theirs when they end)
// Stop (nximport_cancel): the long loops look at it and fail with "the import was stopped"
extern _Atomic int nx_stop;
#endif
