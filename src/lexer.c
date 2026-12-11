#include "lolli.h"
#include <ctype.h>
#include <string.h>
#include <stdlib.h>

typedef struct {
    Arena *a;
    const char *src;
    const char *p;
    int line, col;
    Token *toks;
    int len, cap;
} L;

static void push(L *l, TokKind k, const char *start, int len, int line, int col) {
    if (l->len == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 64;
        l->toks = realloc(l->toks, l->cap * sizeof(Token));
    }
    Token t = { .kind = k, .start = start, .len = len, .line = line, .col = col };
    l->toks[l->len++] = t;
}

static void adv(L *l) {
    if (*l->p == '\n') { l->line++; l->col = 1; } else l->col++;
    l->p++;
}

static int is_id0(int c) { return isalpha((unsigned char)c) || c == '_'; }
static int is_id(int c)  { return isalnum((unsigned char)c) || c == '_'; }

static void lex_ws(L *l) {
    for (;;) {
        int c = *l->p;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') { adv(l); continue; }
        if (c == '/' && l->p[1] == '/') {
            while (*l->p && *l->p != '\n') adv(l);
            continue;
        }
        break;
    }
}

static TokKind kw(const char *s, int n) {
    static const struct { const char *s; TokKind k; } tab[] = {
        {"let",T_LET},{"fn",T_FN},{"if",T_IF},{"else",T_ELSE},
        {"while",T_WHILE},{"for",T_FOR},{"in",T_IN},{"return",T_RETURN},
        {"true",T_TRUE},{"false",T_FALSE},{"null",T_NULL},
        {"break",T_BREAK},{"continue",T_CONTINUE},
        {"and",T_AND},{"or",T_OR},{"not",T_NOT},
        {"use",T_USE},{"match",T_MATCH},{"import",T_IMPORT}
    };
    for (size_t i = 0; i < sizeof(tab)/sizeof(tab[0]); i++)
        if ((int)strlen(tab[i].s) == n && !memcmp(s, tab[i].s, n)) return tab[i].k;
    return T_IDENT;
}

