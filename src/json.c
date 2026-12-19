#include "json.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

void th_json_print_str(FILE *out, const char *s) {
    if (!s) {
        fputs("null", out);
        return;
    }
    fputc('"', out);
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        unsigned char c = *p;
        switch (c) {
            case '"':  fputs("\\\"", out); break;
            case '\\': fputs("\\\\", out); break;
            case '\b': fputs("\\b", out); break;
            case '\f': fputs("\\f", out); break;
            case '\n': fputs("\\n", out); break;
            case '\r': fputs("\\r", out); break;
            case '\t': fputs("\\t", out); break;
            default:
                if (c < 0x20) fprintf(out, "\\u%04x", c);
                else fputc(c, out);
                break;
        }
    }
    fputc('"', out);
}

typedef struct {
    const char *p;
    Arena *arena;
} JParser;

static void skip_ws(JParser *jp) {
    while (*jp->p && (*jp->p == ' ' || *jp->p == '\t' || *jp->p == '\r' || *jp->p == '\n')) {
        jp->p++;
    }
}

static JVal *parse_val(JParser *jp);

static char *parse_str_raw(JParser *jp) {
    if (*jp->p != '"') return NULL;
    jp->p++;
    const char *start = jp->p;
    /* Upper bound on decoded length */
    const char *scan = start;
    while (*scan && *scan != '"') {
        if (*scan == '\\' && scan[1]) scan += 2;
        else scan++;
    }
    size_t max_len = (size_t)(scan - start);
    char *buf = (char *)arena_alloc(jp->arena, max_len + 1);
    size_t w = 0;

    while (*jp->p && *jp->p != '"') {
        char c = *jp->p++;
        if (c == '\\' && *jp->p) {
            char e = *jp->p++;
            switch (e) {
                case '"':  buf[w++] = '"'; break;
                case '\\': buf[w++] = '\\'; break;
                case '/':  buf[w++] = '/'; break;
                case 'b':  buf[w++] = '\b'; break;
                case 'f':  buf[w++] = '\f'; break;
                case 'n':  buf[w++] = '\n'; break;
                case 'r':  buf[w++] = '\r'; break;
                case 't':  buf[w++] = '\t'; break;
                default:   buf[w++] = e; break;
            }
        } else {
            buf[w++] = c;
        }
    }
    if (*jp->p == '"') jp->p++;
    buf[w] = '\0';
    return buf;
}

static JVal *parse_val(JParser *jp) {
    skip_ws(jp);
    char c = *jp->p;
    if (!c) return NULL;

    JVal *v = (JVal *)arena_calloc(jp->arena, 1, sizeof(JVal));
    if (c == '"') {
        v->type = J_STR;
        v->u.sval = parse_str_raw(jp);
        return v;
    }
    if (c == '{') {
        v->type = J_OBJ;
        jp->p++;
        skip_ws(jp);
        JKV *pairs = NULL;
        size_t count = 0, cap = 0;
        if (*jp->p != '}') {
            while (*jp->p) {
                skip_ws(jp);
                char *key = parse_str_raw(jp);
                if (!key) break;
                skip_ws(jp);
                if (*jp->p == ':') jp->p++;
                JVal *val = parse_val(jp);
                if (count == cap) {
                    cap = cap ? cap * 2 : 8;
                    JKV *np = (JKV *)arena_alloc(jp->arena, cap * sizeof(JKV));
                    if (pairs) memcpy(np, pairs, count * sizeof(JKV));
                    pairs = np;
                }
                pairs[count++] = (JKV){key, val};
                skip_ws(jp);
                if (*jp->p == ',') { jp->p++; continue; }
                if (*jp->p == '}') { jp->p++; break; }
                break;
            }
        } else {
            jp->p++;
        }
        v->u.obj.pairs = pairs;
        v->u.obj.count = count;
        return v;
    }
    if (c == '[') {
        v->type = J_ARR;
        jp->p++;
        skip_ws(jp);
        JVal **items = NULL;
        size_t count = 0, cap = 0;
        if (*jp->p != ']') {
            while (*jp->p) {
                JVal *item = parse_val(jp);
                if (count == cap) {
                    cap = cap ? cap * 2 : 8;
                    JVal **ni = (JVal **)arena_alloc(jp->arena, cap * sizeof(JVal *));
                    if (items) memcpy(ni, items, count * sizeof(JVal *));
                    items = ni;
                }
                items[count++] = item;
                skip_ws(jp);
                if (*jp->p == ',') { jp->p++; continue; }
                if (*jp->p == ']') { jp->p++; break; }
                break;
            }
        } else {
            jp->p++;
        }
        v->u.arr.items = items;
        v->u.arr.count = count;
        return v;
    }
    if (strncmp(jp->p, "true", 4) == 0) {
        v->type = J_BOOL; v->u.bval = true; jp->p += 4; return v;
    }
    if (strncmp(jp->p, "false", 5) == 0) {
        v->type = J_BOOL; v->u.bval = false; jp->p += 5; return v;
    }
    if (strncmp(jp->p, "null", 4) == 0) {
        v->type = J_NULL; jp->p += 4; return v;
    }
    if (c == '-' || isdigit((unsigned char)c)) {
        v->type = J_NUM;
        char *endp = NULL;
        v->u.nval = strtod(jp->p, &endp);
        jp->p = endp;
        return v;
    }
    return NULL;
}

JVal *th_json_parse(const char *input, Arena *arena) {
    if (!input) return NULL;
    JParser jp = { .p = input, .arena = arena };
    return parse_val(&jp);
}

const JVal *th_json_get(const JVal *obj, const char *key) {
    if (!obj || obj->type != J_OBJ || !key) return NULL;
    for (size_t i = 0; i < obj->u.obj.count; i++) {
        if (strcmp(obj->u.obj.pairs[i].key, key) == 0) {
            return obj->u.obj.pairs[i].val;
        }
    }
    return NULL;
}

const char *th_json_str(const JVal *obj, const char *key, const char *def) {
    const JVal *v = th_json_get(obj, key);
    return (v && v->type == J_STR && v->u.sval) ? v->u.sval : def;
}

double th_json_num(const JVal *obj, const char *key, double def) {
    const JVal *v = th_json_get(obj, key);
    return (v && v->type == J_NUM) ? v->u.nval : def;
}

bool th_json_bool(const JVal *obj, const char *key, bool def) {
    const JVal *v = th_json_get(obj, key);
    return (v && v->type == J_BOOL) ? v->u.bval : def;
}
