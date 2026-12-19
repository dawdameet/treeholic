#ifndef TREEHOLIC_INDEX_H
#define TREEHOLIC_INDEX_H

#include "arena.h"
#include "format.h"
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    char     name[128];
    uint32_t sig_start;
    uint32_t sig_end;
    uint32_t body_start;
    uint32_t body_end;
    uint32_t doc_start;
    uint16_t doc_len;
    uint8_t  kind;
    uint8_t  parent_sym_idx;
} ThParsedSymbol;

typedef struct {
    char     target[256]; /* raw import path or module name */
    uint16_t weight;      /* edge weight (e.g. 100 for direct import) */
} ThParsedImport;

typedef struct {
    uint32_t   file_id;
    char      *rel_path;
    uint8_t    lang_id;
    uint8_t    flags;
    uint32_t   byte_size;
    uint32_t   line_count;
    uint32_t   token_len;
    uint64_t   mtime_ns;
    uint64_t   content_hash;
    ThParsedSymbol *symbols;
    uint32_t   sym_count;
    /* Sorted unique 24-bit trigrams in this file */
    uint32_t  *trigrams;
    uint32_t   trigram_count;
    /* Identifier term counts */
    char     **terms;
    uint16_t  *term_tfs;
    uint32_t   term_count;
    /* Resolved outgoing file_ids (filled during query/compaction if known) */
    uint32_t  *out_edges;
    uint16_t  *out_weights;
    uint32_t   out_edge_count;
} ThOverlayFile;

typedef struct {
    uint8_t       *tombstones;     /* bitset of size ceil(base_file_count / 8) */
    uint32_t       tombstone_cap;  /* in files */
    ThOverlayFile *entries;
    uint32_t       entry_count;
    uint32_t       entry_cap;
    uint32_t       dirty_count;
    uint64_t       seq;            /* monotonic overlay mutation counter */
} ThOverlay;

typedef struct {
    uint32_t hash32;
    uint32_t val_plus_1; /* 0 = empty, else index + 1 */
} ThPathSlot;

typedef struct {
    ThPathSlot *slots;
    uint32_t    cap; /* power of 2 */
} ThPathMap;

typedef struct {
    uint64_t    hash;
    const char *key;
    uint32_t    key_len;
    uint32_t    file_id;
    uint32_t    next;
} ThImpItem;

typedef struct {
    pthread_rwlock_t rwlock;
    pthread_mutex_t  compact_lock;
} ThIndexLock;

typedef struct {
    int            fd;
    void          *map_base;
    size_t         map_size;
    const ThHeader *hdr;
    const char     *strtab;
    uint64_t       strtab_size;
    const ThTreeNode *nodes;
    const ThFileMeta *files;
    const ThSymbolOutline *symbols;
    /* CSR graph slices */
    const uint32_t *fwd_row_ptr;
    const uint32_t *fwd_targets;
    const uint16_t *fwd_weights;
    const uint32_t *rev_row_ptr;
    const uint32_t *rev_targets;
    const uint16_t *rev_weights;
    /* Trigram index */
    const ThTrigramEntry *trigrams;
    const uint8_t  *trigram_postings;
    uint64_t       trigram_postings_size;
    /* BM25 index */
    const ThBm25TermEntry *bm25_terms;
    const ThBm25Posting   *bm25_postings;
    uint64_t       bm25_postings_size;
    /* Fast O(1) lookup tables (built on open) */
    ThPathMap      file_map;
    ThPathMap      node_map;
    uint64_t       base_token_len_sum;
    uint32_t      *imp_head;
    ThImpItem     *imp_items;
    uint32_t       imp_mask;
    /* Workspace root, overlay, and concurrency lock */
    char           *root_dir;
    char           *index_path;
    ThOverlay      overlay;
    ThIndexLock   *lock;
} ThIndex;

typedef struct {
    uint64_t generation;
    uint32_t nodes;
    uint32_t files;
    uint32_t symbols;
    uint32_t edges;
    uint32_t trigrams;
    uint32_t bm25_terms;
    uint32_t overlay_entries;
    uint32_t dirty_count;
} ThIndexStatus;

typedef struct ThWatcher ThWatcher;

/* Query request / response types */

typedef struct {
    const char *path; /* NULL if no anchor */
    uint32_t    line; /* 0 if file-level */
} ThAnchor;

typedef struct {
    const char *query;
    ThAnchor    anchor;
    const char *subtree; /* relative directory prefix, or NULL */
    uint32_t    k;
} ThLocateReq;

typedef struct {
    const char *path;
    const char *symbol;
    uint8_t     kind;
    uint32_t    start_line;
    uint32_t    end_line;
    double      score;
    const char *reasons[4];
    uint32_t    reason_count;
} ThLocateHit;