static int hexval(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

LexResult lolli_lex(Arena *a, const char *src) {
    L l = { .a = a, .src = src, .p = src, .line = 1, .col = 1 };
    for (;;) {
        lex_ws(&l);
        const char *start = l.p;
        int line = l.line, col = l.col;
        int c = *l.p;
        if (!c) break;

        if (isdigit((unsigned char)c)) {
            long long iv = 0; double fv = 0; int is_float = 0;

            // 0x... — шестнадцатеричное
            if (c == '0' && (l.p[1] == 'x' || l.p[1] == 'X')) {
                adv(&l); adv(&l); // skip 0x
                while (hexval((unsigned char)*l.p) >= 0) {
                    iv = iv * 16 + hexval((unsigned char)*l.p);
                    adv(&l);
                }
                push(&l, T_INT, start, (int)(l.p - start), line, col);
                l.toks[l.len-1].ival = iv;
                continue;
            }
            // 0b... — двоичное
            if (c == '0' && (l.p[1] == 'b' || l.p[1] == 'B')) {
                adv(&l); adv(&l); // skip 0b
                while (*l.p == '0' || *l.p == '1') {
                    iv = iv * 2 + (*l.p - '0');
                    adv(&l);
                }
                push(&l, T_INT, start, (int)(l.p - start), line, col);
                l.toks[l.len-1].ival = iv;
                continue;
            }
            // 0o... — восьмеричное
            if (c == '0' && (l.p[1] == 'o' || l.p[1] == 'O')) {
                adv(&l); adv(&l); // skip 0o
                while (*l.p >= '0' && *l.p <= '7') {
                    iv = iv * 8 + (*l.p - '0');
                    adv(&l);
                }
                push(&l, T_INT, start, (int)(l.p - start), line, col);
                l.toks[l.len-1].ival = iv;
                continue;
            }

            // Обычное десятичное
            while (isdigit((unsigned char)*l.p)) { iv = iv*10 + (*l.p - '0'); adv(&l); }
            if (*l.p == '.' && isdigit((unsigned char)l.p[1])) {
                is_float = 1;
                double frac = 0.1, d = (double)iv;
                adv(&l);
                while (isdigit((unsigned char)*l.p)) {
                    d += (*l.p - '0') * frac; frac *= 0.1; adv(&l);
                }
                fv = d;
            }
            push(&l, is_float ? T_FLOAT : T_INT, start, (int)(l.p - start), line, col);
            Token *t = &l.toks[l.len-1];
            if (is_float) t->fval = fv; else t->ival = iv;
            continue;
        }

        if (is_id0(c)) {
            while (is_id(*l.p)) adv(&l);
            push(&l, kw(start, (int)(l.p - start)), start, (int)(l.p - start), line, col);
            continue;
        }

        if (c == '"') {
            adv(&l);
            const char *ss = l.p;
            while (*l.p && *l.p != '"') {
                if (*l.p == '\\' && l.p[1]) adv(&l);
                adv(&l);
            }
            if (*l.p == '"') adv(&l);
            const char *se = l.p - 1;
            int n = (int)(se - ss);
            char *buf = arena_alloc(a, n + 1);
            int bi = 0;
            for (const char *q = ss; q < se; q++) {
                if (*q == '\\' && q + 1 < se) {
                    q++;
                    switch (*q) {
                        case 'n': buf[bi++]='\n'; break;
                        case 't': buf[bi++]='\t'; break;
                        case 'r': buf[bi++]='\r'; break;
                        case '\\': buf[bi++]='\\'; break;
                        case '"':  buf[bi++]='"';  break;
                        case 'x': {
                            // \xNN — hex escape
                            int h1 = (q + 1 < se) ? hexval((unsigned char)q[1]) : -1;
                            int h2 = (q + 2 < se) ? hexval((unsigned char)q[2]) : -1;
                            if (h1 >= 0 && h2 >= 0) {
                                buf[bi++] = (char)((h1 << 4) | h2);
                                q += 2;
                            } else {
                                buf[bi++] = 'x';
                            }
                            break;
                        }
                        default:   buf[bi++]=*q;
                    }
                } else buf[bi++] = *q;
            }
            buf[bi] = 0;
            push(&l, T_STR, buf, bi, line, col);
            continue;
        }

        adv(&l);
        switch (c) {
            case '(': push(&l, T_LP, start, 1, line, col); break;
            case ')': push(&l, T_RP, start, 1, line, col); break;
            case '{': push(&l, T_LB, start, 1, line, col); break;
            case '}': push(&l, T_RB, start, 1, line, col); break;
            case '[': push(&l, T_LBK, start, 1, line, col); break;
            case ']': push(&l, T_RBK, start, 1, line, col); break;
            case ',': push(&l, T_COMMA, start, 1, line, col); break;
            case ';': push(&l, T_SEMI, start, 1, line, col); break;
            case ':': push(&l, T_COLON, start, 1, line, col); break;
            case '+': push(&l, T_PLUS, start, 1, line, col); break;
            case '-': push(&l, T_MINUS, start, 1, line, col); break;
            case '*': push(&l, T_STAR, start, 1, line, col); break;
            case '/': push(&l, T_SLASH, start, 1, line, col); break;
            case '%': push(&l, T_PCT, start, 1, line, col); break;
            case '.':
                if (*l.p == '.') { adv(&l); push(&l, T_DOTDOT, start, 2, line, col); }
                else push(&l, T_DOT, start, 1, line, col);
                break;
            case '=':
                if (*l.p == '=') { adv(&l); push(&l, T_EQ, start, 2, line, col); }
                else if (*l.p == '>') { adv(&l); push(&l, T_ARROW, start, 2, line, col); }
                else push(&l, T_ASSIGN, start, 1, line, col);
                break;
            case '!':
                if (*l.p == '=') { adv(&l); push(&l, T_NE, start, 2, line, col); }
                else { fprintf(stderr, "lolli: '!' alone not supported (use 'not') at %d:%d\n", line, col); exit(1); }
                break;
            case '<':
                if (*l.p == '=') { adv(&l); push(&l, T_LE, start, 2, line, col); }
                else push(&l, T_LT, start, 1, line, col);
                break;
            case '>':
                if (*l.p == '=') { adv(&l); push(&l, T_GE, start, 2, line, col); }
                else push(&l, T_GT, start, 1, line, col);
                break;
            default:
                fprintf(stderr, "lolli: unexpected char '%c' at %d:%d\n", c, line, col);
                exit(1);
        }
    }
    push(&l, T_EOF, l.p, 0, l.line, l.col);
    LexResult r = { .arena = a, .toks = l.toks, .ntok = l.len };
    return r;
}