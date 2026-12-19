#ifndef TREEHOLIC_FORMAT_H
#define TREEHOLIC_FORMAT_H

#include <stdint.h>

#define TH_MAGIC "THOLIDX\0"
#define TH_FORMAT_VERSION 1u
#define TH_ALIGN_64(x) (((uint64_t)(x) + 63ULL) & ~63ULL)

typedef enum {
    TH_SEC_STRTAB = 0,
    TH_SEC_TREENODES = 1,
    TH_SEC_FILES = 2,
    TH_SEC_SYMBOLS = 3,
    TH_SEC_GRAPH_CSR = 4,
    TH_SEC_TRIGRAMS = 5,
    TH_SEC_BM25 = 6,
    TH_SEC_COUNT = 7
} ThSectionId;

typedef struct {
    uint64_t offset;
    uint64_t size;
} ThSectionDesc;

/* 192-byte header (multiple of 64 bytes) */
typedef struct {
    char          magic[8];          /* "THOLIDX\0" */
    uint32_t      version;           /* TH_FORMAT_VERSION */
    uint32_t      flags;             /* reserved */
    uint64_t      generation;        /* monotonic generation ID */
    uint64_t      created_ns;        /* UNIX timestamp ns */
    uint32_t      node_count;        /* total TreeNode entries */
    uint32_t      file_count;        /* total FileMeta entries */
    uint32_t      symbol_count;      /* total SymbolOutline entries */
    uint32_t      edge_count;        /* total forward CSR edges */
    uint32_t      trigram_count;     /* distinct trigrams */
    uint32_t      bm25_term_count;   /* distinct BM25 terms */
    uint32_t      root_str_off;      /* indexed root path in STRTAB */
    uint32_t      reserved0;
    ThSectionDesc sections[TH_SEC_COUNT]; /* 7 * 16 = 112 bytes */
    uint32_t      header_crc32;      /* CRC32C of header before this field */
    uint32_t      body_crc32;        /* CRC32C of payload after header */
    uint8_t       pad[8];            /* pad to 192 bytes */
} ThHeader;

_Static_assert(sizeof(ThHeader) == 192, "ThHeader must be 192 bytes");

typedef enum {
    TH_NODE_DIR = 0,
    TH_NODE_FILE = 1
} ThNodeKind;

enum {
    TH_FLAG_TEST      = 1u << 0,
    TH_FLAG_VENDORED  = 1u << 1,
    TH_FLAG_GENERATED = 1u << 2,
    TH_FLAG_CONFIG    = 1u << 3
};

typedef struct {
    uint32_t parent_id;      /* UINT32_MAX for root */
    uint32_t t_in;           /* DFS entry index (also index in TREENODES) */
    uint32_t t_out;          /* DFS exit index */
    uint16_t depth;          /* Depth from root (root=0) */
    uint8_t  kind;           /* ThNodeKind */
    uint8_t  flags;          /* TH_FLAG_* */
    uint32_t name_off;       /* Relative path in STRTAB */
    uint32_t file_id;        /* Index into FILES (UINT32_MAX if dir) */
    uint32_t first_sym;      /* Start index in SYMBOLS */
    uint32_t sym_count;      /* Count in SYMBOLS */
    uint64_t content_hash;   /* File hash */
} ThTreeNode;

_Static_assert(sizeof(ThTreeNode) == 40, "ThTreeNode must be 40 bytes");

typedef enum {
    TH_LANG_UNKNOWN = 0,
    TH_LANG_C       = 1,
    TH_LANG_PYTHON  = 2,
    TH_LANG_JS_TS   = 3,
    TH_LANG_RUST    = 4,
    TH_LANG_GO      = 5,
    TH_LANG_ZIG     = 6,
    TH_LANG_MARKDOWN = 7,
    TH_LANG_CONFIG  = 8
} ThLangId;

typedef struct {
    uint32_t node_id;        /* Index in TREENODES */
    uint32_t byte_size;      /* Source byte size */
    uint32_t line_count;     /* Total lines */
    uint32_t token_len;      /* Split-identifier count (BM25 doc length) */
    uint64_t mtime_ns;       /* Modification timestamp */
    uint32_t path_off;       /* Relative path in STRTAB */
    uint8_t  lang_id;        /* ThLangId */
    uint8_t  flags;          /* TH_FLAG_* */
    uint16_t reserved;
} ThFileMeta;

_Static_assert(sizeof(ThFileMeta) == 32, "ThFileMeta must be 32 bytes");

typedef enum {
    TH_SYM_FUNCTION  = 0,
    TH_SYM_METHOD    = 1,
    TH_SYM_STRUCT    = 2,
    TH_SYM_CLASS     = 3,
    TH_SYM_INTERFACE = 4,
    TH_SYM_TRAIT     = 5,
    TH_SYM_ENUM      = 6,
    TH_SYM_TYPE      = 7,
    TH_SYM_CONST     = 8,
    TH_SYM_MODULE    = 9
} ThSymKind;

typedef struct {
    uint32_t file_id;
    uint32_t name_off;       /* Symbol name in STRTAB */
    uint32_t sig_start;      /* Byte offset of signature start */
    uint32_t sig_end;        /* Byte offset of signature end */
    uint32_t body_start;     /* Byte offset of body start */
    uint32_t body_end;       /* Byte offset of body end */
    uint32_t doc_start;      /* Byte offset of leading docstring */
    uint16_t doc_len;        /* Byte length of docstring */
    uint8_t  kind;           /* ThSymKind */
    uint8_t  parent_sym_idx; /* 0xFF if top-level */
} ThSymbolOutline;

_Static_assert(sizeof(ThSymbolOutline) == 32, "ThSymbolOutline must be 32 bytes");

/*
 * GRAPH_CSR layout:
 *   uint32_t fwd_row_ptr[file_count + 1]
 *   uint32_t fwd_targets[edge_count]
 *   uint16_t fwd_weights[edge_count] (padded to 4-byte boundary)
 *   uint32_t rev_row_ptr[file_count + 1]
 *   uint32_t rev_targets[edge_count]
 *   uint16_t rev_weights[edge_count] (padded to 4-byte boundary)
 */

typedef struct {
    uint32_t trigram;        /* 24-bit trigram value (sorted ascending) */
    uint32_t posting_off;    /* Byte offset into postings payload */
    uint32_t posting_len;    /* Byte length of delta-varint stream */
    uint32_t doc_freq;       /* Number of files containing trigram */
} ThTrigramEntry;

_Static_assert(sizeof(ThTrigramEntry) == 16, "ThTrigramEntry must be 16 bytes");

typedef struct {
    uint32_t term_off;       /* Term string offset in STRTAB */
    uint32_t term_len;       /* Term string byte length */
    uint32_t posting_off;    /* Byte offset into BM25 postings payload */
    uint32_t doc_freq;       /* Number of files containing term */
} ThBm25TermEntry;

_Static_assert(sizeof(ThBm25TermEntry) == 16, "ThBm25TermEntry must be 16 bytes");

typedef struct {
    uint32_t file_id;
    uint16_t tf;
    uint16_t reserved;
} ThBm25Posting;

_Static_assert(sizeof(ThBm25Posting) == 8, "ThBm25Posting must be 8 bytes");

#endif