typedef struct {
    ThLocateHit *hits;
    uint32_t     count;
} ThLocateResp;

typedef enum {
    TH_SCOPE_GLOBAL     = 0,
    TH_SCOPE_SUBTREE    = 1,
    TH_SCOPE_GRAPH_2HOP = 2
} ThGrepScope;

typedef struct {
    const char  *pattern;
    bool         regex;
    ThAnchor     anchor;
    ThGrepScope  scope;
    const char  *subtree;
    uint32_t     max_hits;
} ThGrepReq;

typedef struct {
    const char *path;
    uint32_t    line;
    uint32_t    col;
    const char *snippet;
    const char *enclosing_symbol;
} ThGrepHit;

typedef struct {
    ThGrepHit *hits;
    uint32_t   count;
    uint32_t   files_scanned;
    bool       truncated;
} ThGrepResp;

typedef struct {
    const char *path;
    uint32_t    start_line;
    uint32_t    end_line;
} ThTargetSpan;

typedef struct {
    const ThTargetSpan *targets;
    uint32_t            target_count;
    const char         *query;
    uint32_t            budget_tokens;
    bool                include_tests;
} ThPackReq;

typedef struct {
    uint8_t     ring; /* 0, 1, or 2 */
    const char *path;
    uint32_t    start_line;
    uint32_t    end_line;
    const char *mode; /* "body" or "signature" */
    const char *content;
    uint32_t    tokens;
} ThPackBlock;

typedef struct {
    ThPackBlock *blocks;
    uint32_t     block_count;
    uint32_t     used_tokens;
    uint32_t     omitted_candidates;
} ThPackResp;

typedef struct {
    const char *path;
    uint32_t    line;   /* 1-indexed line (0 if selecting by symbol) */
    const char *symbol; /* optional symbol name */
} ThExtractReq;

typedef struct {
    bool        found;
    const char *path;
    const char *symbol;
    uint8_t     kind;
    uint32_t    start_line;
    uint32_t    end_line;
    uint32_t    tokens;
    const char *content;
} ThExtractResp;

typedef struct {
    const char *subtree;   /* optional dir prefix */
    const char *pattern;   /* optional glob/substring filter */
    uint32_t    max_depth; /* relative depth (default 2 when pattern empty) */
    uint32_t    limit;     /* max entries (default 150) */
} ThTreeReq;

typedef struct {
    const char *path;
    bool        is_dir;
    uint16_t    depth;
    uint32_t    files;
    uint32_t    lines;
    uint32_t    tokens;
} ThTreeEntry;

typedef struct {
    ThTreeEntry *entries;
    uint32_t     count;
    uint32_t     total_files;
    uint32_t     total_lines;
    uint64_t     total_tokens;
} ThTreeResp;

/* Lifecycle & building */
int th_index_build(const char *root_dir, const char *out_index_path, uint64_t generation);
int th_index_open(ThIndex *idx, const char *root_dir, const char *index_path);
void th_index_close(ThIndex *idx);

/* Incremental overlay operations */
int th_index_update_file(ThIndex *idx, const char *rel_path);
int th_index_remove_file(ThIndex *idx, const char *rel_path);
int th_index_compact(ThIndex *idx);
void th_index_get_status(const ThIndex *idx, ThIndexStatus *out);

/* Fast path lookup helpers (caller holds rdlock or wrlock) */
uint32_t th_index_find_base_file(const ThIndex *idx, const char *rel_path);
uint32_t th_index_find_node(const ThIndex *idx, const char *rel_path, size_t len);

/* Background inotify watcher */
int th_watcher_start(ThIndex *idx, uint32_t debounce_ms, uint32_t compact_threshold,
                     ThWatcher **out_watcher);
void th_watcher_stop(ThWatcher *watcher);

/* Queries (results allocated in caller-provided Arena) */
int th_query_locate(const ThIndex *idx, const ThLocateReq *req, Arena *arena, ThLocateResp *resp);
int th_query_grep_cone(const ThIndex *idx, const ThGrepReq *req, Arena *arena, ThGrepResp *resp);
int th_query_pack(const ThIndex *idx, const ThPackReq *req, Arena *arena, ThPackResp *resp);
int th_query_extract(const ThIndex *idx, const ThExtractReq *req, Arena *arena, ThExtractResp *resp);
int th_query_tree(const ThIndex *idx, const ThTreeReq *req, Arena *arena, ThTreeResp *resp);

/* Helpers */
const char *th_sym_kind_name(uint8_t kind);
const char *th_lang_name(uint8_t lang);

#endif
