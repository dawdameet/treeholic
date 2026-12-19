#ifndef TREEHOLIC_JSON_H
#define TREEHOLIC_JSON_H

#include "arena.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* Print JSON-escaped string including surrounding quotes */
void th_json_print_str(FILE *out, const char *s);

/* Minimal JSON DOM for MCP stdio requests */
typedef enum {
    J_NULL = 0,
    J_BOOL,
    J_NUM,
    J_STR,
    J_ARR,
    J_OBJ
} JType;

typedef struct JVal JVal;

typedef struct {
    char *key;
    JVal *val;
} JKV;

struct JVal {
    JType type;
    union {
        bool   bval;
        double nval;
        char  *sval;
        struct {
            JVal **items;
            size_t count;
        } arr;
        struct {
            JKV   *pairs;
            size_t count;
        } obj;
    } u;
};

JVal *th_json_parse(const char *input, Arena *arena);
const JVal *th_json_get(const JVal *obj, const char *key);
const char *th_json_str(const JVal *obj, const char *key, const char *def);
double th_json_num(const JVal *obj, const char *key, double def);
bool th_json_bool(const JVal *obj, const char *key, bool def);

#endif
