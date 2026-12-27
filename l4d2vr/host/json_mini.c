#include "json_mini.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { const char *p; } P;
static void ws(P *s) { while (*s->p == ' ' || *s->p == '\t' || *s->p == '\r' || *s->p == '\n') s->p++; }
static JNode *node(int t) { JNode *n = calloc(1, sizeof *n); n->type = t; return n; }

static char *pstr(P *s) {     /* at the opening quote */
    s->p++;
    size_t cap = 32, len = 0; char *o = malloc(cap);
    while (*s->p && *s->p != '"') {
        char ch = *s->p++;
        if (ch == '\\') {
            char e = *s->p++;
            switch (e) {
            case 'n': ch = '\n'; break; case 't': ch = '\t'; break; case 'r': ch = '\r'; break;
            case 'b': ch = '\b'; break; case 'f': ch = '\f'; break;
            case 'u': {   /* keep ASCII, others become '?' (paths and names here are ASCII) */
                unsigned v = 0; for (int i = 0; i < 4 && *s->p; i++) { char h = *s->p++; v = v * 16 + (h <= '9' ? h - '0' : (h | 32) - 'a' + 10); }
                ch = v < 128 ? (char)v : '?'; break; }
            default: ch = e;
            }
        }
        if (len + 2 > cap) o = realloc(o, cap *= 2);
        o[len++] = ch;
    }
    if (*s->p == '"') s->p++;
    o[len] = 0; return o;
}

static JNode *val(P *s, int depth) {
    ws(s);
    if (depth > 64) return 0;
    char ch = *s->p;
    if (ch == '{' || ch == '[') {
        JNode *n = node(ch == '{' ? JN_OBJ : JN_ARR), **tail = &n->child;
        char end = ch == '{' ? '}' : ']';
        s->p++; ws(s);
        if (*s->p == end) { s->p++; return n; }
        for (;;) {
            char *key = 0;
            ws(s);
            if (end == '}') {
                if (*s->p != '"') { free(key); json_free(n); return 0; }
                key = pstr(s); ws(s);
                if (*s->p != ':') { free(key); json_free(n); return 0; }
                s->p++;
            }
            JNode *c = val(s, depth + 1);
            if (!c) { free(key); json_free(n); return 0; }
            c->key = key; *tail = c; tail = &c->next;
            ws(s);
            if (*s->p == ',') { s->p++; ws(s); if (*s->p == end) { s->p++; return n; } continue; }   /* trailing comma ok */
            if (*s->p == end) { s->p++; return n; }
            json_free(n); return 0;
        }
    }
    if (ch == '"') { JNode *n = node(JN_STR); n->str = pstr(s); return n; }
    if (!strncmp(s->p, "true", 4)) { s->p += 4; JNode *n = node(JN_BOOL); n->num = 1; return n; }
    if (!strncmp(s->p, "false", 5)) { s->p += 5; return node(JN_BOOL); }
    if (!strncmp(s->p, "null", 4)) { s->p += 4; return node(JN_NULL); }
    char *e; double d = strtod(s->p, &e);
    if (e == s->p) return 0;
    s->p = e; JNode *n = node(JN_NUM); n->num = d; return n;
}

JNode *json_parse(const char *text) {
    P s = { text };
    if ((unsigned char)s.p[0] == 0xEF && (unsigned char)s.p[1] == 0xBB && (unsigned char)s.p[2] == 0xBF) s.p += 3;
    return val(&s, 0);
}
JNode *json_parse_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    char *b = malloc((size_t)n + 1);
    size_t got = fread(b, 1, (size_t)n, f); fclose(f); b[got] = 0;
    JNode *j = json_parse(b); free(b); return j;
}
void json_free(JNode *n) {
    while (n) { JNode *nx = n->next; json_free(n->child); free(n->key); free(n->str); free(n); n = nx; }
}
JNode *json_get(const JNode *o, const char *key) {
    if (!o || o->type != JN_OBJ) return 0;
    for (JNode *c = o->child; c; c = c->next) if (c->key && !strcmp(c->key, key)) return c;
    return 0;
}
const char *json_str(const JNode *o, const char *key) {
    JNode *n = json_get(o, key);
    return n && n->type == JN_STR ? n->str : "";
}
