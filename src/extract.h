#ifndef TREEHOLIC_EXTRACT_H
#define TREEHOLIC_EXTRACT_H

#include "arena.h"
#include "index.h"
#include <stddef.h>
#include <stdint.h>

typedef struct {
    ThParsedSymbol *symbols;
    uint32_t        sym_count;
    ThParsedImport *imports;
    uint32_t        import_count;
    char          **terms;
    uint16_t       *term_tfs;
    uint32_t        term_count;
    uint32_t        token_len;
    uint32_t       *trigrams;
    uint32_t        trigram_count;
    uint32_t        line_count;
} ThExtractedFile;

uint8_t th_detect_language(const char *rel_path);
uint8_t th_detect_file_flags(const char *rel_path);
bool    th_is_binary_buffer(const uint8_t *buf, size_t len);

typedef struct ThExtractCtx ThExtractCtx;

ThExtractCtx *th_extract_ctx_new(void);
void          th_extract_ctx_free(ThExtractCtx *ctx);

/*
 * Extract outlines, imports, split-identifier BM25 terms, and unique sorted trigrams
 * from source buffer `buf` of length `len`. All outputs are allocated in `arena`.
 */
int th_extract_file_with_ctx(
    ThExtractCtx *ctx,
    const char *rel_path,
    uint8_t lang_id,
    uint8_t flags,
    const uint8_t *buf,
    size_t len,
    Arena *arena,
    ThExtractedFile *out
);

int th_extract_file(
    const char *rel_path,
    uint8_t lang_id,
    const uint8_t *buf,
    size_t len,
    Arena *arena,
    ThExtractedFile *out
);

/* Tokenize a query string using the same camelCase/snake_case splitting as indexing */
uint32_t th_tokenize_query(const char *query, Arena *arena, char ***out_terms);

#endif
